/*
 * volcano: Adreno 810 (gen8_3_0, chip id 0x44010000) bring-up, step 1: a probe.
 *
 * Boot-arg vgpu=1: a thread 15 s after start powers the GPU's CX side the way
 * downstream gpucc-volcano.c / kgsl gen8 and upstream drm/msm a8xx (Milos = SM7635) do:
 *   GCC: GPLL0 (+div) to the GPU CC (0x52000 bits 15/16), gpu_memnoc_gfx 0x71010,
 *        gpu_snoc_dvm_gfx 0x71018, ddrss_gpu_axi 0x7115c
 *   GPU CC (0x3d90000): CX GDSC 0x9080, cxo 0x90e4, ahb 0x90bc, gmu rcg 0x9318
 *        (GPLL0/3 = 200 MHz), cx_gmu 0x90d4, hub rcg 0x93ec (200 MHz), hub_cx_int 0x90e8,
 *        hub_aon 0x93e8, hlos1_vote_gpu_smmu 0x7000, memnoc_gfx 0x90f4
 * then reads GMU registers (CX domain: GPU base 0x3d00000 + 4 * reg, upstream a6xx_gmu.xml),
 * writes the GMU firmware's TCM blocks (GMU_FW_PATH) (ITCM 0x1b400, DTCM 0x1c400) and reads them back,
 * and logs the GPU SMMU (0x3da0000) ID registers. GX-domain registers are never touched:
 * with the GX GDSC collapsed they fault on the bus. Lines "VGPU:".
 * vgpu=2: also lists the firmware blocks that need GMU memory (through the SMMU, SID 5).
 */
#include <IOKit/IOLib.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <pexpert/pexpert.h>
#include <kern/thread.h>
#include <kern/clock.h>

#if defined(VOLCANO)

extern "C" {
vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
vm_offset_t ml_io_map_unmappable(vm_offset_t phys_addr, vm_size_t size, unsigned int flags);
void ml_io_unmap(vm_offset_t addr, vm_size_t sz);
/* GPU maps go to kernel_map: io_submap is only 8 MB, never freed, and the touch GPI map (384K) ran out (log405) */
static inline vm_offset_t gpu_io_map(vm_offset_t pa, vm_size_t sz) { return ml_io_map_unmappable(pa, sz, 0x7 /* VM_WIMG_IO */); }
void volcano_adreno_init(void);
int topaz_fw_read(const char *path, void **data, size_t *size);
void topaz_fw_free(void *data, size_t size);
int topaz_root_mounted(void);
vm_offset_t ml_vtophys(vm_offset_t vaddr);
void sweet_dcache_clean(vm_offset_t addr, unsigned length);
void sweet_dcache_flush(vm_offset_t addr, unsigned length);
}

/* not in the (public) source tree: the boot payload blob writes it at every boot (Qualcomm firmware) */
#define GMU_FW_PATH     "/private/var/tmp/volcano-gen80300_gmu.bin"
static const uint8_t *volcano_fw_gmu;
static size_t volcano_fw_gmu_size;

#define GPU_PHYS        0x03d00000ull           /* kgsl_3d0_reg_memory, GMU regs follow */
#define GPU_MAP         0x000a0000ull           /* through gpucc (0x3d90000) + cx_misc (0x3d9e000) */
#define GPUCC           0x90000u                /* offset of the GPU CC in that map */
#define SMMU_PHYS       0x03da0000ull
#define GCC_A_PHYS      0x00152000ull           /* GCC page with the GPLL0 GPU votes */
#define GCC_B_PHYS      0x00171000ull           /* GCC page with the GPU branches */

/* GMU registers (dword index from GPU base) */
#define GMU_CM3_ITCM_START      0x1b400
#define GMU_CM3_DTCM_START      0x1c400
#define GMU_CORE_FW_VERSION     0x1d3f8
#define GMU_CM3_SYSRESET        0x1f800
#define GMU_CM3_BOOT_CONFIG     0x1f801
#define GMU_CM3_FW_INIT_RESULT  0x1f81c
#define GMU_CM3_CFG             0x1f82d
#define GMU_AO_COUNTER_L        0x1f840
#define GMU_HFI_CTRL_STATUS     0x1f980
#define GMU_AO_SPARE_CNTL       0x23b16
#define GMU_AHB_FENCE_RANGE_0   0x23b11

#define CBCR_EN         (1u << 0)
#define CBCR_OFF        (1u << 31)
#define GDSC_COLLAPSE   (1u << 0)
#define GDSC_PWR_ON     (1u << 31)

static volatile uint8_t *base, *smmu, *gcca, *gccb;

static inline uint32_t rd(volatile uint8_t *b, uint32_t o) { return *(volatile uint32_t *)(b + o); }
static inline void wr(volatile uint8_t *b, uint32_t o, uint32_t v)
{
	__asm__ volatile ("dsb sy" ::: "memory");
	*(volatile uint32_t *)(b + o) = v;
	__asm__ volatile ("dsb sy" ::: "memory");
}
static inline void rmw(volatile uint8_t *b, uint32_t o, uint32_t clr, uint32_t set) { wr(b, o, (rd(b, o) & ~clr) | set); }
static inline uint32_t cc_rd(uint32_t o) { return rd(base, GPUCC + o); }
static inline void cc_rmw(uint32_t o, uint32_t clr, uint32_t set) { rmw(base, GPUCC + o, clr, set); }
static inline uint32_t gmu_rd(uint32_t reg) { return rd(base, 4 * reg); }
static inline void gmu_wr(uint32_t reg, uint32_t v) { wr(base, 4 * reg, v); }

static bool
poll(volatile uint8_t *b, uint32_t o, uint32_t mask, uint32_t want, uint32_t us)
{
	for (uint32_t i = 0; i < us; i++) {
		if ((rd(b, o) & mask) == want) {
			return true;
		}
		IODelay(1);
	}
	return (rd(b, o) & mask) == want;
}

static bool
branch(volatile uint8_t *b, uint32_t o, const char *name)
{
	uint32_t was = rd(b, o);
	rmw(b, o, 0, CBCR_EN);
	bool ok = poll(b, o, CBCR_OFF, 0, 500);
	IOLog("VGPU: %-22s %08x -> %08x %s\n", name, was, rd(b, o), ok ? "on" : "STAYS OFF");
	return ok;
}

static bool
rcg(uint32_t cmd, uint32_t src, uint32_t div2x, const char *name)
{
	uint32_t was = cc_rd(cmd + 4);
	cc_rmw(cmd + 4, 0x71f, (src << 8) | (div2x - 1));
	cc_rmw(cmd, 0, 1);
	bool ok = poll(base, GPUCC + cmd, 1, 0, 1000);
	IOLog("VGPU: rcg %-18s cfg %08x -> %08x cmd %08x %s\n", name, was, cc_rd(cmd + 4), cc_rd(cmd),
	    ok ? "ok" : "UPDATE STUCK");
	return ok;
}

static void
state(const char *when)
{
	IOLog("VGPU: [%s] CX GDSC %08x GX GDSC(cc) %08x gmu_clk %08x ahb %08x cxo %08x smmu_vote %08x\n", when,
	    cc_rd(0x9080), cc_rd(0x905c), cc_rd(0x90d4), cc_rd(0x90bc), cc_rd(0x90e4), cc_rd(0x7000));
}

static bool
power_cx(void)
{
	IOLog("VGPU: gcc 0x52000 %08x, memnoc %08x snoc_dvm %08x ddrss_axi %08x\n",
	    rd(gcca, 0), rd(gccb, 0x10), rd(gccb, 0x18), rd(gccb, 0x15c));
	rmw(gcca, 0, 0, (1u << 15) | (1u << 16));
	branch(gccb, 0x10, "gcc_gpu_memnoc_gfx");
	branch(gccb, 0x18, "gcc_gpu_snoc_dvm_gfx");
	branch(gccb, 0x15c, "gcc_ddrss_gpu_axi");

	uint32_t g = cc_rd(0x9080);
	if (!(g & GDSC_PWR_ON)) {
		cc_rmw(0x9080, GDSC_COLLAPSE, 0);
		bool ok = poll(base, GPUCC + 0x9080, GDSC_PWR_ON, GDSC_PWR_ON, 1000);
		IOLog("VGPU: CX GDSC %08x -> %08x %s\n", g, cc_rd(0x9080), ok ? "ON" : "NO PWR_ON");
		if (!ok) {
			return false;
		}
	} else {
		IOLog("VGPU: CX GDSC already on (%08x)\n", g);
	}
	bool ok = branch(base, GPUCC + 0x90e4, "gpu_cc_cxo");
	ok &= branch(base, GPUCC + 0x90bc, "gpu_cc_ahb");
	rcg(0x9318, 5, 6, "gmu (GPLL0/3)");
	ok &= branch(base, GPUCC + 0x90d4, "gpu_cc_cx_gmu");
	rcg(0x93ec, 5, 6, "hub (GPLL0/3)");
	branch(base, GPUCC + 0x90e8, "gpu_cc_hub_cx_int");
	branch(base, GPUCC + 0x93e8, "gpu_cc_hub_aon");
	branch(base, GPUCC + 0x7000, "gpu_cc_hlos1_vote_smmu");
	branch(base, GPUCC + 0x90f4, "gpu_cc_memnoc_gfx");
	return ok;
}


/* GPU SMMU (MMU-500 style): what the bootloader / hypervisor left: stream match, context banks */
static void
smmu_dump(void)
{
	uint32_t idr0 = rd(smmu, 0x20), idr1 = rd(smmu, 0x24);
	uint32_t nsmr = idr0 & 0xff, ncb = idr1 & 0xff, pshift = (idr1 & (1u << 31)) ? 16 : 12;
	uint32_t npage = 1u << (((idr1 >> 28) & 7) + 1);
	uint32_t cbbase = npage << pshift;
	IOLog("VGPU: SMMU IDR0 %08x IDR1 %08x: %u SMRs, %u CBs, page %u, CB space at %#x\n", idr0, idr1, nsmr, ncb,
	    1u << pshift, cbbase);
	for (uint32_t i = 0; i < nsmr && i < 64; i++) {
		uint32_t smr = rd(smmu, 0x800 + 4 * i), s2cr = rd(smmu, 0xc00 + 4 * i);
		if (smr & (1u << 31)) {
			IOLog("VGPU: SMR%u %08x (sid %#x mask %#x) S2CR %08x\n", i, smr, smr & 0xffff, (smr >> 16) & 0x7fff, s2cr);
		}
	}
	if (cbbase + ncb * (1u << pshift) > 0x40000) {
		return;
	}
	for (uint32_t i = 0; i < ncb && i < 32; i++) {
		volatile uint8_t *cb = smmu + cbbase + i * (1u << pshift);
		uint32_t sctlr = rd(cb, 0);
		IOLog("VGPU: CB%u CBAR %08x SCTLR %08x TTBR0 %08x%08x TCR %08x FSR %08x\n", i, rd(smmu, 0x1000 + 4 * i),
		    sctlr, rd(cb, 0x24), rd(cb, 0x20), rd(cb, 0x30), rd(cb, 0x58));
	}
}

struct blk {
	uint32_t addr, size, type, value;
	uint32_t data[];
};

static void
tcm_test(int list)
{
	const uint8_t *p = volcano_fw_gmu, *end = volcano_fw_gmu + volcano_fw_gmu_size;
	uint32_t n = 0, bad = 0, words = 0;
	while (p + sizeof(struct blk) <= end) {
		const struct blk *b = (const struct blk *)p;
		if (b->size != 0) {
			uint32_t reg = 0;
			if (b->addr < 0x4000) {
				reg = GMU_CM3_ITCM_START + b->addr / 4;
			} else if (b->addr >= 0x10004000 && b->addr < 0x10008000) {
				reg = GMU_CM3_DTCM_START + (b->addr - 0x10004000) / 4;
			} else if (list) {
				IOLog("VGPU: fw block %08x size %#x needs GMU memory\n", b->addr, b->size);
			}
			if (reg != 0) {
				for (uint32_t i = 0; i < b->size / 4; i++) {
					gmu_wr(reg + i, b->data[i]);
				}
				for (uint32_t i = 0; i < b->size / 4; i++) {
					bad += gmu_rd(reg + i) != b->data[i];
				}
				words += b->size / 4;
				n++;
			}
		}
		p += sizeof(struct blk) + b->size;
	}
	IOLog("VGPU: TCM: %u blocks, %u words written, %u differ on read back; ITCM[0] %08x DTCM[0xff8] %08x\n",
	    n, words, bad, gmu_rd(GMU_CM3_ITCM_START), gmu_rd(GMU_CM3_DTCM_START + 0xff8));
}

/* ---------------------------------------------------------------- phase 2: GMU memory through the SMMU, GMU start */

#define GMU_SID                 5               /* DT qcom,gmu iommus = <&kgsl_smmu 5 0> */
#define GMU_CB                  2               /* a context bank nobody uses (all were unconfigured) */
#define SMMU_CB_BASE            0x20000         /* IDR1: 32 pages of 4 KB before the context banks */
#define GMU_FALNEXT_INTF        0x1f7ed
#define GMU_FAL_INTF            0x1f7ec
#define GMU_ICACHE_CONFIG       0x1f400
#define GMU_DCACHE_CONFIG       0x1f401
#define GMU_SYS_BUS_CONFIG      0x1f40f
#define GMU_MRC_GBIF_QOS_CTRL   0x1f50b
#define GMU_HFI_QTBL_INFO       0x1f984
#define GMU_HFI_QTBL_ADDR       0x1f985
#define GMU_GENERAL_8           0x1f9c8
#define GMU_GENERAL_9           0x1f9c9
#define GMU_GENERAL_10          0x1f9ca
#define GMU_RSCC_CONTROL_REQ    0x23b07
#define GMU_RSCC_CONTROL_ACK    0x23b08
#define RSCC_SEQ_BUSY_DRV0      0x101           /* RSCC at GPU base + 0x50000 */
#define GBIF_CX_CONFIG          0x3c00
#define GBIF_QSB_SIDE0          0x3c03
#define GMU_CHIPID              0x8030000       /* gen8_3_0 */

#define PTE_PAGE        ((1ull << 0) | (1ull << 1) | (2ull << 8) | (1ull << 10))   /* privileged only (EL0-writable would mean no privileged execute) */
#define PTE_TABLE       ((1ull << 0) | (1ull << 1))

struct gbuf {
	IOBufferMemoryDescriptor *md;
	uint8_t *va;
	uint64_t pa, iova, size;
	const char *name;
};
static struct gbuf tables, icache, dummy, debugb, logb, hfib;
static uint32_t tables_used;

static bool
gbuf_alloc(struct gbuf *b, uint64_t size, uint64_t iova, const char *name)
{
	size = (size + 0x3fff) & ~0x3fffull;
	/*
	 * Not contiguous: contiguous / masked allocations come from RAM below the
	 * kernel's bank (0x900000000 + 4 GB here), which phystokv cannot map (panic).
	 * The SMMU maps each 4 KB on its own; 36-bit OAS covers the kernel's bank.
	 */
	/* IOBufferMemoryDescriptor with a cache mode also took low RAM (phystokv panic): plain kernel memory, cacheable, cleaned by hand */
	b->md = NULL;
	b->va = (uint8_t *)IOMallocAligned(size, 0x4000);
	if (b->va == NULL) {
		IOLog("VGPU: alloc %s (%#llx) failed\n", name, size);
		return false;
	}
	b->pa = ml_vtophys((vm_offset_t)b->va);
	b->size = size;
	b->iova = iova;
	b->name = name;
	bzero(b->va, size);
	__asm__ volatile ("dsb sy" ::: "memory");
	return b->va != NULL && b->pa != 0;
}

/* a 4 KB table from the table buffer: index, or -1 */
static uint64_t *
table_new(uint64_t *pa)
{
	if ((tables_used + 1) * 4096 > tables.size) {
		return NULL;
	}
	*pa = ml_vtophys((vm_offset_t)(tables.va + 4096 * tables_used));
	return (uint64_t *)(tables.va + 4096 * tables_used++);
}

static uint64_t *l1, l1pa;
static int map_ap = -1;         /* >= 0: AP[2:1] for the next mappings (kgsl-like per-buffer priv/RO) */
static uint64_t *l2v[4], *l3v[4][512];

/* GPU (CB3) has its own tables (l1g) so a buffer can be RO for the CP but RW for the GMU (kgsl maps them separately) */
static uint64_t *l1g, l1gpa;
static uint64_t *l2g[4], *l3g[4][512];

static bool
map_one(uint64_t *top, uint64_t **l2s, uint64_t *(*l3s)[512], uint64_t iova, uint64_t pte)
{
	uint32_t i1 = (uint32_t)(iova >> 30), i2 = (uint32_t)((iova >> 21) & 511), i3 = (uint32_t)((iova >> 12) & 511);
	uint64_t tpa;
	if (i1 >= 4) {
		return false;
	}
	if (l2s[i1] == NULL) {
		if ((l2s[i1] = table_new(&tpa)) == NULL) {
			return false;
		}
		top[i1] = tpa | PTE_TABLE;
	}
	if (l3s[i1][i2] == NULL) {
		if ((l3s[i1][i2] = table_new(&tpa)) == NULL) {
			return false;
		}
		l2s[i1][i2] = tpa | PTE_TABLE;
	}
	l3s[i1][i2][i3] = pte;
	return true;
}

static bool
map_page(uint64_t iova, uint64_t pa)
{
	/* GPU buffers (0x20000000-0x3fffffff): CP fetches are unprivileged (log365 CB3 permission fault) -> AP[1] EL0 RW */
	/* log369: SQE fetch is a privileged instr fetch -> EL0-writable = implicit PXN; SQE (0x20000000-0x200fffff) RO all */
	uint64_t ap = 0;
	if (iova >= 0x20000000ull && iova < 0x20100000ull) {
		ap = (3ull << 6);
	} else if (iova >= 0x20100000ull && iova < 0x40000000ull) {
		ap = (1ull << 6);
	}
	uint64_t gap = map_ap >= 0 ? ((uint64_t)map_ap << 6) : ap;
	/* GMU view: per-buffer override -> privileged RW (the GMU writes the RB) */
	if (!map_one(l1, l2v, l3v, iova, pa | PTE_PAGE | (map_ap >= 0 ? 0 : ap))) {
		return false;
	}
	if (l1g != NULL && iova >= 0x20000000ull && iova < 0x40000000ull) {
		return map_one(l1g, l2g, l3g, iova, pa | PTE_PAGE | gap);
	}
	return true;
}

static bool
gbuf_map(struct gbuf *b)
{
	for (uint64_t o = 0; o < b->size; o += 4096) {
		/* contiguous, so pa + o; checked once per 16 KB page anyway */
		uint64_t pa = ml_vtophys((vm_offset_t)(b->va + o));
		if (pa == 0 || !map_page(b->iova + o, pa)) {
			IOLog("VGPU: map %s +%#llx failed\n", b->name, o);
			return false;
		}
	}
	IOLog("VGPU: %-6s iova %#llx size %#llx pa %#llx\n", b->name, b->iova, b->size, b->pa);
	return true;
}

static inline volatile uint8_t *gmu_cb(void) { return smmu + SMMU_CB_BASE + GMU_CB * 0x1000; }

static void
cb_fault(const char *tag)
{
	volatile uint8_t *cb = gmu_cb();
	IOLog("VGPU: [%s] sGFSR %08x sGFSYNR0 %08x CB%u FSR %08x FAR %08x%08x FSYNR0 %08x SCTLR %08x\n", tag,
	    rd(smmu, 0x48), rd(smmu, 0x50), GMU_CB, rd(cb, 0x58), rd(cb, 0x64), rd(cb, 0x60), rd(cb, 0x68), rd(cb, 0));
}

static bool
smmu_gmu_setup(void)
{
	if (!gbuf_alloc(&tables, 0x100000, 0, "tables")) {
		return false;
	}
	l1 = table_new(&l1pa);
	l1g = table_new(&l1gpa);
	/* fw region headers: 0x4000, 0x100000, 0x200000, 0x300000 (+0x24548); the full 16 MB ran KVA out */
	if (!gbuf_alloc(&icache, 0x330000 - 0x4000, 0x4000, "icache") || !gbuf_alloc(&dummy, 0x4000, 0x60000000, "dummy") ||
	    !gbuf_alloc(&debugb, 0x8000, 0x60400000, "debug") || !gbuf_alloc(&logb, 0x4000, 0x60004000, "log") ||
	    !gbuf_alloc(&hfib, 0x4000, 0x60008000, "hfi")) {
		return false;
	}
	if (!gbuf_map(&icache) || !gbuf_map(&dummy) || !gbuf_map(&debugb) || !gbuf_map(&logb) || !gbuf_map(&hfib)) {
		return false;
	}
	sweet_dcache_clean((vm_offset_t)tables.va, (unsigned)tables.size);

	volatile uint8_t *cb = gmu_cb();
	wr(cb, 0x000, 0);                               /* SCTLR off while programming */
	wr(cb, 0x058, 0xffffffff);                      /* FSR clear */
	wr(smmu, 0x1800 + 4 * GMU_CB, 1);               /* CBA2R: AArch64 */
	wr(smmu, 0x1000 + 4 * GMU_CB, 0x0001f000);      /* CBAR: S1 translate, S2 bypass */
	wr(cb, 0x020, (uint32_t)l1pa);
	wr(cb, 0x024, (uint32_t)(l1pa >> 32));
	wr(cb, 0x028, 0);
	wr(cb, 0x02c, 0);
	wr(cb, 0x030, 32 | (1u << 23));                 /* TCR: T0SZ 32 (4 GB, level 1), 4 KB, NC walks, EPD1 */
	wr(cb, 0x010, 1);                               /* TCR2: 36-bit PA */
	wr(cb, 0x038, 0x44);                            /* MAIR0 attr0: Normal non-cacheable */
	wr(cb, 0x03c, 0);
	wr(cb, 0x618, 0);                               /* TLBIALL */
	wr(cb, 0x7f0, 0);                               /* TLBSYNC */
	poll(cb, 0x7f4, 1, 0, 1000);
	wr(cb, 0x000, 0x67);                            /* SCTLR: CFIE CFRE AFE TRE M */
	wr(smmu, 0xc00 + 4 * GMU_CB, GMU_CB);           /* S2CR: translate in CB */
	wr(smmu, 0x800 + 4 * GMU_CB, (1u << 31) | GMU_SID); /* SMR: SID 5, mask 0 */
	IOLog("VGPU: SMMU CB%u for SID %u: TTBR0 %08x%08x TCR %08x SCTLR %08x SMR %08x S2CR %08x sCR0 %08x\n", GMU_CB,
	    GMU_SID, rd(cb, 0x24), rd(cb, 0x20), rd(cb, 0x30), rd(cb, 0), rd(smmu, 0x800 + 4 * GMU_CB),
	    rd(smmu, 0xc00 + 4 * GMU_CB), rd(smmu, 0));
	return true;
}

static bool
fw_block_mem(struct gbuf *b, const struct blk *k)
{
	if (k->addr < b->iova || k->addr + k->size > b->iova + b->size) {
		return false;
	}
	memcpy(b->va + (k->addr - b->iova), k->data, k->size);
	return true;
}

static void
gmu_load(void)
{
	const uint8_t *p = volcano_fw_gmu, *end = volcano_fw_gmu + volcano_fw_gmu_size;
	uint32_t tcm = 0, mem = 0;
	while (p + sizeof(struct blk) <= end) {
		const struct blk *b = (const struct blk *)p;
		if (b->size != 0) {
			if (b->addr < 0x4000) {
				for (uint32_t i = 0; i < b->size / 4; i++) {
					gmu_wr(GMU_CM3_ITCM_START + b->addr / 4 + i, b->data[i]);
				}
				tcm++;
			} else if (b->addr >= 0x10004000 && b->addr < 0x10008000) {
				for (uint32_t i = 0; i < b->size / 4; i++) {
					gmu_wr(GMU_CM3_DTCM_START + (b->addr - 0x10004000) / 4 + i, b->data[i]);
				}
				tcm++;
			} else if (fw_block_mem(&icache, b) || fw_block_mem(&dummy, b) || fw_block_mem(&debugb, b)) {
				mem++;
			} else {
				IOLog("VGPU: fw block %08x size %#x type %u: no home\n", b->addr, b->size, b->type);
			}
		}
		p += sizeof(struct blk) + b->size;
	}
	struct gbuf *all[] = { &icache, &dummy, &debugb, &logb, &hfib };
	for (unsigned i = 0; i < 5; i++) {
		sweet_dcache_clean((vm_offset_t)all[i]->va, (unsigned)all[i]->size);
	}
	IOLog("VGPU: GMU fw loaded: %u TCM blocks, %u memory blocks; fw_version %08x DTCM[0xff8] %08x\n", tcm, mem,
	    gmu_rd(GMU_CORE_FW_VERSION), gmu_rd(GMU_CM3_DTCM_START + 0xff8));
}

static void hfi_init(void);
static bool hfi_start(void);
static void cp_start(void);
static uint32_t vgpu_mode;

static void
gmu_boot(void)
{
	extern uint64_t vgpu_scm_init_regs(uint32_t req, uint32_t *before, uint32_t *after);
	if (!smmu_gmu_setup()) {
		IOLog("VGPU: SMMU setup failed\n");
		return;
	}
	gmu_wr(GMU_FALNEXT_INTF, 1);
	gmu_wr(GMU_FAL_INTF, 1);

	/* rpmh_start */
	gmu_wr(GMU_RSCC_CONTROL_REQ, 1u << 1);
	bool ack = poll(base, 4 * GMU_RSCC_CONTROL_ACK, 1u << 1, 1u << 1, 10000);
	bool idle = poll(base, 0x50000 + 4 * RSCC_SEQ_BUSY_DRV0, 0xffffffff, 0, 10000);
	gmu_wr(GMU_RSCC_CONTROL_REQ, 0);
	IOLog("VGPU: RSCC wake: ack %s, seq %s (busy %08x)\n", ack ? "ok" : "TIMEOUT", idle ? "idle" : "BUSY",
	    rd(base, 0x50000 + 4 * RSCC_SEQ_BUSY_DRV0));

	gmu_load();
	{
		/* kgsl gen8_scm_gpu_init_cx_regs: TZ programs CX regs (always-on, BCL, tsense, SW fuse); Android does it every cold GMU boot */
		uint32_t fb = 0, fa = 0;
		uint64_t r = vgpu_scm_init_regs(0xb, &fb, &fa);
		for (int k = 0; k < 2; k++) {
			IOLog("VGPU: SUMMARY scm gpu_init_regs ret %llx fuse %08x -> %08x\n",(unsigned long long)r, fb, fa);
		}
	}
	hfi_init();
	uint32_t v = gmu_rd(GMU_CM3_DTCM_START + 0xff8);
	uint32_t mask = v <= 0x20010004 ? 0xffffffff : 0x1ff, want = v <= 0x20010004 ? 0xbabeface : 0x100;

	gmu_wr(GMU_CM3_FW_INIT_RESULT, 0);
	gmu_wr(GMU_CM3_BOOT_CONFIG, 2);
	gmu_wr(GMU_HFI_QTBL_ADDR, (uint32_t)hfib.iova);
	gmu_wr(GMU_HFI_QTBL_INFO, 1);
	gmu_wr(GMU_AHB_FENCE_RANGE_0, (1u << 31) | (0x32u << 18) | 0x8c0);
	gmu_wr(GMU_CM3_CFG, 0x4052);
	gmu_wr(GMU_GENERAL_10, GMU_CHIPID);
	gmu_wr(GMU_GENERAL_8, ((uint32_t)logb.iova & 0xfffff000) | ((uint32_t)(logb.size / 4096 - 1) & 0xff));
	for (uint32_t i = 0; i < 4; i++) {
		gmu_wr(GBIF_QSB_SIDE0 + i, 0x00071e20);
	}
	gmu_wr(GBIF_CX_CONFIG, 0x20023000);
	gmu_wr(GMU_MRC_GBIF_QOS_CTRL, 0x33);
	gmu_wr(GMU_SYS_BUS_CONFIG, 1);
	gmu_wr(GMU_ICACHE_CONFIG, 1);
	gmu_wr(GMU_DCACHE_CONFIG, 1);
	cb_fault("before start");

	gmu_wr(GMU_CM3_SYSRESET, 1);
	gmu_wr(GMU_GENERAL_9, 0);
	gmu_wr(GMU_CM3_SYSRESET, 0);
	bool ok = poll(base, 4 * GMU_CM3_FW_INIT_RESULT, mask, want, 200000);
	IOLog("VGPU: GMU START %s: init_result %08x (want %08x/%08x) fw_version %08x hfi_ctrl %08x sysreset %08x\n",
	    ok ? "OK" : "TIMEOUT", gmu_rd(GMU_CM3_FW_INIT_RESULT), want, mask, gmu_rd(GMU_CORE_FW_VERSION),
	    gmu_rd(GMU_HFI_CTRL_STATUS), gmu_rd(GMU_CM3_SYSRESET));
	cb_fault("after start");
	sweet_dcache_flush((vm_offset_t)logb.va, (unsigned)logb.size);
	sweet_dcache_flush((vm_offset_t)dummy.va, (unsigned)dummy.size);
	sweet_dcache_flush((vm_offset_t)debugb.va, (unsigned)debugb.size);
	const uint32_t *lg = (const uint32_t *)logb.va;
	IOLog("VGPU: GMU log %08x %08x %08x %08x %08x %08x %08x %08x; dummy %08x debug %08x\n", lg[0], lg[1], lg[2],
	    lg[3], lg[4], lg[5], lg[6], lg[7], *(const uint32_t *)dummy.va, *(const uint32_t *)debugb.va);
	if (ok) {
		if (hfi_start() && vgpu_mode >= 4) {
			cp_start();
		}
	}
}

/* ---------------------------------------------------------------- HFI (upstream a6xx_hfi.c) */

#define GMU_HFI_CTRL_INIT       0x1f986
#define GMU_GMU2HOST_INTR_CLR   0x1f991
#define GMU_GMU2HOST_INTR_INFO  0x1f992
#define GMU_HOST2GMU_INTR_SET   0x1f994

struct hfi_qhdr {
	uint32_t status, iova, type, size, msg_size, dropped, rx_wm, tx_wm, rx_req, tx_req, rd, wr;
};
static struct hfi_qhdr *hq[3];
static uint32_t *hqdata[3];
static uint32_t hfi_seq;

static void
hfi_init(void)
{
	uint32_t *t = (uint32_t *)hfib.va;
	t[0] = 0;                                       /* version */
	t[1] = 6 * 4 + 3 * sizeof(struct hfi_qhdr);     /* size */
	t[2] = 6;                                       /* qhdr0_offset (dwords) */
	t[3] = sizeof(struct hfi_qhdr) / 4;
	t[4] = 3;
	t[5] = 3;
	for (uint32_t i = 0; i < 3; i++) {
		struct hfi_qhdr *h = (struct hfi_qhdr *)(hfib.va + 24) + i;
		bzero(h, sizeof(*h));
		h->iova = (uint32_t)hfib.iova + 0x1000 * (i + 1);
		h->type = (10u << 8) | i;
		h->status = 1;
		h->size = 0x1000 / 4;
		h->rx_wm = h->tx_wm = h->rx_req = 1;
		hq[i] = h;
		hqdata[i] = (uint32_t *)(hfib.va + 0x1000 * (i + 1));
	}
	sweet_dcache_clean((vm_offset_t)hfib.va, (unsigned)hfib.size);
}

/* one message from queue q into buf (max dwords): dwords read, 0 if empty */
static uint32_t
hfi_read(uint32_t q, uint32_t *buf, uint32_t max)
{
	sweet_dcache_flush((vm_offset_t)hfib.va, (unsigned)hfib.size);
	struct hfi_qhdr *h = hq[q];
	uint32_t idx = h->rd;
	if (idx == h->wr) {
		return 0;
	}
	uint32_t n = (hqdata[q][idx] >> 8) & 0xff;
	if (n == 0 || n > max) {
		IOLog("VGPU: HFI q%u bad header %08x at %u\n", q, hqdata[q][idx], idx);
		h->rd = h->wr;
		sweet_dcache_clean((vm_offset_t)h, sizeof(*h));
		return 0;
	}
	for (uint32_t i = 0; i < n; i++) {
		buf[i] = hqdata[q][idx];
		idx = (idx + 1) % h->size;
	}
	idx = ((idx + 3) & ~3u) % h->size;
	h->rd = idx;
	sweet_dcache_clean((vm_offset_t)h, sizeof(*h));
	return n;
}

static void
hfi_drain_debug(void)
{
	uint32_t m[32];
	for (int k = 0; k < 8; k++) {
		uint32_t n = hfi_read(2, m, 32);
		if (n == 0) {
			break;
		}
		IOLog("VGPU: HFI dbg %08x %08x %08x %08x %08x %08x\n", m[0], n > 1 ? m[1] : 0, n > 2 ? m[2] : 0,
		    n > 3 ? m[3] : 0, n > 4 ? m[4] : 0, n > 5 ? m[5] : 0);
	}
}

/* write a complete message (header filled) to the command queue and ring the GMU */
static void
hfi_post(const uint32_t *msg, uint32_t dwords)
{
	struct hfi_qhdr *h = hq[0];
	sweet_dcache_flush((vm_offset_t)h, sizeof(*h));
	uint32_t idx = h->wr;
	for (uint32_t i = 0; i < dwords; i++) {
		hqdata[0][idx] = msg[i];
		idx = (idx + 1) % h->size;
	}
	for (; idx % 4; idx = (idx + 1) % h->size) {
		hqdata[0][idx] = 0xfafafafa;
	}
	sweet_dcache_clean((vm_offset_t)hqdata[0], 0x1000);
	h->wr = idx;
	sweet_dcache_clean((vm_offset_t)h, sizeof(*h));
	gmu_wr(GMU_HOST2GMU_INTR_SET, 1);
}

/* hwsched: F2H_MSG_MEM_ALLOC (20) replies; GFX-visible buffers at 0x21000000+ (shared GMU/GPU tables), GMU-only at 0x61000000+ */
static struct gbuf mab[32];
static uint32_t mab_n;
static uint64_t mab_gpu_va = 0x21000000ull, mab_gmu_va = 0x61000000ull;

static void
hfi_mem_alloc_reply(const uint32_t *r, uint32_t n)
{
	/* {hdr, version, desc{u64 gpu, flags, kind, host_h, gmu_h, gmu_addr, size, align}}; version 0: no align */
	uint32_t d[9] = {};
	for (uint32_t i = 0; i < 9 && 2 + i < n; i++) {
		d[i] = r[2 + i];
	}
	if (r[1] == 0) {
		d[8] = 0;
	}
	uint32_t flags = d[2], kind = d[3], gmh = d[5], size = d[7], al = d[8] & 0xff;
	uint64_t a = al > 14 ? (1ull << al) : 0x4000ull;
	uint64_t gpu = 0, gmu = 0;
	bool gfx = (flags & 1) != 0;
	uint32_t vcd = 0;
	PE_parse_boot_argn("vhwscd", &vcd, sizeof(vcd));
	bool refuse = vcd != 0 && kind == 10;  /* HFI_MEMKIND_CRASH_DUMP: GMU-run crash dumper (cold reset in log381) */
	if (!refuse && mab_n < 32 && size != 0 && size <= 0x2000000u) {
		struct gbuf *b = &mab[mab_n];
		uint64_t *va = gfx ? &mab_gpu_va : &mab_gmu_va;
		uint64_t iova = (*va + a - 1) & ~(a - 1);
		uint32_t vap = 0;
		PE_parse_boot_argn("vhwsap", &vap, sizeof(vap));
		if (vap && gfx) {
			bool pr = (flags & 2) != 0, wrt = (flags & 4) != 0;
			map_ap = pr ? (wrt ? 0 : 2) : (wrt ? 1 : 3);
		}
		bool okm = gbuf_alloc(b, size, iova, "hfimem") && gbuf_map(b);
		map_ap = -1;
		if (okm) {
			*va = iova + b->size;
			mab_n++;
			sweet_dcache_clean((vm_offset_t)b->va, (unsigned)b->size);
			sweet_dcache_clean((vm_offset_t)tables.va, (unsigned)tables.size);
			wr(gmu_cb(), 0x618, 0);
			wr(gmu_cb(), 0x7f0, 0);
			poll(gmu_cb(), 0x7f4, 1, 0, 1000);
			if (gfx) {
				gpu = iova;
			}
			if (!gfx || (flags & 8)) {
				gmu = iova;
			}
		}
	}
	uint32_t m[11];
	uint32_t seq = ++hfi_seq % 0xfff;
	m[0] = (seq << 20) | (1u << 16) | (11u << 8) | 20;
	m[1] = r[0];
	m[2] = (uint32_t)gpu;
	m[3] = (uint32_t)(gpu >> 32);
	m[4] = flags;
	m[5] = kind;
	m[6] = refuse ? 0 : gmh;        /* host_mem_handle = gmu_mem_handle: success */
	m[7] = gmh;
	m[8] = (uint32_t)gmu;
	m[9] = size;
	m[10] = d[8];
	hfi_post(m, 11);
	for (int k = 0; k < 3; k++) {
		IOLog("VGPU: SUMMARY memalloc v%u kind %u flags %#x size %#x align %#x h %#x -> gpu %#llx gmu %#llx%s\n", r[1],
		    kind, flags, d[7], d[8], gmh, gpu, gmu, refuse ? " REFUSED" : "");
	}
}

static void
hfi_cntr_reply(const uint32_t *r)
{
	uint32_t m[6];
	uint32_t seq = ++hfi_seq % 0xfff;
	m[0] = (seq << 20) | (1u << 16) | (6u << 8) | 110;
	m[1] = r[0];
	m[2] = r[1];
	m[3] = r[2];
	m[4] = 0;
	m[5] = 0;
	hfi_post(m, 6);
	IOLog("VGPU: SUMMARY cntr_register group %u countable %u -> none\n", r[1], r[2]);
}

/* send msg (dwords incl. header slot); wait for the ack; 0 ok, else -1 timeout, error code otherwise */
static int
hfi_send(uint32_t id, uint32_t *msg, uint32_t dwords, uint32_t *payload, uint32_t plen, const char *name)
{
	struct hfi_qhdr *h = hq[0];
	uint32_t seq = ++hfi_seq % 0xfff;
	msg[0] = (seq << 20) | (0u << 16) | (dwords << 8) | id;
	sweet_dcache_flush((vm_offset_t)h, sizeof(*h));
	uint32_t idx = h->wr;
	for (uint32_t i = 0; i < dwords; i++) {
		hqdata[0][idx] = msg[i];
		idx = (idx + 1) % h->size;
	}
	for (; idx % 4; idx = (idx + 1) % h->size) {
		hqdata[0][idx] = 0xfafafafa;
	}
	sweet_dcache_clean((vm_offset_t)hqdata[0], 0x1000);
	h->wr = idx;
	sweet_dcache_clean((vm_offset_t)h, sizeof(*h));
	gmu_wr(GMU_HOST2GMU_INTR_SET, 1);

	for (int tries = 0; tries < 64; tries++) {
		if (!poll(base, 4 * GMU_GMU2HOST_INTR_INFO, 1, 1, 200000)) {
			IOLog("VGPU: HFI %s (seq %u): no response (intr %08x, cmdq rd %u wr %u)\n", name, seq,
			    gmu_rd(GMU_GMU2HOST_INTR_INFO), h->rd, h->wr);
			hfi_drain_debug();
			return -1;
		}
		gmu_wr(GMU_GMU2HOST_INTR_CLR, 1);
		uint32_t r[24];
		uint32_t n;
		while ((n = hfi_read(1, r, 24)) != 0) {
			if ((r[0] & 0xff) == 100) {
				IOLog("VGPU: HFI %s: GMU error %u (%08x %08x)\n", name, r[1], r[2], r[3]);
				IOLog("VGPU: SUMMARY HFI %s GMU error %u (%08x %08x %08x)\n", name, r[1], r[2], r[3], n > 4 ? r[4] : 0);
				continue;
			}
			if (((r[0] >> 16) & 0xf) == 0 && (r[0] & 0xff) == 20) {
				hfi_mem_alloc_reply(r, n);
				continue;
			}
			if (((r[0] >> 16) & 0xf) == 0 && (r[0] & 0xff) == 110) {
				hfi_cntr_reply(r);
				continue;
			}
			if (((r[1] >> 20) & 0xfff) != seq) {
				IOLog("VGPU: HFI %s: other message %08x %08x\n", name, r[0], r[1]);
				continue;
			}
			IOLog("VGPU: HFI %s ack: error %u payload %08x %08x\n", name, r[2], n > 3 ? r[3] : 0, n > 4 ? r[4] : 0);
			for (uint32_t i = 0; payload != NULL && i < plen && 3 + i < n; i++) {
				payload[i] = r[3 + i];
			}
			hfi_drain_debug();
			return (int)r[2];
		}
	}
	return -1;
}

/*
 * Tables for A810 speed bin 1 (kgsl DT on this phone + cmd-db dump), built like upstream
 * a6xx_gmu_rpmh_votes_init(): gfx.lvl/mx.lvl, cx.lvl/mx.lvl, BCMs SH0/MC0/ACV + CN0.
 */
static const uint32_t gpu_khz[] = {0, 264000, 362000, 510000, 644000, 688000, 763000, 895000, 960000, 1050000};
static const uint32_t gx_votes[] = {0x00000000, 0x00380201, 0x00400302, 0x00800403, 0x00c00504, 0x00e00605,
	                            0x01000706, 0x01400907, 0x01800b08, 0x01a00d09};
static const uint32_t dep_votes[] = {0xffffffff, 0x0fffc2ff, 0x0fffc3ff, 0x0fffc4ff, 0x0fffc5ff, 0x0fffc6ff,
	                             0x0fffc7ff, 0x0fffc9ff, 0x0fffcbff, 0x0fffcdff};
static const uint32_t gmu_khz[] = {0, 350000, 650000};
static const uint32_t cx_votes[] = {0x00000000, 0x00400302, 0x00800403};
/* qcom,bus-table-ddr8, KBps */
static const uint32_t ddr_kbps[] = {0, 781250, 2136718, 3000000, 6074218, 6672899, 8171875, 10687500, 12484375, 18597656};

#define BCM_CMD(commit, valid, x, y) \
	(((uint32_t)(commit) << 30) | ((uint32_t)(valid) << 29) | (((x) & 0x3fffu) << 14) | ((y) & 0x3fffu))

static int
hfi_send_perf_table(void)
{
	uint32_t m[64] = {};
	uint32_t n = 1;
	uint32_t vperf_mhz = 0;
	PE_parse_boot_argn("vperfmhz", &vperf_mhz, sizeof(vperf_mhz));
	m[n++] = 0;     /* version */
	m[n++] = 1;     /* HFI_TABLE_GPU_PERF */
	m[n++] = 10;
	m[n++] = 3;
	for (int i = 0; i < 10; i++) {
		m[n++] = gx_votes[i];
		m[n++] = dep_votes[i];
		m[n++] = vperf_mhz ? gpu_khz[i] / 1000 : gpu_khz[i];  /* kgsl/upstream: freq in kHz (log393: MHz = CP clock dead) */
	}
	m[n++] = 3;
	m[n++] = 2;
	for (int i = 0; i < 3; i++) {
		m[n++] = cx_votes[i];
		m[n++] = vperf_mhz ? gmu_khz[i] / 1000 : gmu_khz[i];
	}
	return hfi_send(15, m, n, NULL, 0, "PERF_TABLE");
}

static int
hfi_send_bw_table(void)
{
	static uint32_t m[160];
	bzero(m, sizeof(m));
	/* header, bw_level_num, cnoc_num, ddr_num, cnoc_wait, ddr_wait, cnoc_addrs[6], cnoc_data[2][6], ddr_addrs[8], ddr_data[16][8] */
	m[1] = 10;
	m[2] = 1;
	m[3] = 3;
	m[4] = 1;
	m[5] = 7;
	m[6] = 0x50030;                         /* CN0 */
	m[12] = BCM_CMD(1, 0, 0, 0);
	m[18] = BCM_CMD(1, 1, 0, 1);
	m[24] = 0x50004;                        /* SH0: unit 4200000, width 32, buswidth 16 */
	m[25] = 0x50000;                        /* MC0: unit 1600000, width 8, buswidth 4 */
	m[26] = 0x50068;                        /* ACV: fixed, perfmode bit2 above 10687500 */
	for (int i = 0; i < 10; i++) {
		uint32_t *d = &m[32 + 8 * i];
		uint64_t bw = ddr_kbps[i];
		if (bw == 0) {
			d[0] = d[1] = d[2] = BCM_CMD(1, 0, 0, 0);
			continue;
		}
		uint64_t sh = (bw * 32 / 16) * 1000 / 4200000, mc = (bw * 8 / 4) * 1000 / 1600000;
		sh = sh < 1 ? 1 : (sh > 0x3fff ? 0x3fff : sh);
		mc = mc < 1 ? 1 : (mc > 0x3fff ? 0x3fff : mc);
		d[0] = BCM_CMD(1, 1, (uint32_t)sh, (uint32_t)sh);
		d[1] = BCM_CMD(1, 1, (uint32_t)mc, (uint32_t)mc);
		d[2] = BCM_CMD(1, 1, 0, bw >= 10687500 ? 4u : 0u);
	}
	return hfi_send(3, m, 160, NULL, 0, "BW_TABLE");
}

#define GMU_PWR_CLK_STATUS 0x1f7e8

static bool
hfi_start(void)
{
	gmu_wr(GMU_HFI_CTRL_INIT, 1);
	bool ok = poll(base, 4 * GMU_HFI_CTRL_STATUS, 1, 1, 10000);
	IOLog("VGPU: HFI queues %s (ctrl %08x)\n", ok ? "up" : "NOT up", gmu_rd(GMU_HFI_CTRL_STATUS));
	if (!ok) {
		return false;
	}
	uint32_t m[8] = {};
	uint32_t v = 0;
	m[1] = (1u << 28) | (1u << 19) | (1u << 17);
	hfi_send(1, m, 2, &v, 1, "FW_VERSION");
	IOLog("VGPU: HFI fw version reply %08x; pwr_clk %08x\n", v, gmu_rd(GMU_PWR_CLK_STATUS));
	if (hfi_send_perf_table() || hfi_send_bw_table()) {
		return false;
	}
	if (vgpu_mode == 8) {
		/* kgsl hwsched: HFI_FEATURE_HWSCHED (1), then KPROF (16) */
		bzero(m, sizeof(m));
		m[1] = 1;
		m[2] = 1;
		int fr = hfi_send(11, m, 4, NULL, 0, "FEATURE_HWSCHED");
		bzero(m, sizeof(m));
		m[1] = 16;
		m[2] = 1;
		int fk = hfi_send(11, m, 4, NULL, 0, "FEATURE_KPROF");
		for (int k = 0; k < 3; k++) {
			IOLog("VGPU: SUMMARY hwsched feature_ctrl %d kprof %d\n", fr, fk);
		}
		if (fr) {
			return false;
		}
	}
	bzero(m, sizeof(m));
	if (hfi_send(14, m, 2, NULL, 0, "CORE_FW_START")) {
		return false;
	}
	state("core fw start");
	IOLog("VGPU: pwr_clk %08x\n", gmu_rd(GMU_PWR_CLK_STATUS));
	bzero(m, sizeof(m));
	int r = hfi_send(10, m, 1, NULL, 0, "START");
	state("hfi start");
	IOLog("VGPU: HFI START %s; pwr_clk %08x (bit0 GX off, bit1 GX clk off)\n", r ? "FAILED" : "OK",
	    gmu_rd(GMU_PWR_CLK_STATUS));
	for (int k = 0; vgpu_mode == 8 && k < 3; k++) {
		IOLog("VGPU: SUMMARY hwsched START %d memallocs %u\n", r, mab_n);
	}
	uint32_t vhws = 3;
	PE_parse_boot_argn("vhws", &vhws, sizeof(vhws));
	if (vgpu_mode == 8 && vhws <= 1) {
		IOLog("VGPU: SUMMARY hwsched stop after START (vhws=1)\n");
		return false;
	}
	if (r) {
		return false;
	}
	/* a6xx_hfi_set_freq: GX_BW_PERF_VOTE, blocking; 510 MHz (idx 3), 6 GB/s (bw idx 4) */
	bzero(m, sizeof(m));
	m[1] = 1;
	m[2] = 3;
	m[3] = 4;
	r = hfi_send(30, m, 4, NULL, 0, "GX_BW_PERF_VOTE");
	uint32_t p1 = gmu_rd(GMU_PWR_CLK_STATUS);
	/* a6xx_gmu_set_oob(GPU_SET), non-legacy bits: request 30, ack 31 */
	gmu_wr(GMU_HOST2GMU_INTR_SET, 1u << 30);
	bool oob = poll(base, 4 * GMU_GMU2HOST_INTR_INFO, 1u << 31, 1u << 31, 100000);
	uint32_t info = gmu_rd(GMU_GMU2HOST_INTR_INFO);
	gmu_wr(GMU_GMU2HOST_INTR_CLR, 1u << 31);
	uint32_t p2 = gmu_rd(GMU_PWR_CLK_STATUS);
	IOLog("VGPU: SUMMARY vote %d pwr_clk %08x; OOB GPU_SET %s (intr %08x) pwr_clk %08x GX GDSC(cc) %08x => GX %s\n", r,
	    p1, oob ? "ack" : "TIMEOUT", info, p2, cc_rd(0x905c), (p2 & 3) ? "OFF" : "ON");
	hfi_drain_debug();
	return oob && (p2 & 3) == 0;
}

/* ---------------------------------------------------------------- TrustZone: the zap shader (PAS 13) */

#define ZAP_FW_PATH     "/private/var/tmp/volcano-gen80300_zap.mbn"
#define ZAP_REGION      0x9ea9a000ull   /* DT gpu_microcode_region, 2 MB, not XNU RAM */
#define ZAP_REGION_SIZE 0x200000u
#define ZAP_META_OFF    0x100000u       /* metadata staged in the unused upper half */
#define GPU_PAS_ID      13
#define SCM_FN(svc, cmd)    (0x42000000u | ((uint32_t)(svc) << 8) | (uint32_t)(cmd))
#define SCM_SVC_PIL         0x02
#define PIL_INIT_IMAGE      0x01
#define PIL_MEM_SETUP       0x02
#define PIL_AUTH_RESET      0x05
#define PIL_SHUTDOWN        0x06
#define SCM_ARG_RW          2

static uint64_t
smc(uint64_t a[8])
{
	register uint64_t x0 __asm__("x0") = a[0], x1 __asm__("x1") = a[1], x2 __asm__("x2") = a[2],
	    x3 __asm__("x3") = a[3], x4 __asm__("x4") = a[4], x5 __asm__("x5") = a[5], x6 __asm__("x6") = a[6],
	    x7 __asm__("x7") = a[7];
	__asm__ volatile ("smc #0"
            : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4), "+r"(x5), "+r"(x6), "+r"(x7)
            :
            : "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
	a[0] = x0; a[1] = x1; a[2] = x2; a[3] = x3; a[4] = x4; a[5] = x5; a[6] = x6; a[7] = x7;
	return x0;
}

static uint64_t
scm(uint32_t fn, uint64_t arginfo, uint64_t a, uint64_t b, uint64_t c, uint64_t *res1)
{
	uint64_t args[8] = { fn, arginfo, a, b, c, 0, 0, 0 };
	smc(args);
	for (int n = 0; args[0] == 1 && n < 100000; n++) {     /* interrupted: resume with the session in x6 */
		uint64_t session = args[6];
		uint64_t again[8] = { 1, arginfo, a, b, c, 0, session, 0 };
		memcpy(args, again, sizeof(args));
		smc(args);
	}
	if (res1 != NULL) {
		*res1 = args[1];
	}
	return args[0];
}

uint64_t
vgpu_scm_init_regs(uint32_t req, uint32_t *before, uint32_t *after)
{
	*before = rd(base, 0x9e000 + 4 * 0x400);       /* CX_MISC_SW_FUSE_VALUE */
	uint64_t r = scm(SCM_FN(0x28, 0x01), 1, req, 0, 0, NULL);
	*after = rd(base, 0x9e000 + 4 * 0x400);
	return r;
}

/* one-file .mbn: metadata = ELF header + program headers, then the hash segment; load segments relocated to the region */
static bool
zap_load(void)
{
	void *data = NULL;
	size_t size = 0;
	if (topaz_fw_read(ZAP_FW_PATH, &data, &size) != 0 || data == NULL || size < 0x100) {
		IOLog("VGPU: zap %s not readable\n", ZAP_FW_PATH);
		return false;
	}
	const uint8_t *m = (const uint8_t *)data;
	uint32_t phoff = *(const uint32_t *)(m + 28), phnum = *(const uint16_t *)(m + 44);
	uint32_t hdr = phoff + 32 * phnum, hash_off = 0, hash_sz = 0, min_a = 0xffffffff, max_a = 0;
	if (*(const uint32_t *)m != 0x464c457f || m[4] != 1 || hdr > size) {
		IOLog("VGPU: zap not ELF32\n");
		return false;
	}
	for (uint32_t i = 0; i < phnum; i++) {
		const uint8_t *ph = m + phoff + 32 * i;
		uint32_t type = *(const uint32_t *)ph, off = *(const uint32_t *)(ph + 4), paddr = *(const uint32_t *)(ph + 12);
		uint32_t filesz = *(const uint32_t *)(ph + 16), memsz = *(const uint32_t *)(ph + 20);
		uint32_t flags = *(const uint32_t *)(ph + 24);
		if (((flags >> 24) & 7) == 2) {
			hash_off = off;
			hash_sz = filesz;
		} else if (type == 1 && memsz != 0) {
			min_a = paddr < min_a ? paddr : min_a;
			uint32_t end = (paddr + memsz + 0xfff) & ~0xfffu;
			max_a = end > max_a ? end : max_a;
		}
	}
	if (hash_sz == 0 || hash_off + hash_sz > size || max_a <= min_a || max_a - min_a > ZAP_META_OFF ||
	    hdr + hash_sz > 0x10000) {
		IOLog("VGPU: zap layout unexpected (hash %#x+%#x, load %#x-%#x)\n", hash_off, hash_sz, min_a, max_a);
		return false;
	}
	volatile uint8_t *reg = (volatile uint8_t *)gpu_io_map(ZAP_REGION, ZAP_REGION_SIZE);
	if (reg == NULL) {
		return false;
	}
	volatile uint8_t *meta = reg + ZAP_META_OFF;
	for (uint32_t i = 0; i < hdr; i++) {
		meta[i] = m[i];
	}
	for (uint32_t i = 0; i < hash_sz; i++) {
		meta[hdr + i] = m[hash_off + i];
	}
	__asm__ volatile ("dsb sy" ::: "memory");
	uint64_t res = 0, st;
	scm(SCM_FN(SCM_SVC_PIL, PIL_SHUTDOWN), 1, GPU_PAS_ID, 0, 0, &res);
	st = scm(SCM_FN(SCM_SVC_PIL, PIL_INIT_IMAGE), 2 | (SCM_ARG_RW << 6), GPU_PAS_ID, ZAP_REGION + ZAP_META_OFF, 0, &res);
	if (st != 0 || res != 0) {
		IOLog("VGPU: SUMMARY zap init_image: %llx/%llx (meta %#x bytes)\n", st, res, hdr + hash_sz);
		return false;
	}
	st = scm(SCM_FN(SCM_SVC_PIL, PIL_MEM_SETUP), 3, GPU_PAS_ID, ZAP_REGION, max_a - min_a, &res);
	if (st != 0 || res != 0) {
		IOLog("VGPU: SUMMARY zap mem_setup: %llx/%llx\n", st, res);
		return false;
	}
	for (uint32_t i = 0; i < max_a - min_a; i += 4) {
		*(volatile uint32_t *)(reg + i) = 0;
	}
	for (uint32_t i = 0; i < phnum; i++) {
		const uint8_t *ph = m + phoff + 32 * i;
		uint32_t type = *(const uint32_t *)ph, off = *(const uint32_t *)(ph + 4), paddr = *(const uint32_t *)(ph + 12);
		uint32_t filesz = *(const uint32_t *)(ph + 16), flags = *(const uint32_t *)(ph + 24);
		if (type != 1 || ((flags >> 24) & 7) == 2 || off + filesz > size) {
			continue;
		}
		for (uint32_t j = 0; j < filesz; j++) {
			reg[paddr - min_a + j] = m[off + j];
		}
	}
	__asm__ volatile ("dsb sy" ::: "memory");
	st = scm(SCM_FN(SCM_SVC_PIL, PIL_AUTH_RESET), 1, GPU_PAS_ID, 0, 0, &res);
	IOLog("VGPU: SUMMARY zap auth_and_reset: %llx/%llx (meta %#x, load %#x bytes)\n", st, res, hdr + hash_sz, max_a - min_a);
	return st == 0 && res == 0;
}

/* ---------------------------------------------------------------- CP (upstream a8xx_gpu.c hw_init / cp_init) */

#define SQE_FW_PATH     "/private/var/tmp/volcano-gen80300_sqe.fw"
#define GPU_SID         0               /* DT gfx3d_user iommus = <&kgsl_smmu 0 0> */
#define GPU_CB          3
#define GPU_SMR         3

/* a810_nonctxt_regs (a8xx_catalog.c), offsets resolved from the generated a6xx.xml.h; pipes = BIT(PIPE_x) */
static const struct { uint32_t off, val, pipes; } a810_nonctxt[] = {
	{0x00814, 0x00000101, 0x01}, {0x08702, 0x00f80800, 0x06}, {0x09e0a, 0x00000001, 0x06},
	{0x09e0d, 0x10010000, 0x06}, {0x09e64, 0x00000002, 0x06}, {0x09e50, 0x00000003, 0x02},
	{0x09e50, 0x00000023, 0x04}, {0x09f20, 0x00000200, 0x06}, {0x09e22, 0x00500000, 0x06},
	{0x09e23, 0x00500050, 0x06}, {0x08e07, 0x00000068, 0x02}, {0x08e06, 0x00002200, 0x02},
	{0x08f01, 0x00000007, 0x02}, {0x08f02, 0x00004000, 0x02}, {0x00440, 0x00000001, 0x01},
	{0x005ec, 0x00000001, 0x01}, {0x00010, 0x00000030, 0x01}, {0x00011, 0x00000030, 0x01},
	{0x00e12, 0x010240e0, 0x01}, {0x00008, 0x22122212, 0x01}, {0x0009d, 0x00000040, 0x01},
	{0x0ae09, 0x00c00000, 0x01}, {0x0ae0a, 0x00300000, 0x01}, {0x0ae0f, 0x0000003f, 0x01},
	{0x0ae6b, 0x00000080, 0x01}, {0x0b600, 0x10100000, 0x01}, {0x0b602, 0x04000724, 0x01},
	{0x00e01, 0x00020000, 0x01}, {0x00f01, 0x00001000, 0x01}, {0x00f02, 0x00000800, 0x01},
	{0x00e16, 0x00000100, 0x01}, {0x00e10, 0x00000020, 0x01}, {0x0a600, 0x00008000, 0x06},
	{0x0a639, 0x00500050, 0x06}, {0x0a63a, 0x00600060, 0x06}, {0x0a63b, 0x00200020, 0x06},
	{0x0a63c, 0x00100020, 0x06}, {0x09741, 0x00000001, 0x06}, {0x08e09, 0x00900000, 0x02},
};

#define R_RBBM_GBIF_HALT        0x000a
#define R_RBBM_STATUS           0x0012
#define R_RBBM_INT_0_STATUS     0x006a
#define R_CP_RB_BASE            0x0800
#define R_CP_RB_CNTL            0x0802
#define R_CP_RB_RPTR_ADDR       0x0804
#define R_CP_RB_RPTR            0x0806
#define R_CP_RB_WPTR            0x0807
#define R_CP_RB_RPTR_ADDR_BV    0x0808
#define R_CP_SQE_CNTL           0x0815
#define R_CP_SQE_INSTR_BASE     0x0816
#define R_CP_APERTURE_HOST      0x081c
#define R_CP_APRIV_CNTL_PIPE    0x084d
#define R_CP_HW_FAULT_PIPE      0x08b3
#define R_CP_HW_FAULT_MASK_PIPE 0x08b4
#define R_CP_INT_STATUS_GLOBAL  0x08b5
#define R_CP_INT_MASK_GLOBAL    0x08b6
#define R_CP_INT_STATUS_PIPE    0x08b7
#define R_CP_INT_MASK_PIPE      0x08b8
#define R_CP_SQE_STATUS_PIPE    0x08bb
#define R_UCHE_WRITE_THRU       0x0e06
#define R_UCHE_TRAP_BASE        0x0e08
#define R_UCHE_CLIENT_PF        0x0e11
#define R_UCHE_CCHE_WT          0x0f04
#define R_UCHE_CCHE_TRAP        0x0f06
#define R_UCHE_CCHE_GMEM_MIN    0x0f08
#define R_GBIF_HALT             0x3c45
#define R_SP_GMEM_MIN           0xae10
#define R_SECVID_TRUST_CNTL     0xf400
#define R_TSB_TRUSTED_BASE      0xf800
#define R_TSB_TRUSTED_SIZE      0xf802
#define R_SECVID_TSB_CNTL       0xf803

#define PIPE_BR 1
#define PIPE_LPAC 3
#define PIPE_DDE_BV 7

static struct gbuf sqeb, rbb, memb;
static uint32_t rb_wptr;

static inline uint32_t g_rd(uint32_t reg) { return rd(base, 4 * reg); }
static inline void g_wr(uint32_t reg, uint32_t v) { wr(base, 4 * reg, v); }
static inline void g_wr64(uint32_t reg, uint64_t v) { g_wr(reg, (uint32_t)v); g_wr(reg + 1, (uint32_t)(v >> 32)); }
static inline void aperture(uint32_t pipe) { g_wr(R_CP_APERTURE_HOST, (pipe & 0xf) << 12); }
static inline volatile uint8_t *gpu_cb(void) { return smmu + SMMU_CB_BASE + GPU_CB * 0x1000; }

static uint32_t
pm4_parity(uint32_t v)
{
	return (0x9669 >> (0xf & (v ^ (v >> 4) ^ (v >> 8) ^ (v >> 12) ^ (v >> 16) ^ (v >> 20) ^ (v >> 24) ^ (v >> 28)))) & 1;
}

static void
out_pkt7(uint32_t op, uint32_t cnt)
{
	uint32_t *r = (uint32_t *)rbb.va;
	r[rb_wptr++] = 0x70000000u | cnt | (pm4_parity(cnt) << 15) | ((op & 0x7f) << 16) | (pm4_parity(op) << 23);
}

static void
out_ring(uint32_t v)
{
	((uint32_t *)rbb.va)[rb_wptr++] = v;
}

/* PKT4: write cnt consecutive registers starting at reg */
static void
out_pkt4(uint32_t reg, uint32_t cnt)
{
	((uint32_t *)rbb.va)[rb_wptr++] = 0x40000000u | cnt | (pm4_parity(cnt) << 7) | ((reg & 0x3ffff) << 8) |
	    (pm4_parity(reg) << 27);
}

static void
out_reg(uint32_t reg, uint32_t v)
{
	out_pkt4(reg, 1);
	out_ring(v);
}

static struct gbuf fillb;               /* A2D fill target, GPU VA 0x20300000 */
#define FILL_W 64
#define FILL_H 64

static void qtb_diag(const char *what);
static uint64_t qtb_ecats(uint32_t sid, uint64_t iova, bool write);
static void vgpd(const char *tag, volatile uint8_t *b, uint32_t from, uint32_t to);

/* clean the ring, write WPTR, wait for RPTR to catch up */
static bool
rb_flush(const char *what)
{
	__asm__ volatile ("dsb sy" ::: "memory");
	sweet_dcache_clean((vm_offset_t)rbb.va, (unsigned)rbb.size);
	g_wr(R_CP_RB_WPTR, rb_wptr);
	bool ok = poll(base, 4 * R_CP_RB_RPTR, 0xffffffff, rb_wptr, 200000);
	sweet_dcache_flush((vm_offset_t)memb.va, 0x1000);
	aperture(PIPE_BR);
	uint32_t sqe = g_rd(R_CP_SQE_STATUS_PIPE), hwf = g_rd(R_CP_HW_FAULT_PIPE), ints = g_rd(R_CP_INT_STATUS_PIPE);
	aperture(0);
	if (!ok) {
		/* same format as Android gpudump (GPD gpu <byteoff>: 4 regs), for diffing */
		static const uint16_t rng[][2] = { { 0x0, 0x60 }, { 0x800, 0x850 }, { 0x3c00, 0x3c50 } };
		for (int pass = 0; pass < 2; pass++) {
			for (unsigned r = 0; r < 3; r++) {
				for (uint32_t o = rng[r][0]; o < rng[r][1]; o += 4) {
					uint32_t a = g_rd(o), b = g_rd(o + 1), c = g_rd(o + 2), d = g_rd(o + 3);
					if (a | b | c | d) {
						IOLog("VGD gpu %05x: %08x %08x %08x %08x\n", 4 * o, a, b, c, d);
					}
				}
			}
		}
		/*
		 * Crash dumper (independent CP DMA engine): reads regs into memory per a script.
		 * If it completes, the GX -> SMMU -> DDR path works and the SQE problem is elsewhere.
		 */
		uint32_t vcd = 0;
		PE_parse_boot_argn("vgpucb", &vcd, sizeof(vcd));
		if (!(vcd & 64)) {
			goto no_cd;     /* log381: crash dumper run -> cold reset, ramoops lost */
		}
		{
		volatile uint64_t *sc = (volatile uint64_t *)(memb.va + 0x2000);
		volatile uint32_t *dd = (volatile uint32_t *)(memb.va + 0x3000);
		for (int i = 0; i < 0x100; i++) {
			dd[i] = 0x55555555u;
		}
		dd[0x40] = 0xaaaaaaaau;
		sc[0] = memb.iova + 0x3000; sc[1] = (0x012ull << 44) | 1;    /* RBBM_STATUS only (0x0-0xf has locked regs) */
		sc[2] = memb.iova + 0x3040; sc[3] = (0x800ull << 44) | 16;   /* CP 0x800..0x80f */
		sc[4] = memb.iova + 0x3100; sc[5] = (0x845ull << 44) | 1;    /* CRASH_DUMP_STATUS -> end marker */
		sc[6] = 0; sc[7] = 0;
		__asm__ volatile ("dsb sy" ::: "memory");
		sweet_dcache_clean((vm_offset_t)memb.va + 0x2000, 0x2000);
		g_wr64(0x842, memb.iova + 0x2000);
		g_wr(0x844, 1);
		uint32_t cds = 0, end = 0;
		for (int i = 0; i < 2000; i++) {
			IODelay(50);
			sweet_dcache_flush((vm_offset_t)memb.va + 0x3000, 0x1000);
			end = dd[0x40];
			if (end != 0xaaaaaaaau) {
				break;
			}
		}
		cds = g_rd(0x845);
		g_wr(0x844, 0);
		for (int k = 0; k < 3; k++) {
			IOLog("VGPU: SUMMARY crashdump status %08x end %08x d0 %08x %08x %08x cp %08x %08x %08x rbbm %08x\n",
			    cds, end, dd[0], dd[1], dd[2], dd[0x10], dd[0x12], dd[0x17], g_rd(R_RBBM_STATUS));
		}
		}
no_cd:;
	}
	volatile uint8_t *cb = gpu_cb();
	IOLog("VGPU: CP %s: wptr reg %u, RB_BASE %08x%08x CNTL %08x SQE_BASE %08x%08x\n", what, g_rd(R_CP_RB_WPTR),
	    g_rd(R_CP_RB_BASE + 1), g_rd(R_CP_RB_BASE), g_rd(R_CP_RB_CNTL), g_rd(R_CP_SQE_INSTR_BASE + 1),
	    g_rd(R_CP_SQE_INSTR_BASE));
	IOLog("VGPU: SUMMARY CP %s %s: rptr %u wptr %u shadow %u rbbm %08x int0 %08x cpint %08x br sqe %08x hwfault %08x "
	    "int %08x CB%u FSR %08x FAR %08x%08x FSYNR0 %08x sGFSR %08x sGFSYNR1 %08x\n", what, ok ? "OK" : "STUCK",
	    g_rd(R_CP_RB_RPTR), rb_wptr, ((volatile uint32_t *)memb.va)[0], g_rd(R_RBBM_STATUS), g_rd(R_RBBM_INT_0_STATUS),
	    g_rd(R_CP_INT_STATUS_GLOBAL), sqe, hwf, ints, GPU_CB, rd(cb, 0x58), rd(cb, 0x64), rd(cb, 0x60), rd(cb, 0x68),
	    rd(smmu, 0x48), rd(smmu, 0x54));
	if (!ok) {
		/* where did the GX traffic go: any bank with a fault, any valid stream match, GBIF halt state */
		for (uint32_t i = 0; i < 22; i++) {
			volatile uint8_t *c = smmu + SMMU_CB_BASE + i * 0x1000;
			uint32_t fsr = rd(c, 0x58);
			if (fsr & ~0x600u) {
				IOLog("VGPU: SUMMARY CB%u FSR %08x FAR %08x%08x FSYNR0 %08x SCTLR %08x\n", i, fsr, rd(c, 0x64),
				    rd(c, 0x60), rd(c, 0x68), rd(c, 0));
			}
		}
		for (uint32_t i = 0; i < 24; i++) {
			uint32_t smr = rd(smmu, 0x800 + 4 * i);
			if (smr & (1u << 31)) {
				IOLog("VGPU: SMR%u %08x S2CR %08x\n", i, smr, rd(smmu, 0xc00 + 4 * i));
			}
		}
		{
			/* gen8 snapshot regs (BR aperture): SQE_STAT 0x8f0/1, ROQ_DBG 0x8f4/5, UCODE_DBG 0x8f8/9 */
			uint32_t st[32], rq[16];
			aperture(PIPE_BR);
			for (unsigned i = 0; i < 32; i++) {
				g_wr(0x8f0, i);             /* explicit index (log373: no auto-increment seen) */
				st[i] = g_rd(0x8f1);
			}
			uint32_t pc[8];
			for (unsigned i = 0; i < 8; i++) {
				g_wr(0x8f0, 0);
				pc[i] = g_rd(0x8f1);
				IODelay(500);
			}
			g_wr(0x8f4, 0);
			for (unsigned i = 0; i < 16; i++) {
				rq[i] = g_rd(0x8f5);
			}
			g_wr(0x8f8, 0);
			uint32_t u0 = g_rd(0x8f9), u1 = g_rd(0x8f9), u2 = g_rd(0x8f9), u3 = g_rd(0x8f9);
				uint32_t vcd2 = 0; PE_parse_boot_argn("vgpucb", &vcd2, sizeof(vcd2));
				if (vcd2 & 128) {
				/* kgsl snapshot sets CP_CHICKEN_DBG[StabilizeMVC] (0x8b2 bit2) before indexed dumps */
				uint32_t ch = g_rd(0x8b2);
				g_wr(0x8b2, ch | 4);
					g_wr(R_CP_SQE_CNTL, 0);
					IODelay(100);
				const uint32_t *fw = (const uint32_t *)sqeb.va;
				uint32_t nfw = 64, match = 0, firstbad = 0xffffffff, fbv = 0, fbf = 0, nz = 0;
				uint32_t s0[8];
				g_wr(0x8f8, 0);
				for (uint32_t i = 0; i < nfw; i++) {
					uint32_t v = g_rd(0x8f9);
					if (i < 8) {
						s0[i] = v;
					}
					if (v) {
						nz++;
					}
					if (v == fw[i]) {
						match++;
					} else if (firstbad == 0xffffffff) {
						firstbad = i; fbv = v; fbf = fw[i];
					}
				}
				uint32_t st0 = 0, st1 = 0;
				g_wr(0x8f0, 0); st0 = g_rd(0x8f1); st1 = g_rd(0x8f1);
				g_wr(0x8b2, ch);
				for (int k = 0; k < 3; k++) {
					IOLog("VGPU: SUMMARY ucodecmp chk %08x match %u/%u nz %u bad@%x %08x fw %08x u %08x %08x %08x %08x fw %08x %08x stat %08x %08x\n",
					    ch, match, nfw, nz, firstbad, fbv, fbf, s0[0], s0[1], s0[2], s0[3], fw[0], fw[1], st0, st1);
				}
			}
			aperture(0);
			for (unsigned k = 0; k < 2; k++) {
				IOLog("VGPU: SUMMARY sqepc %08x %08x %08x %08x %08x %08x %08x %08x rbbm1 %08x gfx %08x %08x br %08x bv %08x misc %08x\n",
				    pc[0], pc[1], pc[2], pc[3], pc[4], pc[5], pc[6], pc[7], g_rd(0x13), g_rd(0x15), g_rd(0x16),
				    g_rd(0x1a), g_rd(0x1c), g_rd(0x1e));
				IOLog("VGPU: SUMMARY hang int0 %08x 2f %08x 30 %08x %08x %08x %08x %08x %08x %08x %08x\n", g_rd(R_RBBM_INT_0_STATUS),
				    g_rd(0x2f), g_rd(0x30), g_rd(0x31), g_rd(0x32), g_rd(0x33), g_rd(0x34), g_rd(0x35), g_rd(0x36), g_rd(0x37));
				IOLog("VGPU: SUMMARY sqestat %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x\n",
				    st[0], st[1], st[2], st[3], st[4], st[5], st[6], st[7], st[8], st[9], st[10], st[11], st[12],
				    st[13], st[14], st[15]);
				IOLog("VGPU: SUMMARY sqestat2 %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x\n",
				    st[16], st[17], st[18], st[19], st[20], st[21], st[22], st[23], st[24], st[25], st[26], st[27],
				    st[28], st[29], st[30], st[31]);
				IOLog("VGPU: SUMMARY roq %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x ucode %08x %08x %08x %08x\n",
				    rq[0], rq[1], rq[2], rq[3], rq[4], rq[5], rq[6], rq[7], rq[8], rq[9], rq[10], rq[11], rq[12],
				    rq[13], rq[14], rq[15], u0, u1, u2, u3);
			}
		}
		qtb_diag(what);
		qtb_ecats(GPU_SID, sqeb.iova, false);
		static bool dumped;
		if (!dumped) {
			dumped = true;
			static const uint32_t gr[][2] = { {0, 0x100}, {0x200, 0x220}, {0x800, 0x830}, {0x840, 0x850},
			    {0x8b0, 0x8c0}, {0xe00, 0xe20}, {0xf00, 0xf10}, {0x3c00, 0x3c50}, {0xf400, 0xf404}, {0xf800, 0xf814} };
			for (unsigned i = 0; i < sizeof(gr) / sizeof(gr[0]); i++) {
				vgpd("gpu", base, 4 * gr[i][0], 4 * gr[i][1]);
			}
			vgpd("gcca", gcca, 0, 0x1000);
			vgpd("gccb", gccb, 0, 0x1000);
			vgpd("smmucb3", gpu_cb(), 0, 0x80);
		}
		IOLog("VGPU: SUMMARY gbif halt %08x ack %08x rbbm_gbif halt %08x ack %08x gbif_cx_cfg %08x qsb0 %08x "
		    "sGFSR %08x sGFAR %08x%08x sGFSYNR0 %08x\n", g_rd(R_GBIF_HALT), g_rd(R_GBIF_HALT + 1),
		    g_rd(R_RBBM_GBIF_HALT), g_rd(R_RBBM_GBIF_HALT + 1), g_rd(0x3c00), g_rd(0x3c03), rd(smmu, 0x48),
		    rd(smmu, 0x44), rd(smmu, 0x40), rd(smmu, 0x50));
	}
	return ok;
}


/* GPU QTB500 (TBU of the GPU SMMU, DT gpu_qtb@3de8000, 2 ports): debug fence, ECATS, outstanding txns */
#define QTB_PHYS                0x03de8000ull
static volatile uint8_t *qtb;
static inline uint64_t rd64(volatile uint8_t *b, uint32_t o) { return *(volatile uint64_t *)(b + o); }
static inline void wr64(volatile uint8_t *b, uint32_t o, uint64_t v)
{
	__asm__ volatile ("dsb sy" ::: "memory");
	*(volatile uint64_t *)(b + o) = v;
	__asm__ volatile ("dsb sy" ::: "memory");
}

/* nonzero 16-byte rows of a register window, same format as the Android gpudump.ko ("GPD <tag> <off>: ...") */
static void
vgpd(const char *tag, volatile uint8_t *b, uint32_t from, uint32_t to)
{
	for (uint32_t o = from; o < to; o += 16) {
		uint32_t a = rd(b, o), c = rd(b, o + 4), e = rd(b, o + 8), f = rd(b, o + 12);
		if (a | c | e | f) {
			for (int k = 0; k < 3; k++) {   /* ramoops flips bits: majority-vote offline */
				IOLog("VGPD %s %05x: %08x %08x %08x %08x\n", tag, o, a, c, e, f);
			}
		}
	}
}

static uint64_t
qtb_ecats(uint32_t sid, uint64_t iova, bool write)
{
	if (qtb == NULL) {
		return ~0ull;
	}
	wr64(qtb, 0x430, sid & 0x3ff);                                  /* INFLD0: SID, QAD 0 */
	wr64(qtb, 0x438, (4u << 8) | (1u << 3) | (write ? 1u : 0u));    /* INFLD1: shared, NON_SEC, OPC */
	wr64(qtb, 0x440, iova);                                         /* INFLD2 */
	wr64(qtb, 0x448, 1);                                            /* TRIGGER START */
	uint64_t st = 0, out = 0;
	int i;
	for (i = 0; i < 2000; i++) {
		st = rd64(qtb, 0x450);
		out = rd64(qtb, 0x458);
		if ((st & 1) || (out & 1)) {
			break;
		}
		IODelay(1);
	}
	out = rd64(qtb, 0x458);
	wr64(qtb, 0x448, 0);
	IOLog("VGPU: SUMMARY qtb ecats sid %u iova %llx %s: status %llx outfld0 %llx (%s) after %d us\n", sid, iova,
	    write ? "W" : "R", st, out, (out & 1) ? "FAULT" : ((st & 1) ? "PA ok" : "TIMEOUT"), i);
	return out;
}

static void
qtb_diag(const char *what)
{
	if (qtb == NULL) {
		qtb = (volatile uint8_t *)gpu_io_map(QTB_PHYS, 0x1000);
		if (qtb == NULL) {
			IOLog("VGPU: qtb map failed\n");
			return;
		}
	}
	IOLog("VGPU: SUMMARY qtb %s: fencereq %llx fenceack %llx ot port0 %llx port1 %llx c00 %08x c08 %08x\n", what,
	    rd64(qtb, 0x410), rd64(qtb, 0x418), rd64(qtb, 0xc10), rd64(qtb, 0xc20), rd(qtb, 0xc00), rd(qtb, 0xc08));
	vgpd("qtb", qtb, 0, 0x1000);
}

static bool
smmu_gpu_setup(void)
{
	volatile uint8_t *cb = gpu_cb();
	wr(cb, 0x000, 0);
	wr(cb, 0x058, 0xffffffff);
	wr(smmu, 0x1800 + 4 * GPU_CB, 1);
	wr(smmu, 0x1000 + 4 * GPU_CB, 0x0001f000);
	wr(cb, 0x020, (uint32_t)l1gpa);                 /* own tables (0x20000000-0x3fffffff mirrored from map_page) */
	wr(cb, 0x024, (uint32_t)(l1gpa >> 32));
	wr(cb, 0x028, 0);
	wr(cb, 0x02c, 0);
	wr(cb, 0x030, 32 | (1u << 23));
	wr(cb, 0x010, 1);
	wr(cb, 0x038, 0x44);
	wr(cb, 0x03c, 0);
	wr(cb, 0x618, 0);
	wr(cb, 0x7f0, 0);
	poll(cb, 0x7f4, 1, 0, 1000);
	uint32_t vcb = 1;
	PE_parse_boot_argn("vgpucb", &vcb, sizeof(vcb));
	if (vcb & 1) {
		wr(cb, 0x004, 0x32b);                   /* DT qcom,actlr: all GFX CBs +15 deep prefetch */
	}
	wr(cb, 0x000, (vcb & 2) ? 0x00c00067 : 0x67);  /* Android kgsl CB3 SCTLR has SHCFG 3 */
	wr(smmu, 0xc00 + 4 * GPU_SMR, GPU_CB);
	wr(smmu, 0x800 + 4 * GPU_SMR, (1u << 31) | GPU_SID);
	IOLog("VGPU: SMMU CB%u for SID %u: SCTLR %08x SMR %08x S2CR %08x\n", GPU_CB, GPU_SID, rd(cb, 0),
	    rd(smmu, 0x800 + 4 * GPU_SMR), rd(smmu, 0xc00 + 4 * GPU_SMR));
	return true;
}

/* ---------------------------------------------------------------- hwsched (vgpu=8): the GMU owns the ringbuffer */

static inline uint32_t
pkt7(uint32_t op, uint32_t cnt)
{
	return 0x70000000u | cnt | (pm4_parity(cnt) << 15) | ((op & 0x7f) << 16) | (pm4_parity(op) << 23);
}

/* H2F_MSG_ISSUE_CMD_RAW (131): pm4 dwords after the header; then wait GPU_CX_BUSY_STATUS bit23 clear */
static int
hws_raw(const uint32_t *cmds, uint32_t n, const char *name)
{
	uint32_t m[24] = {};
	for (uint32_t i = 0; i < n && i < 23; i++) {
		m[1 + i] = cmds[i];
	}
	/* CP0 perfcounter = CP cycles (upstream "Select CP0 to always count cycles"): measures the real GX/CP clock */
	g_wr(0x0460, 1);                        /* RBBM_PERFCTR_CNTL */
	g_wr(0x0500, 1);                        /* RBBM_SLICE_PERFCTR_CNTL */
	g_wr(0x08d0, 1);                        /* CP_PERFCTR_CP_SEL(0) = cycles */
	int r = hfi_send(131, m, n + 1, NULL, 0, name);
	bool idle = poll(base, 4 * 0x23b0c, 1u << 23, 0, 200000);
	aperture(PIPE_BR);
	uint32_t sqs = g_rd(R_CP_SQE_STATUS_PIPE), hwf = g_rd(R_CP_HW_FAULT_PIPE);
	g_wr(0x8f0, 0);
	uint32_t s0 = g_rd(0x8f1);
	aperture(0);
	uint32_t c0l = g_rd(0x01b0), c0h = g_rd(0x01b1), sel = g_rd(0x08d0), pc = g_rd(0x0460);
	uint64_t t0 = mach_absolute_time();
	IODelay(1000);
	uint32_t c1l = g_rd(0x01b0), c1h = g_rd(0x01b1);
	uint64_t t1 = mach_absolute_time();
	aperture(PIPE_BR);
	g_wr(0x8f0, 0);
	uint32_t s1 = g_rd(0x8f1);
	aperture(0);
	uint64_t ns = 0;
	absolutetime_to_nanoseconds(t1 - t0, &ns);
	uint64_t dc = (((uint64_t)c1h << 32) | c1l) - (((uint64_t)c0h << 32) | c0l);
	for (int k = 0; k < 3; k++) {
		IOLog("VGPU: SUMMARY cpclk %s cyc %08x%08x -> %08x%08x d %llu in %llu ns = %llu kHz sel %08x pcntl %08x sqestat %08x -> %08x\n",
		    name, c0h, c0l, c1h, c1l, dc, ns, ns ? dc * 1000000ull / ns : 0, sel, pc, s0, s1);
	}
	for (int k = 0; k < 3; k++) {
		IOLog("VGPU: SUMMARY hws %s ack %d idle %d busy %08x rbbm %08x sqe_cntl %08x rb_base %08x%08x rptr %08x "
		    "br sqe %08x hwfault %08x\n", name, r, idle, gmu_rd(0x23b0c), g_rd(R_RBBM_STATUS), g_rd(R_CP_SQE_CNTL),
		    g_rd(R_CP_RB_BASE + 1), g_rd(R_CP_RB_BASE), g_rd(R_CP_RB_RPTR), sqs, hwf);
	}
	hfi_drain_debug();
	return r;
}

static void
hws_cp_init(void)
{
	rmw(gccb, 0x10, 2, 1);
	rmw(gccb, 0x18, 2, 1);
	rmw(gccb, 0x15c, 2, 1);
	rmw(base, GPUCC + 0x90f4, 2, 1);
	IODelay(100);
	uint32_t c[16];
	uint32_t i = 0;
	c[i++] = pkt7(23, 1);                   /* CP_THREAD_CONTROL */
	c[i++] = 1u << 27;
	c[i++] = pkt7(72, 7);                   /* CP_ME_INIT, as gen8_cp_init_cmds() */
	c[i++] = (1u << 0) | (1u << 1) | (1u << 3) | (1u << 6) | (1u << 8);
	c[i++] = 3;
	c[i++] = 0x20000000;
	c[i++] = 2;
	c[i++] = (uint32_t)(memb.iova + 0x1000);
	c[i++] = (uint32_t)((memb.iova + 0x1000) >> 32);
	c[i++] = 1u << 31;
	int r = hws_raw(c, i, "CP_INIT");
	uint32_t vhws = 3;
	PE_parse_boot_argn("vhws", &vhws, sizeof(vhws));
	if (vhws == 3) {
		return;
	}
	if (r == 0 && zap_load()) {
		c[0] = pkt7(102, 1);            /* CP_SET_SECURE_MODE 0 */
		c[1] = 0;
		hws_raw(c, 2, "SET_SECURE_MODE");
	}
	IOLog("VGPU: SUMMARY hws trust_cntl %08x\n", g_rd(R_SECVID_TRUST_CNTL));
	c[0] = pkt7(61, 3);                     /* CP_MEM_WRITE memptr + 0x100 */
	c[1] = (uint32_t)(memb.iova + 0x100);
	c[2] = (uint32_t)((memb.iova + 0x100) >> 32);
	c[3] = 0xcafe0810;
	hws_raw(c, 4, "MEM_WRITE");
	IODelay(1000);
	sweet_dcache_flush((vm_offset_t)memb.va, (unsigned)memb.size);
	for (int k = 0; k < 3; k++) {
		IOLog("VGPU: SUMMARY hws mem_write readback %08x (want cafe0810)\n", ((volatile uint32_t *)memb.va)[0x40]);
	}
}

/* First GPU rendering: A2D solid fill of a 64x64 RGBA8 linear buffer (turnip r2d path, a8xx offsets) */
static void
gpu_fill_test(void)
{
	if (fillb.va == NULL) {
		return;
	}
	volatile uint32_t *px = (volatile uint32_t *)fillb.va;
	const uint32_t pitch = FILL_W * 4;
	const uint32_t fmt = 0x30;                      /* FMT6_8_8_8_8_UNORM */
	const uint32_t blit = (1u << 7) | (fmt << 8) | (0xfu << 20) | (0u << 24);  /* SOLID_COLOR, fmt, MASK, R2D_UNORM8 */
	uint32_t vcol = 0;
	PE_parse_boot_argn("vfillfp16", &vcol, sizeof(vcol));
	for (uint32_t i = 0; i < FILL_W * FILL_H; i++) {
		px[i] = 0x11111111;
	}
	sweet_dcache_clean((vm_offset_t)fillb.va, (unsigned)fillb.size);
	uint32_t w0 = rb_wptr;
	out_pkt7(23, 1);                                /* CP_THREAD_CONTROL: sync, BR */
	out_ring((1u << 31) | (1u << 27) | 1);
	out_pkt7(0x65, 1);                              /* CP_SET_MARKER RM6_BLIT2DSCALE */
	out_ring(12);
	out_reg(0x8c00, blit);                          /* RB_A2D_BLT_CNTL */
	out_reg(0x8500, blit);                          /* GRAS_A2D_BLT_CNTL */
	out_reg(0xa9bf, (fmt << 3) | (0xfu << 12));     /* SP_A2D_OUTPUT_INFO: float ifmt type */
	out_reg(0x8c01, 0);                             /* RB_A2D_PIXEL_CNTL */
	out_pkt4(0x8c17, 4);                            /* RB_A2D_DEST_BUFFER_INFO, BASE lo/hi, PITCH */
	out_ring(fmt);
	out_ring((uint32_t)fillb.iova);
	out_ring((uint32_t)(fillb.iova >> 32));
	out_ring(pitch >> 6);
	out_pkt4(0x8c2c, 4);                            /* RB_A2D_CLEAR_COLOR_DW0..3: R G B A */
	if (vcol) {
		out_ring(0x3c00); out_ring(0x3800); out_ring(0); out_ring(0x3c00);       /* fp16 1.0 0.5 0 1.0 */
	} else {
		out_ring(0xff); out_ring(0x80); out_ring(0); out_ring(0xff);
	}
	out_pkt4(0x8501, 4);                            /* GRAS_A2D_SRC_X/Y MIN/MAX */
	out_ring(0); out_ring(0); out_ring(0); out_ring(0);
	out_pkt4(0x8505, 2);                            /* GRAS_A2D_DEST_TL / BR */
	out_ring(0);
	out_ring((FILL_W - 1) | ((FILL_H - 1) << 16));
	out_pkt7(0x2c, 1);                              /* CP_BLIT BLIT_OP_SCALE */
	out_ring(3);
	out_pkt7(0x46, 1);                              /* CP_EVENT_WRITE7 CCU_CLEAN_COLOR */
	out_ring(0x21);
	out_pkt7(0x46, 1);                              /* CACHE_CLEAN (UCHE -> memory) */
	out_ring(0x31);
	out_pkt7(0x26, 0);                              /* CP_WAIT_FOR_IDLE */
	out_pkt7(61, 3);                                /* marker: memptr + 0x104 = 0xb11700k */
	out_ring((uint32_t)(memb.iova + 0x104));
	out_ring((uint32_t)((memb.iova + 0x104) >> 32));
	out_ring(0xb1170001);
	bool ok = rb_flush("A2D_FILL");
	IODelay(1000);
	sweet_dcache_flush((vm_offset_t)fillb.va, (unsigned)fillb.size);
	uint32_t same = 0, chg = 0;
	for (uint32_t i = 0; i < FILL_W * FILL_H; i++) {
		if (px[i] == px[0]) {
			same++;
		}
		if (px[i] != 0x11111111) {
			chg++;
		}
	}
	uint32_t rbbm = g_rd(R_RBBM_STATUS);
	for (int k = 0; k < 3; k++) {
		IOLog("VGPU: SUMMARY a2dfill %s dw %u fp16 %u px0 %08x px1 %08x mid %08x last %08x same %u changed %u/%u marker %08x rbbm %08x\n",
		    ok ? "OK" : "STUCK", rb_wptr - w0, vcol, px[0], px[1], px[FILL_W * FILL_H / 2 + 7], px[FILL_W * FILL_H - 1], same, chg,
		    FILL_W * FILL_H, ((volatile uint32_t *)memb.va)[0x41], rbbm);
	}
}

/*
 * Display framebuffer (cont_splash, a8r8g8b8 1080x2392 stride 4320) mapped at GPU VA 0x22000000.
 * A2D pitch is in 64-byte units and 4320 is not, so two rows are one: 2160 px wide, pitch 8640.
 */
#define FBG_PA     0xe3940000ull
#define FBG_IOVA   0x22000000ull
#define FBG_STRIDE 4320u
#define FBG_H      2392u
#define FBG_SIZE   (((uint64_t)FBG_STRIDE * FBG_H + 4095) & ~4095ull)
static bool fbg_mapped;

/* one pixel of the framebuffer through a 4K uncached window (a 10 MB ml_io_map ran out of KVA, log397) */
static uint32_t
fb_px(uint32_t idx)
{
	uint64_t off = (uint64_t)idx * 4;
	volatile uint32_t *w = (volatile uint32_t *)gpu_io_map(FBG_PA + (off & ~16383ull), 16384);
	if (w == NULL) {
		return 0xdeadbeef;
	}
	uint32_t v = w[(off & 16383) / 4];
	ml_io_unmap((vm_offset_t)w, 16384);
	return v;
}

static void
a2d_fill(uint64_t iova, uint32_t pitch, uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1, uint32_t r, uint32_t g,
    uint32_t bl, uint32_t a)
{
	const uint32_t fmt = 0x30;
	const uint32_t blit = (1u << 7) | (fmt << 8) | (0xfu << 20);
	out_pkt7(0x65, 1);
	out_ring(12);
	out_reg(0x8c00, blit);
	out_reg(0x8500, blit);
	out_reg(0xa9bf, (fmt << 3) | (0xfu << 12));
	out_reg(0x8c01, 0);
	out_pkt4(0x8c17, 4);
	out_ring(fmt);
	out_ring((uint32_t)iova);
	out_ring((uint32_t)(iova >> 32));
	out_ring(pitch >> 6);
	out_pkt4(0x8c2c, 4);
	out_ring(r); out_ring(g); out_ring(bl); out_ring(a);
	out_pkt4(0x8501, 4);
	out_ring(0); out_ring(0); out_ring(0); out_ring(0);
	out_pkt4(0x8505, 2);
	out_ring(x0 | (y0 << 16));
	out_ring(x1 | (y1 << 16));
	out_pkt7(0x2c, 1);
	out_ring(3);
	out_pkt7(0x46, 1);
	out_ring(0x21);
	out_pkt7(0x46, 1);
	out_ring(0x31);
	out_pkt7(0x26, 0);
}

/* A2D copy (BLIT_OP_SCALE, 1:1): RGBA8 linear src texture -> RGBA8 linear dst (turnip r2d_src + r2d_dst, a8xx offsets) */
static void
a2d_copy(uint64_t src, uint32_t spitch, uint32_t sw, uint32_t sh, uint32_t sx, uint32_t sy, uint64_t dst, uint32_t dpitch,
    uint32_t dx, uint32_t dy, uint32_t w, uint32_t h)
{
	const uint32_t fmt = 0x30;
	const uint32_t blit = (fmt << 8) | (0xfu << 20);
	out_pkt7(0x65, 1);
	out_ring(12);
	out_reg(0x8c00, blit);
	out_reg(0x8500, blit);
	out_reg(0xa9bf, (fmt << 3) | (0xfu << 12));
	out_reg(0x8c01, 0);
	out_pkt4(0xb2c0, 5);                            /* TPL1_A2D_SRC_TEXTURE_INFO, SIZE, BASE lo/hi, PITCH */
	out_ring(fmt);
	out_ring(sw | (sh << 15));
	out_ring((uint32_t)src);
	out_ring((uint32_t)(src >> 32));
	out_ring(spitch << 3);
	out_reg(0xb2d2, 1u << 29);                      /* TPL1_A2D_BLT_CNTL TYPE = TEX_2D */
	out_reg(0xb2d7, 0);                             /* TPL1_A2D_FILTER_CNTL */
	out_pkt4(0x8c17, 4);
	out_ring(fmt);
	out_ring((uint32_t)dst);
	out_ring((uint32_t)(dst >> 32));
	out_ring(dpitch >> 6);
	out_pkt4(0x8501, 4);                            /* SRC X/Y MIN/MAX, 24.8 */
	out_ring(sx << 8);
	out_ring((sx + w - 1) << 8);
	out_ring(sy << 8);
	out_ring((sy + h - 1) << 8);
	out_pkt4(0x8505, 2);
	out_ring(dx | (dy << 16));
	out_ring((dx + w - 1) | ((dy + h - 1) << 16));
	out_pkt7(0x2c, 1);
	out_ring(3);
	out_pkt7(0x46, 1);
	out_ring(0x21);
	out_pkt7(0x46, 1);
	out_ring(0x31);
	out_pkt7(0x26, 0);
}

static void
gpu_copy_test(void)
{
	if (!fbg_mapped || fillb.va == NULL) {
		return;
	}
	volatile uint32_t *px = (volatile uint32_t *)fillb.va;
	for (uint32_t y = 0; y < FILL_H; y++) {
		for (uint32_t x = 0; x < FILL_W; x++) {
			px[y * FILL_W + x] = 0xff000000u | ((y * 4) << 8) | (x * 4) | ((255 - x * 4) << 16);
		}
	}
	sweet_dcache_clean((vm_offset_t)fillb.va, (unsigned)fillb.size);
	const uint32_t p2 = FBG_STRIDE * 2;
	/* texture -> FB at double-row (1000,100): screen rows 200..327, x 1000..1063 */
	out_pkt7(23, 1);
	out_ring((1u << 31) | (1u << 27) | 1);
	out_pkt7(0x46, 1);                              /* CACHE_INVALIDATE before sampling CPU-written data */
	out_ring(0x33);
	a2d_copy(fillb.iova, FILL_W * 4, FILL_W, FILL_H, 0, 0, FBG_IOVA, p2, 1000, 100, FILL_W, FILL_H);
	bool ok = rb_flush("A2D_COPY");
	IODelay(500);
	uint32_t a = fb_px(2 * (100 + 5) * 1080 + 1000 + 7), b = fb_px(2 * (100 + 63) * 1080 + 1063);
	/* FB -> FB: double rows 0..299 -> 600..899 (src pitch 8640: not 128-aligned, test), timed */
	uint64_t t0 = mach_absolute_time(), ns = 0;
	out_pkt7(23, 1);
	out_ring((1u << 31) | (1u << 27) | 1);
	a2d_copy(FBG_IOVA, p2, 2160, FBG_H / 2, 0, 0, FBG_IOVA, p2, 0, 600, 2160, 300);
	bool ok2 = rb_flush("FB_COPY");
	absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
	IODelay(500);
	uint32_t s1 = fb_px(2 * 50 * 1080 + 300), d1 = fb_px(2 * 650 * 1080 + 300), s2 = fb_px(2 * 250 * 1080 + 1500 - 1080 + 1080),
	    d2 = fb_px(2 * 850 * 1080 + 1500 - 1080 + 1080);
	for (int k = 0; k < 3; k++) {
		IOLog("VGPU: SUMMARY a2dcopy %s/%s tex5,7 %08x want %08x tex63,63 %08x want %08x fbcopy %llu us s1 %08x d1 %08x s2 %08x d2 %08x rbbm %08x\n",
		    ok ? "OK" : "STUCK", ok2 ? "OK" : "STUCK", a, px[5 * FILL_W + 7], b, px[63 * FILL_W + 63], ns / 1000, s1, d1, s2, d2,
		    g_rd(R_RBBM_STATUS));
	}
}

/* GPU fill of a visible band (rows 1000..1399) of the real framebuffer, timed */
static void
gpu_fb_test(void)
{
	if (!fbg_mapped) {
		IOLog("VGPU: SUMMARY fbfill no mapping\n");
		return;
	}
	const uint32_t p2 = FBG_STRIDE * 2;             /* 8640 = 135 * 64 */
	const uint32_t y0 = 1000 / 2, y1 = 1400 / 2 - 1;
	uint32_t before = fb_px(1200 * 1080 + 540);
	uint64_t t0 = mach_absolute_time();
	bool ok = true;
	const int N = 10;
	for (int i = 0; i < N && ok; i++) {
		out_pkt7(23, 1);
		out_ring((1u << 31) | (1u << 27) | 1);
		bool last = (i == N - 1);
		a2d_fill(FBG_IOVA, p2, 0, y0, 2159, y1, last ? 0 : (i & 1 ? 0xff : 0), last ? 0xff : 0, last ? 0 : (i & 1 ? 0 : 0xff), 0xff);
		ok = rb_flush("FB_FILL");
	}
	uint64_t t1 = mach_absolute_time(), ns = 0;
	absolutetime_to_nanoseconds(t1 - t0, &ns);
	/* full screen fill once, timed, then the band again so the console keeps the top */
	uint64_t t2 = mach_absolute_time();
	out_pkt7(23, 1);
	out_ring((1u << 31) | (1u << 27) | 1);
	a2d_fill(FBG_IOVA, p2, 0, 0, 2159, FBG_H / 2 - 1, 0x20, 0x20, 0x80, 0xff);
	bool ok2 = rb_flush("FB_FULL");
	uint64_t t3 = mach_absolute_time(), ns2 = 0;
	absolutetime_to_nanoseconds(t3 - t2, &ns2);
	out_pkt7(23, 1);
	out_ring((1u << 31) | (1u << 27) | 1);
	a2d_fill(FBG_IOVA, p2, 0, y0, 2159, y1, 0, 0xff, 0, 0xff);
	ok2 = rb_flush("FB_BAND") && ok2;
	IODelay(1000);
	uint32_t mid = fb_px(1200 * 1080 + 540), top = fb_px(10 * 1080 + 5), edge = fb_px(1399 * 1080 + 1079),
	    out = fb_px(1400 * 1080 + 5);
	for (int k = 0; k < 3; k++) {
		IOLog("VGPU: SUMMARY fbfill %s/%s before %08x mid %08x edge %08x below %08x top %08x band10 %llu us full %llu us rbbm %08x\n",
		    ok ? "OK" : "STUCK", ok2 ? "OK" : "STUCK", before, mid, edge, out, top, ns / 1000, ns2 / 1000, g_rd(R_RBBM_STATUS));
	}
}

static void rg_start(void);
static void
cp_start(void)
{
	void *data = NULL;
	size_t size = 0;
	if (topaz_fw_read(SQE_FW_PATH, &data, &size) != 0 || data == NULL || size < 16) {
		IOLog("VGPU: SQE fw %s not readable\n", SQE_FW_PATH);
		return;
	}
	IOLog("VGPU: SQE fw %zu bytes, version word %08x\n", size, ((const uint32_t *)data)[1]);
	if (!gbuf_alloc(&sqeb, size, 0x20000000, "sqe") || !gbuf_alloc(&rbb, 0x8000, 0x20100000, "rb") ||
	    !gbuf_alloc(&memb, 0x4000, 0x20200000, "memptr")) {
		return;
	}
	memcpy(sqeb.va, (const uint8_t *)data + 4, size - 4);
	uint32_t vap2 = 0;
	PE_parse_boot_argn("vhwsap", &vap2, sizeof(vap2));
	bool mok = gbuf_map(&sqeb);
	map_ap = vap2 ? 2 : -1;         /* Android: RB privileged read-only */
	mok = mok && gbuf_map(&rbb);
	map_ap = vap2 ? 0 : -1;         /* memptrs: privileged RW */
	mok = mok && gbuf_map(&memb);
	map_ap = -1;
	if (!mok) {
		return;
	}
	if (gbuf_alloc(&fillb, FILL_W * FILL_H * 4, 0x20300000, "fill") && !gbuf_map(&fillb)) {
		fillb.va = NULL;
	}
	fbg_mapped = true;
	for (uint64_t o = 0; o < FBG_SIZE; o += 4096) {
		if (!map_page(FBG_IOVA + o, FBG_PA + o)) {
			IOLog("VGPU: fb map +%#llx failed\n", o);
			fbg_mapped = false;
			break;
		}
	}
	sweet_dcache_clean((vm_offset_t)sqeb.va, (unsigned)sqeb.size);
	sweet_dcache_clean((vm_offset_t)rbb.va, (unsigned)rbb.size);
	sweet_dcache_clean((vm_offset_t)memb.va, (unsigned)memb.size);
	sweet_dcache_clean((vm_offset_t)tables.va, (unsigned)tables.size);
	wr(gmu_cb(), 0x618, 0);                         /* TLBIALL on the GMU bank too: shared tables changed */
	wr(gmu_cb(), 0x7f0, 0);
	poll(gmu_cb(), 0x7f4, 1, 0, 1000);
	smmu_gpu_setup();
	qtb_diag("pre");
	if (qtb != NULL) {
		uint64_t fr = rd64(qtb, 0x410);
		if (fr & 1) {
			wr64(qtb, 0x410, fr & ~1ull);   /* left fenced (halted) by someone: release */
			IOLog("VGPU: SUMMARY qtb fence was set (%llx), cleared -> %llx\n", fr, rd64(qtb, 0x410));
		}
	}
	qtb_ecats(GPU_SID, sqeb.iova, false);
	qtb_ecats(GPU_SID, rbb.iova, false);
	qtb_ecats(GPU_SID, memb.iova, true);
	qtb_ecats(5, 0x20000000ull, false);             /* GMU SID for comparison */

	IOLog("VGPU: [hw_init] rbbm %08x rptr %08x sqe_cntl %08x trust %08x\n", g_rd(R_RBBM_STATUS), g_rd(R_CP_RB_RPTR),
	    g_rd(R_CP_SQE_CNTL), g_rd(R_SECVID_TRUST_CNTL));
	aperture(0);
	uint32_t h0 = g_rd(R_GBIF_HALT), a0 = g_rd(R_GBIF_HALT + 1), rh0 = g_rd(R_RBBM_GBIF_HALT), ra0 = g_rd(R_RBBM_GBIF_HALT + 1);
	g_wr(R_GBIF_HALT, 0);
	(void)g_rd(R_GBIF_HALT);
	g_wr(R_RBBM_GBIF_HALT, 0);
	(void)g_rd(R_RBBM_GBIF_HALT);
	IODelay(100);
	uint32_t a1 = g_rd(R_GBIF_HALT + 1), ra1 = g_rd(R_RBBM_GBIF_HALT + 1);
	if (a1 != 0 && vgpu_mode != 6) {
		/* still acked as halted: a full upstream halt cycle (client, arb), then release */
		g_wr(R_GBIF_HALT, 1);
		poll(base, 4 * (R_GBIF_HALT + 1), 1, 1, 1000);
		g_wr(R_GBIF_HALT, 2);
		poll(base, 4 * (R_GBIF_HALT + 1), 2, 2, 1000);
		g_wr(R_GBIF_HALT, 0);
		poll(base, 4 * (R_GBIF_HALT + 1), 3, 0, 10000);
	}
	IOLog("VGPU: SUMMARY gbif before halt %08x ack %08x rbbm %08x/%08x; after clear ack %08x rbbm ack %08x; after cycle ack %08x "
	    "rbbm ack %08x gpr0 %08x\n", h0, a0, rh0, ra0, a1, ra1, g_rd(R_GBIF_HALT + 1), g_rd(R_RBBM_GBIF_HALT + 1), g_rd(0x18));
	uint32_t vcb3 = 1;
	PE_parse_boot_argn("vgpucb", &vcb3, sizeof(vcb3));
	{
		uint32_t q8 = g_rd(0x3c48), q9 = g_rd(0x3c49), qa = g_rd(0x3c4a), qb = g_rd(0x3c4b);
		if (vcb3 & 8) {
			g_wr(0x3c4b, 0);                /* Android 0, iOS 1 (log365 VGPD) */
			(void)g_rd(0x3c4b);
		}
		if (vcb3 & 32) {
			g_wr(0x3c49, 1);                /* a8xx GBIF_REINIT_ENABLE, wait DONE */
			poll(base, 4 * 0x3c4a, 3, 3, 10000);
			g_wr(0x3c49, 0);
		}
		for (int k = 0; k < 3; ++k) {
			IOLog("VGPU: SUMMARY gbif3c48 %08x %08x %08x %08x -> %08x %08x %08x %08x\n", q8, q9, qa, qb,
			    g_rd(0x3c48), g_rd(0x3c49), g_rd(0x3c4a), g_rd(0x3c4b));
		}
	}
	g_wr(R_SECVID_TSB_CNTL, 0);
	if (vcb3 & 16) {
		g_wr64(R_TSB_TRUSTED_BASE, 0xf0000000ull);      /* Android values */
		g_wr(R_TSB_TRUSTED_SIZE, 0xfffff000u);
	} else {
		g_wr64(R_TSB_TRUSTED_BASE, 0);
		g_wr(R_TSB_TRUSTED_SIZE, 0);
	}
	g_wr64(R_UCHE_CCHE_GMEM_MIN, 64ull << 20);
	g_wr64(R_SP_GMEM_MIN, 64ull << 20);
	const uint64_t trap = 0x1fffffffff000ull;
	g_wr64(R_UCHE_TRAP_BASE, trap);
	g_wr64(R_UCHE_WRITE_THRU, trap);
	g_wr64(R_UCHE_CCHE_TRAP, trap);
	g_wr64(R_UCHE_CCHE_WT, trap);
	g_wr(R_UCHE_CLIENT_PF, (1u << 7) | 1);
	g_wr(0x002f, (1u << 30) | 0xcfffff);            /* RBBM_INTERFACE_HANG_INT_CNTL (upstream fault detection) */
	g_wr(0x058f, 1u << 30);                         /* RBBM_SLICE_INTERFACE_HANG_INT_CNTL */
	for (uint32_t p = 0; p <= PIPE_DDE_BV; p++) {
		if (p == PIPE_LPAC) {
			continue;
		}
		aperture(p);
		for (unsigned i = 0; i < sizeof(a810_nonctxt) / sizeof(a810_nonctxt[0]); i++) {
			if (a810_nonctxt[i].pipes & (1u << p)) {
				g_wr(a810_nonctxt[i].off, a810_nonctxt[i].val);
			}
		}
	}
	for (uint32_t p = PIPE_BR; p <= PIPE_DDE_BV; p++) {
		if (p == PIPE_LPAC) {
			continue;
		}
		aperture(p);
		g_wr(R_CP_APRIV_CNTL_PIPE, p == PIPE_BR ? 0x6f : 0x0f);
		g_wr(R_CP_INT_MASK_PIPE, 0x07e83f7f);
		g_wr(R_CP_HW_FAULT_MASK_PIPE, 0x0000077f);
	}
	aperture(0);
	g_wr(R_CP_INT_MASK_GLOBAL, 0x007f007f);

	/* vgpu=7: SQE base unmapped on purpose, to see whether GX fetches reach CB3 at all (expect a CB3 fault) */
	g_wr64(R_CP_SQE_INSTR_BASE, vgpu_mode == 7 ? 0x30000000ull : sqeb.iova);
	if (vgpu_mode == 8) {
		uint32_t vhws = 3;
		PE_parse_boot_argn("vhws", &vhws, sizeof(vhws));
		if (vhws >= 3) {
			hws_cp_init();
		} else {
			IOLog("VGPU: SUMMARY hwsched stop before CP_INIT (vhws=2) rbbm %08x\n", g_rd(R_RBBM_STATUS));
		}
		return;
	}
	g_wr64(R_CP_RB_BASE, rbb.iova);
	g_wr(R_CP_RB_CNTL, 12 | (2u << 8));             /* BUFSZ 12, BLKSZ 2 as kgsl GEN8_CP_RB_CNTL_DEFAULT */
	g_wr64(R_CP_RB_RPTR_ADDR, memb.iova);
	g_wr64(R_CP_RB_RPTR_ADDR_BV, memb.iova + 4);
	rb_wptr = 0;
	g_wr(R_CP_SQE_CNTL, 1);
	IODelay(1000);
	aperture(PIPE_BR);
	IOLog("VGPU: [sqe on] rbbm %08x br sqe %08x hwfault %08x rptr %u\n", g_rd(R_RBBM_STATUS),
	    g_rd(R_CP_SQE_STATUS_PIPE), g_rd(R_CP_HW_FAULT_PIPE), g_rd(R_CP_RB_RPTR));
	aperture(0);

	/* GX path to DDR: the GCC branches were HW-controlled and off before GX was up; force them on now */
	uint32_t c0 = rd(gccb, 0x10), c1 = rd(gccb, 0x18), c2 = rd(gccb, 0x15c), c3 = cc_rd(0x90f4);
	if (vgpu_mode != 6) {
		rmw(gccb, 0x10, 2, 1);
		rmw(gccb, 0x18, 2, 1);
		rmw(gccb, 0x15c, 2, 1);
		rmw(base, GPUCC + 0x90f4, 2, 1);
		IODelay(100);
	}
	{
		/* Android (kgsl active) GCC 0x171000 page: 004=1 150=3 250=3 300=0x10 15c=0x300003 */
		uint32_t vcb2 = 1;
		PE_parse_boot_argn("vgpucb", &vcb2, sizeof(vcb2));
		uint32_t g004 = rd(gccb, 0x4), g150 = rd(gccb, 0x150), g250 = rd(gccb, 0x250), g300 = rd(gccb, 0x300);
		if (vcb2 & 4) {
			rmw(gccb, 0x004, 0, 1);
			rmw(gccb, 0x150, 0, 1);
			rmw(gccb, 0x250, 0, 1);
			IODelay(100);
		}
		for (int k = 0; k < 3; k++) {
			IOLog("VGPU: SUMMARY gccx 004 %08x->%08x 008 %08x 014 %08x 150 %08x->%08x 154 %08x 250 %08x->%08x 300 %08x "
			    "gcca 000 %08x 008 %08x 010 %08x 020 %08x 14c %08x\n",
			    g004, rd(gccb, 0x4), rd(gccb, 0x8), rd(gccb, 0x14), g150, rd(gccb, 0x150), rd(gccb, 0x154),
			    g250, rd(gccb, 0x250), g300, rd(gcca, 0), rd(gcca, 8), rd(gcca, 0x10), rd(gcca, 0x20), rd(gcca, 0x14c));
		}
	}
	IOLog("VGPU: SUMMARY axi memnoc %08x->%08x snoc %08x->%08x ddrss %08x->%08x gpucc_memnoc %08x->%08x\n", c0,
	    rd(gccb, 0x10), c1, rd(gccb, 0x18), c2, rd(gccb, 0x15c), c3, cc_rd(0x90f4));

	/* a8xx_cp_init */
	out_pkt7(23, 1);                               /* CP_THREAD_CONTROL: no concurrent binning */
	out_ring(1u << 27);
	out_pkt7(72, 7);                                /* CP_ME_INIT */
	out_ring((1u << 0) | (1u << 1) | (1u << 3) | (1u << 6) | (1u << 8));
	out_ring(3);
	out_ring(0x20000000);
	out_ring(2);
	out_ring((uint32_t)(memb.iova + 0x1000));       /* pwrup reglist: zeroed = empty lists */
	out_ring((uint32_t)((memb.iova + 0x1000) >> 32));
	out_ring(1u << 31);
	if (!rb_flush("ME_INIT")) {
		return;
	}
	if (vgpu_mode >= 5) {
		/* a8xx hw_init: zap, then the CP leaves secure mode */
		if (zap_load()) {
			out_pkt7(102, 1);               /* CP_SET_SECURE_MODE */
			out_ring(0);
			rb_flush("SET_SECURE_MODE");
		}
		IOLog("VGPU: trust_cntl %08x\n", g_rd(R_SECVID_TRUST_CNTL));
	}
	/* a memory write as a liveness test (CP_MEM_WRITE to memptr + 0x100) */
	out_pkt7(61, 3);
	out_ring((uint32_t)(memb.iova + 0x100));
	out_ring((uint32_t)((memb.iova + 0x100) >> 32));
	out_ring(0xcafe0810);
	rb_flush("MEM_WRITE");
	IOLog("VGPU: SUMMARY mem_write readback %08x\n", ((volatile uint32_t *)memb.va)[0x40]);
	gpu_fill_test();
	gpu_fb_test();
	gpu_copy_test();
	rg_start();
}

static bool
fw_load_file(void)
{
	for (int i = 0; i < 120 && !topaz_root_mounted(); i++) {
		IOSleep(1000);
	}
	void *data = NULL;
	size_t size = 0;
	for (int i = 0; i < 30; i++) {
		if (topaz_fw_read(GMU_FW_PATH, &data, &size) == 0 && data != NULL && size > 0) {
			volcano_fw_gmu = (const uint8_t *)data;
			volcano_fw_gmu_size = size;
			IOLog("VGPU: GMU fw %s: %zu bytes\n", GMU_FW_PATH, size);
			return true;
		}
		IOSleep(1000);
	}
	IOLog("VGPU: GMU fw %s not readable\n", GMU_FW_PATH);
	return false;
}

static void
probe(void *, wait_result_t)
{
	uint32_t mode = 1;
	PE_parse_boot_argn("vgpu", &mode, sizeof(mode));
	vgpu_mode = mode;
	IOSleep(15000);
	base = (volatile uint8_t *)gpu_io_map(GPU_PHYS, GPU_MAP);
	smmu = (volatile uint8_t *)gpu_io_map(SMMU_PHYS, 0x40000);
	gcca = (volatile uint8_t *)gpu_io_map(GCC_A_PHYS, 0x1000);
	gccb = (volatile uint8_t *)gpu_io_map(GCC_B_PHYS, 0x1000);
	if (base == NULL || smmu == NULL || gcca == NULL || gccb == NULL) {
		IOLog("VGPU: map failed\n");
		return;
	}
	state("start");
	if (!power_cx()) {
		IOLog("VGPU: CX power-up failed, stop\n");
		state("fail");
		return;
	}
	state("cx on");
	uint32_t a0 = gmu_rd(GMU_AO_COUNTER_L);
	IODelay(100);
	uint32_t a1 = gmu_rd(GMU_AO_COUNTER_L);
	IOLog("VGPU: GMU fw_version %08x init_result %08x boot_cfg %08x cm3_cfg %08x sysreset %08x hfi_ctrl %08x "
	    "ao_spare %08x fence0 %08x aocnt %08x -> %08x\n",
	    gmu_rd(GMU_CORE_FW_VERSION), gmu_rd(GMU_CM3_FW_INIT_RESULT), gmu_rd(GMU_CM3_BOOT_CONFIG),
	    gmu_rd(GMU_CM3_CFG), gmu_rd(GMU_CM3_SYSRESET), gmu_rd(GMU_HFI_CTRL_STATUS),
	    gmu_rd(GMU_AO_SPARE_CNTL), gmu_rd(GMU_AHB_FENCE_RANGE_0), a0, a1);
	IOLog("VGPU: SMMU sCR0 %08x IDR0 %08x IDR1 %08x IDR2 %08x IDR7 %08x sGFSR %08x\n",
	    rd(smmu, 0x0), rd(smmu, 0x20), rd(smmu, 0x24), rd(smmu, 0x28), rd(smmu, 0x3c), rd(smmu, 0x48));
	smmu_dump();
	IOLog("VGPU: RSCC(gpu+0x50000) %08x %08x cx_misc %08x %08x\n",
	    rd(base, 0x50000), rd(base, 0x50004), rd(base, 0x9e000), rd(base, 0x9e004));
	if (!fw_load_file()) {
		IOLog("VGPU: probe done (no fw)\n");
		return;
	}
	if (mode >= 3) {
		gmu_boot();
	} else {
		tcm_test(mode >= 2);
	}
	IOLog("VGPU: probe done\n");
}

/* ---------------------------------------------------------------- RedwoodGPU backend (msm DRM for userland) */
/*
 * TopazAdreno.cpp's redwood_gpu_* forward here when volcano_rg_active(). Client buffers live at GPU VA
 * 0x40000000-0xffffffff in the CP's own tables (l1g) only. Submissions: CP_INDIRECT_BUFFER per IB on the
 * non-hwsched ring (wrapping), then caches cleaned, WAIT_FOR_IDLE and CP_MEM_WRITE of the fence to memptr+0x200.
 */
#define RG_RBN      8192u                       /* ring dwords (CP_RB_CNTL BUFSZ 12) */
#define RG_VA_START 0x40000000ull
#define RG_VA_END   0x100000000ull
static bool rg_ready;
static IOLock *rg_lock;
static uint32_t rg_seqno;
static struct { uint64_t start, size; } rg_free[512];
static unsigned rg_free_count;
static uint32_t rg_subs;
static uint32_t rg_last_n, rg_last_w;
static uint64_t rg_last_ib;

extern "C" void RedwoodGPUStart(void);

static void
rg_tlb_flush(void)
{
	sweet_dcache_clean((vm_offset_t)tables.va, (unsigned)tables.size);
	__asm__ volatile ("dsb sy" ::: "memory");
	volatile uint8_t *cb = gpu_cb();
	wr(cb, 0x618, 0);
	wr(cb, 0x7f0, 0);
	poll(cb, 0x7f4, 1, 0, 1000);
}

static inline void
rg_emit(uint32_t v)
{
	((volatile uint32_t *)rbb.va)[rb_wptr & (RG_RBN - 1)] = v;
	rb_wptr++;
}

static uint32_t
rg_ring_free(void)
{
	uint32_t rptr = g_rd(R_CP_RB_RPTR) & (RG_RBN - 1);
	return RG_RBN - 1 - (((rb_wptr & (RG_RBN - 1)) - rptr) & (RG_RBN - 1));
}

extern "C" bool volcano_rg_active(void) { return vgpu_mode == 5 && rg_lock != NULL; }
extern "C" bool volcano_rg_ready(void) { return rg_ready; }

extern "C" bool
volcano_rg_parameter(uint32_t which, uint64_t *value)
{
	uint32_t chip = 0x44030000, gmem = 0x100000;
	PE_parse_boot_argn("vchipid", &chip, sizeof(chip));
	PE_parse_boot_argn("vgmem", &gmem, sizeof(gmem));
	switch (which) {
	case 0x01: *value = 810; return true;
	case 0x02: *value = gmem; return true;
	case 0x03: *value = chip; return true;
	case 0x04: *value = 510000000ull; return true;
	case 0x05: *value = rg_ready ? ((uint64_t)g_rd(0x0981) << 32 | g_rd(0x0980)) : 0; return true;
	case 0x06: *value = 0x100000; return true;
	case 0x07: *value = 1; return true;
	case 0x08: case 0x09: case 0x0a: case 0x11: *value = 0; return true;
	case 0x10: *value = 16; return true;
	case 0x12: *value = 6; return true;
	case 0x13: *value = 0; return true;
	default: return false;
	}
}

extern "C" uint64_t
volcano_rg_address(uint64_t size)
{
	size = (size + 0xffff) & ~0xffffull;
	uint64_t a = 0;
	IOLockLock(rg_lock);
	for (unsigned i = 0; i < rg_free_count; i++) {
		if (rg_free[i].size >= size) {
			a = rg_free[i].start;
			rg_free[i].start += size;
			rg_free[i].size -= size;
			if (rg_free[i].size == 0) {
				memmove(&rg_free[i], &rg_free[i + 1], (--rg_free_count - i) * sizeof(rg_free[0]));
			}
			break;
		}
	}
	IOLockUnlock(rg_lock);
	return a;
}

extern "C" void
volcano_rg_address_free(uint64_t address, uint64_t size)
{
	size = (size + 0xffff) & ~0xffffull;
	IOLockLock(rg_lock);
	unsigned at;
	for (at = 0; at < rg_free_count && rg_free[at].start < address; at++) {
	}
	if (at > 0 && rg_free[at - 1].start + rg_free[at - 1].size == address) {
		rg_free[at - 1].size += size;
		if (at < rg_free_count && address + size == rg_free[at].start) {
			rg_free[at - 1].size += rg_free[at].size;
			memmove(&rg_free[at], &rg_free[at + 1], (--rg_free_count - at) * sizeof(rg_free[0]));
		}
	} else if (at < rg_free_count && address + size == rg_free[at].start) {
		rg_free[at].start = address;
		rg_free[at].size += size;
	} else if (rg_free_count < 512) {
		memmove(&rg_free[at + 1], &rg_free[at], (rg_free_count++ - at) * sizeof(rg_free[0]));
		rg_free[at].start = address;
		rg_free[at].size = size;
	}
	IOLockUnlock(rg_lock);
}

extern "C" bool
volcano_rg_map(uint64_t address, uint64_t phys, bool read_only)
{
	/* AP[2:1]: 01 EL0 RW (CP fetches are unprivileged), 11 RO */
	uint64_t ap = read_only ? (3ull << 6) : (1ull << 6);
	IOLockLock(rg_lock);
	bool ok = map_one(l1g, l2g, l3g, address, phys | PTE_PAGE | ap);
	IOLockUnlock(rg_lock);
	return ok;
}

extern "C" void
volcano_rg_mapped(void)
{
	IOLockLock(rg_lock);
	rg_tlb_flush();
	IOLockUnlock(rg_lock);
}

extern "C" void
volcano_rg_unmap(uint64_t address, uint64_t size)
{
	IOLockLock(rg_lock);
	for (uint64_t o = 0; o < size; o += 4096) {
		uint64_t va = address + o;
		uint32_t i1 = (uint32_t)(va >> 30), i2 = (uint32_t)((va >> 21) & 511), i3 = (uint32_t)((va >> 12) & 511);
		if (i1 < 4 && l3g[i1][i2] != NULL) {
			l3g[i1][i2][i3] = 0;
		}
	}
	rg_tlb_flush();
	IOLockUnlock(rg_lock);
}

extern "C" bool
volcano_rg_done(uint32_t fence)
{
	sweet_dcache_flush((vm_offset_t)memb.va + 0x200, 64);
	return (int32_t)(((volatile uint32_t *)memb.va)[0x80] - fence) >= 0;
}

extern "C" uint32_t volcano_rg_last(void) { return rg_seqno; }

extern "C" uint32_t
volcano_rg_submit(const uint64_t *addresses, const uint32_t *words, uint32_t count)
{
	uint32_t need = 4 * count + 16;
	if (!rg_ready || need >= RG_RBN / 2) {
		return 0;
	}
	IOLockLock(rg_lock);
	for (int spin = 0; rg_ring_free() < need && spin < 20000; spin++) {
		IODelay(100);
	}
	if (rg_ring_free() < need) {
		IOLockUnlock(rg_lock);
		return 0;
	}
	rg_emit(pkt7(23, 1));                           /* CP_THREAD_CONTROL: sync, BR */
	rg_emit((1u << 31) | (1u << 27) | 1);   /* keep concurrent binning disabled (avoids BR<->BV handshake) */
	for (uint32_t i = 0; i < count; i++) {
		rg_emit(pkt7(0x3f, 3));                 /* CP_INDIRECT_BUFFER */
		rg_emit((uint32_t)addresses[i]);
		rg_emit((uint32_t)(addresses[i] >> 32));
		rg_emit(words[i]);
	}
	if (++rg_seqno == 0) {
		rg_seqno = 1;
	}
	uint32_t fence = rg_seqno;
	rg_emit(pkt7(0x46, 1)); rg_emit(0x21);          /* CCU_CLEAN_COLOR */
	rg_emit(pkt7(0x46, 1)); rg_emit(0x20);          /* CCU_CLEAN_DEPTH */
	rg_emit(pkt7(0x46, 1)); rg_emit(0x31);          /* CACHE_CLEAN */
	rg_emit(pkt7(0x26, 0));                         /* CP_WAIT_FOR_IDLE */
	rg_emit(pkt7(61, 3));                           /* CP_MEM_WRITE fence -> memptr + 0x200 */
	rg_emit((uint32_t)(memb.iova + 0x200));
	rg_emit((uint32_t)((memb.iova + 0x200) >> 32));
	rg_emit(fence);
	__asm__ volatile ("dsb sy" ::: "memory");
	sweet_dcache_clean((vm_offset_t)rbb.va, (unsigned)rbb.size);
	g_wr(R_CP_RB_WPTR, rb_wptr & (RG_RBN - 1));
	rg_last_n = count; rg_last_ib = addresses[0]; rg_last_w = words[0];
	rg_subs++;
	IOLockUnlock(rg_lock);
	return fence;
}

extern "C" void
volcano_rg_report(const char *why)
{
	aperture(PIPE_BR);
	uint32_t sqe = g_rd(R_CP_SQE_STATUS_PIPE), hwf = g_rd(R_CP_HW_FAULT_PIPE), ints = g_rd(R_CP_INT_STATUS_PIPE);
	aperture(0);
	volatile uint8_t *cb = gpu_cb();
	for (int k = 0; k < 3; k++) {
		IOLog("VGPU: SUMMARY rg %s: fence %u done %u rptr %u wptr %u rbbm %08x sqe %08x hwf %08x int %08x CB FSR %08x FAR %08x%08x FSYNR0 %08x\n",
		    why, rg_seqno, ((volatile uint32_t *)memb.va)[0x80], g_rd(R_CP_RB_RPTR), rb_wptr & (RG_RBN - 1),
		    g_rd(R_RBBM_STATUS), sqe, hwf, ints, rd(cb, 0x58), rd(cb, 0x64), rd(cb, 0x60), rd(cb, 0x68));
	}
}

/* kern.sweet_gpu (bsd/dev/sweet_glyph.c): the RG state now, as text, for gl_test / rgprobe */
extern "C" int
volcano_rg_snapshot(char *s, int n)
{
	if (!rg_ready || memb.va == NULL) {
		return snprintf(s, n, "rg not ready");
	}
	IOLockLock(rg_lock);
	sweet_dcache_flush((vm_offset_t)memb.va + 0x200, 64);
	aperture(PIPE_BR);
	uint32_t sqe = g_rd(R_CP_SQE_STATUS_PIPE), hwf = g_rd(R_CP_HW_FAULT_PIPE), ints = g_rd(R_CP_INT_STATUS_PIPE);
	/* A8XX CP_IB1_BASE 0x900, REM 0x902, IB2 0x904/0x906, PROTECT_STATUS_PIPE 0x84f, SQE_STAT 0x8f0/0x8f1 */
	uint32_t ib1l = g_rd(0x900), ib1h = g_rd(0x901), ib1r = g_rd(0x902);
	uint32_t ib2l = g_rd(0x904), ib2h = g_rd(0x905), ib2r = g_rd(0x906), prot = g_rd(0x84f);
	uint32_t pc[4];
	for (int k = 0; k < 4; k++) {
		g_wr(0x8f0, (uint32_t)k);
		pc[k] = g_rd(0x8f1);
	}
	aperture(PIPE_DDE_BV);
	uint32_t bvsqe = g_rd(R_CP_SQE_STATUS_PIPE), bvhwf = g_rd(R_CP_HW_FAULT_PIPE), bvib = g_rd(0x900), bvr = g_rd(0x902);
	aperture(0);
	uint32_t rbbm1 = g_rd(0x13), rptrbv = g_rd(0x80a);
	IOLockUnlock(rg_lock);
	volatile uint8_t *cb = gpu_cb();
	return snprintf(s, n, "fence %u done %u subs %u rptr %u bv %u wptr %u rbbm %08x %08x sqe %08x hwf %08x int %08x prot %08x "
	    "ib1 %08x%08x rem %u ib2 %08x%08x rem %u pc %08x %08x %08x %08x bv sqe %08x hwf %08x ib1 %08x rem %u "
	    "last n %u ib %llx w %u FSR %08x FAR %08x%08x FSYNR0 %08x",
	    rg_seqno, ((volatile uint32_t *)memb.va)[0x80], rg_subs, g_rd(R_CP_RB_RPTR), rptrbv, rb_wptr & (RG_RBN - 1),
	    g_rd(R_RBBM_STATUS), rbbm1, sqe, hwf, ints, prot, ib1h, ib1l, ib1r, ib2h, ib2l, ib2r, pc[0], pc[1], pc[2], pc[3],
	    bvsqe, bvhwf, bvib, bvr, rg_last_n, (unsigned long long)rg_last_ib, rg_last_w, rd(cb, 0x58), rd(cb, 0x64),
	    rd(cb, 0x60), rd(cb, 0x68));
}

/* kern.sweet_gpu_peek: what the GPU itself reads at a GPU address (8 dwords via CP_MEM_TO_MEM into memb + 0x300) */
extern "C" int
volcano_rg_peek(uint64_t va, uint32_t *out)
{
	if (!rg_ready || memb.va == NULL) {
		return -1;
	}
	IOLockLock(rg_lock);
	for (int spin = 0; rg_ring_free() < 80 && spin < 20000; spin++) {
		IODelay(100);
	}
	if (rg_ring_free() < 80) {
		IOLockUnlock(rg_lock);
		return -2;
	}
	volatile uint32_t *m = (volatile uint32_t *)memb.va;
	for (int k = 0; k < 8; k++) {
		m[0xc0 + k] = 0xdead0000 | k;
	}
	sweet_dcache_flush((vm_offset_t)memb.va + 0x300, 32);
	rg_emit(pkt7(0x46, 1)); rg_emit(0x21);          /* CCU_CLEAN_COLOR */
	rg_emit(pkt7(0x46, 1)); rg_emit(0x31);          /* CACHE_CLEAN */
	rg_emit(pkt7(0x26, 0));                         /* CP_WAIT_FOR_IDLE */
	for (int k = 0; k < 8; k++) {
		uint64_t d = memb.iova + 0x300 + 4 * k, s = va + 4 * k;
		rg_emit(pkt7(0x73, 5));                 /* CP_MEM_TO_MEM, WAIT_FOR_MEM_WRITES */
		rg_emit(1u << 30);
		rg_emit((uint32_t)d); rg_emit((uint32_t)(d >> 32));
		rg_emit((uint32_t)s); rg_emit((uint32_t)(s >> 32));
	}
	if (++rg_seqno == 0) {
		rg_seqno = 1;
	}
	uint32_t fence = rg_seqno;
	rg_emit(pkt7(0x26, 0));
	rg_emit(pkt7(61, 3));
	rg_emit((uint32_t)(memb.iova + 0x200));
	rg_emit((uint32_t)((memb.iova + 0x200) >> 32));
	rg_emit(fence);
	__asm__ volatile ("dsb sy" ::: "memory");
	sweet_dcache_clean((vm_offset_t)rbb.va, (unsigned)rbb.size);
	g_wr(R_CP_RB_WPTR, rb_wptr & (RG_RBN - 1));
	int ok = 0;
	for (int spin = 0; spin < 2000; spin++) {
		sweet_dcache_flush((vm_offset_t)memb.va + 0x200, 64);
		if ((int32_t)(m[0x80] - fence) >= 0) {
			ok = 1;
			break;
		}
		IODelay(50);
	}
	sweet_dcache_flush((vm_offset_t)memb.va + 0x300, 32);
	for (int k = 0; k < 8; k++) {
		out[k] = m[0xc0 + k];
	}
	IOLockUnlock(rg_lock);
	return ok ? 0 : -3;
}

extern "C" void volcano_rg_stop(void) { rg_ready = false; }

/* in-kernel client: an IB in "client" memory doing a MEM_WRITE and an A2D fill of the FB, after the GPU sat idle */
static void
rg_selftest(void *, wait_result_t)
{
	uint32_t delay = 20;
	PE_parse_boot_argn("vrgdelay", &delay, sizeof(delay));
	IOSleep(delay * 1000);
	const uint64_t sz = 0x10000;
	uint8_t *kv = (uint8_t *)IOMallocAligned(sz, 0x4000);
	uint64_t va = kv ? volcano_rg_address(sz) : 0;
	if (va == 0) {
		IOLog("VGPU: SUMMARY rgtest no memory/va\n");
		return;
	}
	bzero(kv, sz);
	bool m = true;
	for (uint64_t o = 0; o < sz && m; o += 4096) {
		m = volcano_rg_map(va + o, ml_vtophys((vm_offset_t)(kv + o)), false);
	}
	volcano_rg_mapped();
	uint32_t *ib = (uint32_t *)kv;
	uint32_t n = 0;
	ib[n++] = pkt7(61, 3);                          /* MEM_WRITE va+0x8000 = 0x5eed0001 */
	ib[n++] = (uint32_t)(va + 0x8000);
	ib[n++] = (uint32_t)((va + 0x8000) >> 32);
	ib[n++] = 0x5eed0001;
	sweet_dcache_clean((vm_offset_t)kv, (unsigned)sz);
	uint64_t addr = va;
	uint32_t words = n;
	uint64_t t0 = mach_absolute_time(), ns = 0;
	uint32_t f = volcano_rg_submit(&addr, &words, 1);
	bool done = false;
	for (int i = 0; i < 2000 && f && !(done = volcano_rg_done(f)); i++) {
		IODelay(100);
	}
	absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
	sweet_dcache_flush((vm_offset_t)kv + 0x8000, 64);
	uint32_t got = *(volatile uint32_t *)(kv + 0x8000);
	/* a burst: 100 empty-ish submissions, fence latency */
	uint64_t t1 = mach_absolute_time(), ns2 = 0;
	uint32_t f2 = 0;
	for (int i = 0; i < 100; i++) {
		f2 = volcano_rg_submit(&addr, &words, 1);
	}
	bool done2 = false;
	for (int i = 0; i < 20000 && f2 && !(done2 = volcano_rg_done(f2)); i++) {
		IODelay(100);
	}
	absolutetime_to_nanoseconds(mach_absolute_time() - t1, &ns2);
	for (int k = 0; k < 3; k++) {
		IOLog("VGPU: SUMMARY rgtest map %d fence %u %s %llu us got %08x (want 5eed0001) va %#llx burst100 f %u %s %llu us\n",
		    m, f, done ? "DONE" : "TIMEOUT", ns / 1000, got, va, f2, done2 ? "DONE" : "TIMEOUT", ns2 / 1000);
	}
	if (!done || !done2) {
		volcano_rg_report("selftest");
	}
}

extern "C" unsigned int vm_page_free_count, vm_page_wire_count;
/* every 10 s: free / wired pages and the ring, to find the ~100 s kmem_alloc KERN_NO_SPACE panic */
static void
mem_watch(void *, wait_result_t)
{
	for (int i = 0; i < 60; i++) {
		IOSleep(10000);
		IOLog("VGPU: SUMMARY memw t%d free %u wired %u rptr %u wptr %u subs %u\n", (i + 1) * 10,
		    vm_page_free_count, vm_page_wire_count, g_rd(R_CP_RB_RPTR), (unsigned)rb_wptr, (unsigned)rg_subs);
	}
}

/* after the boot tests (vgpu=5): hand the GPU to RedwoodGPU */
static void
rg_start(void)
{
	rg_lock = IOLockAlloc();
	rg_free[0].start = RG_VA_START;
	rg_free[0].size = RG_VA_END - RG_VA_START;
	rg_free_count = 1;
	((volatile uint32_t *)memb.va)[0x80] = 0;
	sweet_dcache_clean((vm_offset_t)memb.va, (unsigned)memb.size);
	rg_ready = true;
	thread_t t;
	if (kernel_thread_start(mem_watch, NULL, &t) == KERN_SUCCESS) {
		thread_deallocate(t);
	}
	uint32_t pub = 1;
	PE_parse_boot_argn("vrgpub", &pub, sizeof(pub));
	if (!pub) {
		IOLog("VGPU: SUMMARY Adreno 810 ready, RedwoodGPU NOT published (vrgpub=0)\n");
		return;
	}
	RedwoodGPUStart();
	IOLog("VGPU: SUMMARY Adreno 810 ready, RedwoodGPU published (tables used %u)\n", tables_used);
	if (kernel_thread_start(rg_selftest, NULL, &t) == KERN_SUCCESS) {
		thread_deallocate(t);
	}
}

extern "C" void sweet_glyph_test(void);
extern "C" int sweet_i2c7_init(void);
extern "C" int sweet_pmic_cam_gpio(int gpio, int high);
extern "C" int sweet_cam_probe(void);
extern "C" int sweet_i2c7_read(uint8_t addr, uint8_t reg, uint8_t *buf, unsigned len);
extern "C" int sweet_i2c7_write(uint8_t addr, uint8_t reg, uint8_t val);

static void
wl_dump(int e7, uint8_t (*w)[12], int *f, const char *tag)
{
	for (int j = 0; j < 2 && !e7; j++) {
		for (int t = 0; t < 3; t++) {
			f[j] = 0;
			for (int r = 0; r < 12; r++) {
				f[j] |= sweet_i2c7_read(j ? 0x61 : 0x35, (uint8_t)r, &w[j][r], 1);
			}
			if (!f[j]) {
				break;
			}
			IOSleep(20);
		}
	}
	for (int k = 0; k < 3; k++) {
		for (int j = 0; j < 2; j++) {
			IOLog("@@C@@ %s i2c7 %d wl%02x %d: %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x\n",
			    tag, e7, j ? 0x61 : 0x35, f[j], w[j][0], w[j][1], w[j][2], w[j][3], w[j][4], w[j][5],
			    w[j][6], w[j][7], w[j][8], w[j][9], w[j][10], w[j][11]);
		}
	}
}

static void
glyph_thread(void *, wait_result_t)
{
	uint32_t vg = 0;
	PE_parse_boot_argn("vglyph", &vg, sizeof(vg));
	IOSleep(8000);
	/*
	 * camera LDO PMICs WL28681 (Android wl28681-regulator.c probe): both power up at 0x35.
	 * Hold gpio3 chip in reset, release gpio4 chip, reprogram it to 0x61 (reg 0x12 = 2), then release gpio3.
	 */
	int e7 = sweet_i2c7_init();
	int p0 = sweet_pmic_cam_gpio(0, 0);
	int p1 = sweet_pmic_cam_gpio(1, 0);
	IOSleep(11);
	int p2 = sweet_pmic_cam_gpio(1, 1);
	IOSleep(11);
	int wa = e7 ? -9 : sweet_i2c7_write(0x35, 0x12, 0x02);
	IOSleep(2);
	int p3 = sweet_pmic_cam_gpio(0, 1);
	IOSleep(11);
	IOLog("@@P@@ seq %d %d %d %d readdr %d\n", p0, p1, p2, p3, wa);
	uint8_t w[2][12] = {};
	int f[2] = { -1, -1 };
	wl_dump(e7, w, f, "init");
	/* slot0 (main s5kgn9) supplies on chip 0x35: LDO1 vdig 1.048 V, LDO3 vana 2.804 V, LDO4 vio 1.804 V, LDO6 3.004 V */
	if (!e7 && !f[0] && w[0][0] == 0x0d) {
		int v = 0;
		v |= sweet_i2c7_write(0x35, 0x04, 0x45);
		v |= sweet_i2c7_write(0x35, 0x06, 0xb3);
		v |= sweet_i2c7_write(0x35, 0x07, 0x36);
		v |= sweet_i2c7_write(0x35, 0x09, 0xcc);
		v |= sweet_i2c7_write(0x35, 0x03, (uint8_t)(w[0][3] | 0x08));      /* vio first */
		IOSleep(2);
		v |= sweet_i2c7_write(0x35, 0x03, (uint8_t)(w[0][3] | 0x08 | 0x04 | 0x20));
		IOSleep(2);
		v |= sweet_i2c7_write(0x35, 0x03, (uint8_t)(w[0][3] | 0x2d));
		IOSleep(5);
		uint8_t en = 0, sq = 0, uv = 0, oc = 0;
		sweet_i2c7_read(0x35, 0x03, &en, 1);
		sweet_i2c7_read(0x35, 0x0f, &sq, 1);
		sweet_i2c7_read(0x35, 0x18, &uv, 1);
		sweet_i2c7_read(0x35, 0x19, &oc, 1);
		for (int k = 0; k < 3; k++) {
			IOLog("@@C@@ ldo on wr %d en %02x seq %02x uvp %02x ocp %02x\n", v, en, sq, uv, oc);
		}
		wl_dump(e7, w, f, "ldo");
		IOSleep(10);
		int cid = sweet_cam_probe();
		for (int k = 0; k < 3; k++) {
			IOLog("@@K@@ cam probe result %d (%#x)\n", cid, cid);
		}
	}
	if (vg & 1) {
		sweet_glyph_test();
	}
}
#endif /* VOLCANO */

extern "C" void
volcano_adreno_init(void)
{
#if defined(VOLCANO)
	uint32_t on = 0, vg = 0;
	if (PE_parse_boot_argn("vglyph", &vg, sizeof(vg)) && vg) {
		thread_t gt;
		if (kernel_thread_start(glyph_thread, NULL, &gt) == KERN_SUCCESS) {
			thread_deallocate(gt);
		}
	}
	if (!PE_parse_boot_argn("vgpu", &on, sizeof(on)) || on == 0) {
		return;
	}
	thread_t t;
	if (kernel_thread_start(probe, NULL, &t) == KERN_SUCCESS) {
		thread_deallocate(t);
	}
#endif
}
