/* SPDX-License-Identifier: GPL-2.0 */
/*
 * The boards vgsp.ko knows: architecture, GA10x and AD10x variant table and
 * chip capabilities. It uses no kernel interface, so
 * tests/unit/board_caps_test.c builds it in userspace.
 */
#ifndef VGSP_BOARD_H
#define VGSP_BOARD_H

/*
 * A userspace includer provides u8, u16, u32, u64, bool, BIT() and
 * ARRAY_SIZE().
 */
#ifdef __KERNEL__
#include <linux/bits.h>
#include <linux/kernel.h>
#include <linux/types.h>
#endif

/*
 * Physical / virtual GPU silicon family supported by vgsp.ko.
 * Orthogonal axes:
 *   - is_blackwell (GB10B | GB202): 57-bit GMMU v3, 64 MiB BAR0, CA6F GPFIFO
 *   - is_0fb       (GB10B only):    unified LPDDR5X (no discrete GDDR BAR1)
 *   - has_fb       (TU104 | GA102 | AD102 | GB202): discrete GDDR6/6X/7 Host PMA
 */
enum vgsp_gpu_arch {
	VGSP_ARCH_TU104 = 0,	/* Turing TU104/TU102 (RTX 2080/S/Ti, 0x1ed3) */
	VGSP_ARCH_GA102 = 1,	/* Ampere GA102/GA104 (RTX 3090/3080/A4000) */
	VGSP_ARCH_GB10B = 2,	/* Blackwell SoC GB10/GB20B (DGX Spark, 0x2e12) */
	VGSP_ARCH_GB202 = 3,	/* Blackwell PCIe GB202 (RTX 5090, 0x2b85) */
	VGSP_ARCH_AD102 = 4,	/* Ada Lovelace AD10x (RTX 4090, 0x2684) */
};

/*
 * Ampere GA10x & Ada Lovelace AD10x variants.  Both families share the same
 * FWSEC V3 / BROM RSA3K / Booter / RISC-V / 49-bit GMMU v2 / 32-bit BAR0 /
 * AMPERE_CHANNEL_GPFIFO_A (0xc56f) / AMPERE_DMA_COPY_B (0xc7b5) low-level
 * hardware path; Ada adds arch_id=0x19, ADA_A (0xc997) / ADA_COMPUTE_A
 * (0xc9c0) / NVC9B0 / NVC9B7 classes, and ad102 booter/signature firmware.
 */
#define VGSP_PCI_DEVICE_GA102_RTX3090TI	0x2203u
#define VGSP_PCI_DEVICE_GA102_RTX3090	0x2204u
#define VGSP_PCI_DEVICE_GA102_RTX3080	0x2206u
#define VGSP_PCI_DEVICE_GA102_RTX3080TI	0x2208u
#define VGSP_PCI_DEVICE_GA102_RTX3080_12G 0x220au
#define VGSP_PCI_DEVICE_GA102_RTX3080_LHR 0x2216u
#define VGSP_PCI_DEVICE_GA102_RTXA6000	0x2230u
#define VGSP_PCI_DEVICE_GA102_RTXA5000	0x2231u
#define VGSP_PCI_DEVICE_GA104_RTX3070TI	0x2482u
#define VGSP_PCI_DEVICE_GA104_RTX3070	0x2484u
#define VGSP_PCI_DEVICE_GA104_RTX3070_LHR 0x2488u
#define VGSP_PCI_DEVICE_GA104_RTXA4000	0x24b0u
#define VGSP_PCI_DEVICE_AD102_RTX4090	0x2684u
#define VGSP_PCI_DEVICE_AD102_RTX4090D	0x2685u
#define VGSP_PCI_DEVICE_AD102_RTX6000ADA 0x26b1u
#define VGSP_PCI_DEVICE_AD102_L40	0x26b5u
#define VGSP_PCI_DEVICE_AD102_L40S	0x26b9u
#define VGSP_PCI_DEVICE_AD103_RTX4080S	0x2702u
#define VGSP_PCI_DEVICE_AD103_RTX4080	0x2704u
#define VGSP_PCI_DEVICE_AD103_RTX4070TIS 0x2705u
#define VGSP_PCI_DEVICE_AD104_RTX4070TI	0x2782u
#define VGSP_PCI_DEVICE_AD104_RTX4070S	0x2783u
#define VGSP_PCI_DEVICE_AD104_RTX4070	0x2786u
#define VGSP_PCI_DEVICE_AD104_RTX4000SFF 0x27b0u
#define VGSP_PCI_DEVICE_AD104_RTX4500ADA 0x27b1u
#define VGSP_PCI_DEVICE_AD104_RTX4000ADA 0x27b2u
#define VGSP_PCI_DEVICE_AD104_L4	0x27b8u
#define VGSP_PCI_DEVICE_AD106_RTX4060TI	0x2803u
#define VGSP_PCI_DEVICE_AD106_RTX4060TI16 0x2805u
#define VGSP_PCI_DEVICE_AD106_RTX4060	0x2808u
#define VGSP_PCI_DEVICE_AD106_RTX4070M	0x2820u
#define VGSP_PCI_DEVICE_AD106_RTX3000M	0x2838u
#define VGSP_PCI_DEVICE_AD106_RTX4070M2	0x2860u
#define VGSP_PCI_DEVICE_AD107_RTX4060	0x2882u
#define VGSP_PCI_DEVICE_AD107_RTX4060M	0x28a0u
#define VGSP_PCI_DEVICE_AD107_RTX4050M	0x28a1u
#define VGSP_PCI_DEVICE_AD107_RTX2000ADA 0x28b0u
#define VGSP_PCI_DEVICE_AD107_RTX4060M2	0x28e0u
#define VGSP_PCI_DEVICE_AD107_RTX4050M2	0x28e1u
#define VGSP_PCI_DEVICE_GB202_RTX5090	0x2b85u
#define VGSP_PCI_DEVICE_GB202_RTX5090D	0x2b87u
#define VGSP_PCI_DEVICE_GB202_PRO6000W	0x2bb1u
#define VGSP_PCI_DEVICE_GB202_PRO6000MQ	0x2bb3u
#define VGSP_PCI_DEVICE_GB202_PRO5000	0x2bb4u
#define VGSP_PCI_DEVICE_GB202_PRO6000S	0x2bb5u
#define VGSP_PCI_DEVICE_GB203_RTX5070TI	0x2c05u

/*
 * Chip capabilities. Each one names what a code path relies on, so a path is
 * enabled by a chip's entry in vgsp_ga10x_variant() and never by a PCI ID.
 * Enabling a path on another GA10x board is one table change; please run the
 * guest suites on that board when doing it.
 *
 * VGSP_CAP_EXACT_CHANNELS: Linux guests. The RM emulation registers every VA
 *	space and USERD that the guest declares (also UVM's internal channel VA
 *	space), and the semaphore service and the hardware lanes resolve each
 *	channel in its own VA space. Nothing is guessed from memory contents,
 *	fanned out to other VA spaces or taken from another client.
 * VGSP_CAP_WINDOWS: Windows (WDDM) guests. Boot registers that the Windows
 *	driver reads, the WDDM kernel copy channels run by the CeUtils service
 *	(semaphores, releases, interrupts) and video memory reads for them.
 * VGSP_CAP_HW_VIDEO: NVENC and NVDEC channels on hardware lanes. Needs the
 *	NVENC0 and NVDEC0 lane engines (GSP_PHYS_VIDEO_ENGINES) and
 *	VGSP_CAP_RUNLIST_TOKEN.
 * VGSP_CAP_RUNLIST_TOKEN: work submit tokens of hardware lanes come from the
 *	physical FIFO table (runlist in bits 22:16), never from a failed
 *	GET_WORK_SUBMIT_TOKEN that echoed a value.
 * VGSP_CAP_LANE_VA_EXT: 192 copy and video lane slots per VA space instead
 *	of 32 (reserved guest VA up to 0xfc78000000). VGSP_CAP_EXACT_CHANNELS
 *	needs it: an exact channel is serviced on a lane only, so with 32 slots
 *	the 33rd copy channel of a VA space would never run.
 * VGSP_CAP_COHERENT_LADDER: the host lanes' system memory (page directory,
 *	probe pushbuffer, polled semaphore) is mapped coherent (SYS_COH, VOL).
 * VGSP_CAP_SCRUB_EXEC: the semaphore service runs the copies and fills that
 *	the guest RM's CeUtils channel pushes (the scrub of freed video memory)
 *	before it reports their completion, with one record per CeUtils channel.
 *	Without it, completion is reported as on TU104 and nothing is executed.
 * VGSP_CAP_DIE_GR: the GR setup takes the GPC count and the TPC count of
 *	SET_SHADER_LOCAL_MEMORY_NON_THROTTLED from this table instead of the
 *	TU104 values (6 GPCs, 24 TPCs).
 * VGSP_CAP_SHARED_NOTIF: 16 hardware lanes share one video memory block for
 *	their error notifiers instead of one 64 KiB block each.
 * VGSP_CAP_FB_ORIGIN_2M: Linux guests are told that an FB region starting at
 *	address 0 starts at 2 MiB, so address 0 stays free for "not known".
 * VGSP_CAP_PERF_DEFAULTS: the submit path defaults measured on this board
 *	with Linux guests (page table walk skip, no settle window after queries,
 *	async compute in the graphics TSG, GDDR6 from 2 MiB, BINAPI query 7
 *	reply, interrupt view). Each has a module parameter that overrides it.
 * VGSP_CAP_EMU_KICK: guest writes of NV_PGSP_QUEUE_HEAD(0), the TLB
 *	invalidate triggers and the L2/FB cache-op registers wake the emulation
 *	thread at once instead of at its next poll, where they trap: on
 *	Turing and Ampere the page of NV_PGSP_QUEUE_HEAD(0) is mapped into the
 *	guest, so a queued RPC waits for the poll. Enabled across all boards.
 * VGSP_CAP_L2_INVAL_FAST: the L2 invalidates that the host does for a
 *	guest's dropped MEM_OP_D entry may skip peermem, as
 *	gsp_phys_verb_l2_mode selects (auto: only with the board flag
 *	l2_skip_peermem; otherwise both), and failed Linux-guest
 *	L2 invalidates hold and retry up to 1 s. Enabled on all discrete GPUs.
 * VGSP_CAP_FROZEN_FAULT: with VGSP_CAP_EXACT_CHANNELS, a lane whose VA space
 *	mirror is frozen (a channel on it was not freed) is faulted when it has
 *	new work, and its channel is failed in the guest. Enabled on all
 *	exact-channel discrete GPUs.
 * VGSP_CAP_RPC_SEQ_MATCH: once one harmless RM control proves at boot that
 *	GSP-RM echoes rpc.sequence, every host RM request carries its own
 *	sequence and a reply is taken only by the request it answers; a late
 *	reply of an earlier request is dropped. Without the echo, replies stay
 *	matched by RPC function. Self-probing; enabled on all discrete GPUs.
 * VGSP_CAP_CHAN_CONTAIN: when GSP-RM reports a channel error on a host lane
 *	(OS_ERROR_LOG with a channel-fatal Xid that names exactly that lane),
 *	the lane is contained: the host submits nothing more on it, the
 *	verbatim lane is failed (the guest sees a channel error, or a TDR on
 *	Windows), and its teardown preempts the TSG without waiting. Enabled on
 *	all discrete GPUs.
 * VGSP_CAP_WDDM_SW_STRIP: on a Windows (WDDM) guest, every software
 *	method on subchannels 5 and 6 (SET_OBJECT and methods from 0x100 up,
 *	where the guest binds its software class) is cut out of every batch
 *	of every lane before the host PBDMA sees it; host methods below 0x100
 *	stay. Enabled on all discrete GPUs.
 * VGSP_CAP_COMPR_INFO: at load the host queries and logs the physical
 *	compression setup (memory system static config, compbit backing store,
 *	L2/LTC/ROP/ZCULL info) and ensures the GDDR6 pool never overlaps the
 *	compbit store. Enabled on all discrete non-Blackwell (GMMU v2) GPUs.
 * VGSP_CAP_ZBC_TABLE: with gsp_phys_zbc_table=1, the host reads the
 *	physical ZBC clear tables (color, depth, stencil) at load and answers
 *	a guest's GET_ZBC_CLEAR_TABLE_SIZE and GET_ZBC_CLEAR_TABLE_ENTRY
 *	(0x90960106, 0x90960107) from them (default 0: fixed reply). Enabled on
 *	all discrete GPUs.
 * VGSP_CAP_GUEST_COMPR: with gsp_phys_compr_guest=1 (default) and the
 *	physical RM in raw compression mode with compbit backing clear of the
 *	pool, guests are told their video memory supports compression and their
 *	pages in GDDR6 keep their compressible kinds; host copies and scrubs go
 *	through those kinds. Enabled on all discrete non-Blackwell GPUs.
 * VGSP_CAP_LOW_FB_GDDR6: Linux guests with exact channels and
 *	VGSP_CAP_PERF_DEFAULTS move guest video memory into GDDR6 from 64 KiB
 *	(block 0 stays in the shadow) instead of from 2 MiB: an R570 guest
 *	keeps its FB region at 0 and places render targets there once its boot
 *	session frees the memory. Windows guests do so as well where
 *	gsp_phys_gddr6_wddm_low selects it (auto: only with the board flag
 *	wddm_low_fb_gddr6): their driver places small buffers there.
 *	Enabled on all discrete GPUs.
 * VGSP_CAP_QUICK_FREE_REPLY: Linux guests (and host-video clients) receive
 *	emulated FREE and DUP_OBJECT replies immediately without the legacy
 *	2 ms busy-wait (free_reply_delay_us=-1 auto). Windows guests keep 2 ms
 *	by default until qualified without it. Enabled across all boards.
 * VGSP_CAP_WDDM_PAGING_CE: Windows WDDM copy and video channels in a VAS
 *	marked as WDDM paging (va_lo == 0x40000000 or an alias of 0xff000870)
 *	keep hardware CE/video lanes, as before 1.0.10. Channels in 0xff000870
 *	itself and process 4 still stay on the emulated path. Enabled on all
 *	non-Blackwell discrete GPUs (TU104, GA10x, AD10x); Blackwell keeps the
 *	1.0.10 exclusion.
 */
#define VGSP_CAP_EXACT_CHANNELS		BIT(0)
#define VGSP_CAP_WINDOWS		BIT(1)
#define VGSP_CAP_HW_VIDEO		BIT(2)
#define VGSP_CAP_RUNLIST_TOKEN		BIT(3)
#define VGSP_CAP_LANE_VA_EXT		BIT(4)
#define VGSP_CAP_COHERENT_LADDER	BIT(5)
#define VGSP_CAP_SCRUB_EXEC		BIT(6)
#define VGSP_CAP_DIE_GR			BIT(7)
#define VGSP_CAP_SHARED_NOTIF		BIT(8)
#define VGSP_CAP_FB_ORIGIN_2M		BIT(9)
#define VGSP_CAP_PERF_DEFAULTS		BIT(10)
#define VGSP_CAP_EMU_KICK		BIT(11)
#define VGSP_CAP_L2_INVAL_FAST		BIT(12)
#define VGSP_CAP_FROZEN_FAULT		BIT(13)
#define VGSP_CAP_COMPR_INFO		BIT(15)
#define VGSP_CAP_ZBC_TABLE		BIT(16)
#define VGSP_CAP_RPC_SEQ_MATCH		BIT(17)
#define VGSP_CAP_CHAN_CONTAIN		BIT(18)
#define VGSP_CAP_WDDM_SW_STRIP		BIT(19)
#define VGSP_CAP_GUEST_COMPR		BIT(20)
#define VGSP_CAP_LOW_FB_GDDR6		BIT(21)
#define VGSP_CAP_QUICK_FREE_REPLY	BIT(22)
#define VGSP_CAP_WDDM_PAGING_CE		BIT(23)

#define VGSP_GA10X_FULL_CAPS ( \
	VGSP_CAP_EXACT_CHANNELS | VGSP_CAP_WINDOWS | \
	VGSP_CAP_HW_VIDEO | VGSP_CAP_RUNLIST_TOKEN | \
	VGSP_CAP_LANE_VA_EXT | VGSP_CAP_COHERENT_LADDER | \
	VGSP_CAP_SCRUB_EXEC | VGSP_CAP_DIE_GR | \
	VGSP_CAP_SHARED_NOTIF | VGSP_CAP_FB_ORIGIN_2M | \
	VGSP_CAP_PERF_DEFAULTS | VGSP_CAP_EMU_KICK | \
	VGSP_CAP_L2_INVAL_FAST | VGSP_CAP_FROZEN_FAULT | \
	VGSP_CAP_COMPR_INFO | VGSP_CAP_ZBC_TABLE | \
	VGSP_CAP_RPC_SEQ_MATCH | VGSP_CAP_CHAN_CONTAIN | \
	VGSP_CAP_WDDM_SW_STRIP | VGSP_CAP_GUEST_COMPR | \
	VGSP_CAP_LOW_FB_GDDR6 | VGSP_CAP_QUICK_FREE_REPLY | \
	VGSP_CAP_WDDM_PAGING_CE)

struct vgsp_ga10x_variant {
	u16 pci_device;
	u8 arch_id;		/* NV_PMC_BOOT_42[28:24]: 0x17=GA10x, 0x19=AD10x */
	u8 impl;		/* NV_PMC_BOOT_0[23:20]: 2/3/4/6/7 */
	u8 n_gpc;
	u8 tpc_per_gpc;
	u8 sm_per_tpc;
	u32 vram_budget_mb;	/* guest-allocatable VRAM after GSP/WPR2 */
	const char *name;	/* NV2080_CTRL_CMD_GPU_GET_NAME_STRING */
	const char *vbios_fw;	/* optional /lib/firmware override */
	u32 caps;		/* VGSP_CAP_* */
	u32 ce_fault_buf_size;	/* copy engine fault/method buffer, 0 = default */
	u16 gpc_min_mhz;	/* optional explicit GPC floor MHz, 0 = auto P0 max */
};

/*
 * One entry per Ampere GA10x board (consumer GeForce and workstation share
 * full capability parity). The die check in gsp_phys_probe() compares .impl
 * with PMC_BOOT_0. An unknown ID falls back to the first entry's die data
 * without inheriting capabilities.
 */
static inline const struct vgsp_ga10x_variant *vgsp_ga10x_variant(u16 dev_id)
{
	static const struct vgsp_ga10x_variant variants[] = {
		{
			.pci_device = VGSP_PCI_DEVICE_GA102_RTX3090, .impl = 0x2,
			.n_gpc = 7, .tpc_per_gpc = 6, .sm_per_tpc = 2,
			.vram_budget_mb = 22528,	/* 24 GiB GDDR6X */
			.name = "NVIDIA GeForce RTX 3090",
			.vbios_fw = "ga102_vbios.bin",
			.caps = VGSP_GA10X_FULL_CAPS,
			.ce_fault_buf_size = 0x5000,
		},
		{
			.pci_device = VGSP_PCI_DEVICE_GA102_RTX3090TI, .impl = 0x2,
			.n_gpc = 7, .tpc_per_gpc = 6, .sm_per_tpc = 2,
			.vram_budget_mb = 22528,	/* 24 GiB GDDR6X */
			.name = "NVIDIA GeForce RTX 3090 Ti",
			.vbios_fw = "ga102_vbios.bin",
			.caps = VGSP_GA10X_FULL_CAPS,
			.ce_fault_buf_size = 0x5000,
		},
		{
			.pci_device = VGSP_PCI_DEVICE_GA102_RTX3080TI, .impl = 0x2,
			.n_gpc = 7, .tpc_per_gpc = 6, .sm_per_tpc = 2,
			.vram_budget_mb = 10240,	/* 12 GiB GDDR6X */
			.name = "NVIDIA GeForce RTX 3080 Ti",
			.vbios_fw = "ga102_vbios.bin",
			.caps = VGSP_GA10X_FULL_CAPS,
			.ce_fault_buf_size = 0x5000,
		},
		{
			.pci_device = VGSP_PCI_DEVICE_GA102_RTX3080_12G, .impl = 0x2,
			.n_gpc = 6, .tpc_per_gpc = 6, .sm_per_tpc = 2,
			.vram_budget_mb = 10240,	/* 12 GiB GDDR6X */
			.name = "NVIDIA GeForce RTX 3080 12GB",
			.vbios_fw = "ga102_vbios.bin",
			.caps = VGSP_GA10X_FULL_CAPS,
			.ce_fault_buf_size = 0x5000,
		},
		{
			.pci_device = VGSP_PCI_DEVICE_GA102_RTX3080, .impl = 0x2,
			.n_gpc = 6, .tpc_per_gpc = 6, .sm_per_tpc = 2,
			.vram_budget_mb = 8192,		/* 10 GiB GDDR6X */
			.name = "NVIDIA GeForce RTX 3080",
			.vbios_fw = "ga102_vbios.bin",
			.caps = VGSP_GA10X_FULL_CAPS,
			.ce_fault_buf_size = 0x5000,
		},
		{
			.pci_device = VGSP_PCI_DEVICE_GA102_RTX3080_LHR, .impl = 0x2,
			.n_gpc = 6, .tpc_per_gpc = 6, .sm_per_tpc = 2,
			.vram_budget_mb = 8192,		/* 10 GiB GDDR6X */
			.name = "NVIDIA GeForce RTX 3080",
			.vbios_fw = "ga102_vbios.bin",
			.caps = VGSP_GA10X_FULL_CAPS,
			.ce_fault_buf_size = 0x5000,
		},
		{
			.pci_device = VGSP_PCI_DEVICE_GA102_RTXA6000, .impl = 0x2,
			.n_gpc = 7, .tpc_per_gpc = 6, .sm_per_tpc = 2,
			.vram_budget_mb = 45056,	/* 48 GiB GDDR6 */
			.name = "NVIDIA RTX A6000",
			.vbios_fw = "ga102_vbios.bin",
			.caps = VGSP_GA10X_FULL_CAPS,
			.ce_fault_buf_size = 0x5000,
		},
		{
			.pci_device = VGSP_PCI_DEVICE_GA102_RTXA5000, .impl = 0x2,
			.n_gpc = 7, .tpc_per_gpc = 5, .sm_per_tpc = 2,
			.vram_budget_mb = 21504,	/* 24 GiB GDDR6 */
			.name = "NVIDIA RTX A5000",
			.vbios_fw = "ga102_vbios.bin",
			.caps = VGSP_GA10X_FULL_CAPS,
			.ce_fault_buf_size = 0x5000,
		},
		{
			.pci_device = VGSP_PCI_DEVICE_GA104_RTX3070TI, .impl = 0x4,
			.n_gpc = 6, .tpc_per_gpc = 4, .sm_per_tpc = 2,
			.vram_budget_mb = 6144,		/* 8 GiB GDDR6X */
			.name = "NVIDIA GeForce RTX 3070 Ti",
			.vbios_fw = "ga104_vbios.bin",
			.caps = VGSP_GA10X_FULL_CAPS,
			.ce_fault_buf_size = 0x5000,
		},
		{
			.pci_device = VGSP_PCI_DEVICE_GA104_RTX3070, .impl = 0x4,
			.n_gpc = 6, .tpc_per_gpc = 4, .sm_per_tpc = 2,
			.vram_budget_mb = 6144,		/* 8 GiB GDDR6 */
			.name = "NVIDIA GeForce RTX 3070",
			.vbios_fw = "ga104_vbios.bin",
			.caps = VGSP_GA10X_FULL_CAPS,
			.ce_fault_buf_size = 0x5000,
		},
		{
			.pci_device = VGSP_PCI_DEVICE_GA104_RTX3070_LHR, .impl = 0x4,
			.n_gpc = 6, .tpc_per_gpc = 4, .sm_per_tpc = 2,
			.vram_budget_mb = 6144,		/* 8 GiB GDDR6 */
			.name = "NVIDIA GeForce RTX 3070",
			.vbios_fw = "ga104_vbios.bin",
			.caps = VGSP_GA10X_FULL_CAPS,
			.ce_fault_buf_size = 0x5000,
		},
		{
			.pci_device = VGSP_PCI_DEVICE_GA104_RTXA4000, .impl = 0x4,
			.n_gpc = 6, .tpc_per_gpc = 4, .sm_per_tpc = 2,	/* 48 SM */
			/* 16 GiB GDDR6, 15 GiB usable with ECC (default on) */
			.vram_budget_mb = 13312,
			.name = "NVIDIA RTX A4000",
			.vbios_fw = "ga104_vbios.bin",
			.caps = VGSP_GA10X_FULL_CAPS,
			/* What the guest RM declares with 570.144 on GA104. */
			.ce_fault_buf_size = 0x5000,
			/* Measured sustained GPC floor on the RTX A4000. */
			.gpc_min_mhz = 1920,
		},
		/* Ada Lovelace AD10x family (arch_id = 0x19) */
		{
			.pci_device = VGSP_PCI_DEVICE_AD102_RTX4090,
			.arch_id = 0x19, .impl = 0x2,
			.n_gpc = 11, .tpc_per_gpc = 6, .sm_per_tpc = 2,	/* 128 SM */
			.vram_budget_mb = 22528,	/* 24 GiB GDDR6X */
			.name = "NVIDIA GeForce RTX 4090",
			.vbios_fw = "ad102_vbios.bin",
			.caps = VGSP_GA10X_FULL_CAPS,
			.ce_fault_buf_size = 0x5000,
		},
		{
			.pci_device = VGSP_PCI_DEVICE_AD102_RTX4090D,
			.arch_id = 0x19, .impl = 0x2,
			.n_gpc = 10, .tpc_per_gpc = 6, .sm_per_tpc = 2,
			.vram_budget_mb = 22528,	/* 24 GiB GDDR6X */
			.name = "NVIDIA GeForce RTX 4090 D",
			.vbios_fw = "ad102_vbios.bin",
			.caps = VGSP_GA10X_FULL_CAPS,
			.ce_fault_buf_size = 0x5000,
		},
		{
			.pci_device = VGSP_PCI_DEVICE_AD102_RTX6000ADA,
			.arch_id = 0x19, .impl = 0x2,
			.n_gpc = 12, .tpc_per_gpc = 6, .sm_per_tpc = 2,	/* 142 SM */
			.vram_budget_mb = 45056,	/* 48 GiB GDDR6 */
			.name = "NVIDIA RTX 6000 Ada Generation",
			.vbios_fw = "ad102_vbios.bin",
			.caps = VGSP_GA10X_FULL_CAPS,
			.ce_fault_buf_size = 0x5000,
		},
		{
			.pci_device = VGSP_PCI_DEVICE_AD102_L40,
			.arch_id = 0x19, .impl = 0x2,
			.n_gpc = 12, .tpc_per_gpc = 6, .sm_per_tpc = 2,
			.vram_budget_mb = 45056,	/* 48 GiB GDDR6 */
			.name = "NVIDIA L40",
			.vbios_fw = "ad102_vbios.bin",
			.caps = VGSP_GA10X_FULL_CAPS,
			.ce_fault_buf_size = 0x5000,
		},
		{
			.pci_device = VGSP_PCI_DEVICE_AD102_L40S,
			.arch_id = 0x19, .impl = 0x2,
			.n_gpc = 12, .tpc_per_gpc = 6, .sm_per_tpc = 2,
			.vram_budget_mb = 45056,	/* 48 GiB GDDR6 */
			.name = "NVIDIA L40S",
			.vbios_fw = "ad102_vbios.bin",
			.caps = VGSP_GA10X_FULL_CAPS,
			.ce_fault_buf_size = 0x5000,
		},
		{
			.pci_device = VGSP_PCI_DEVICE_AD103_RTX4080S,
			.arch_id = 0x19, .impl = 0x3,
			.n_gpc = 7, .tpc_per_gpc = 6, .sm_per_tpc = 2,
			.vram_budget_mb = 14336,	/* 16 GiB GDDR6X */
			.name = "NVIDIA GeForce RTX 4080 SUPER",
			.vbios_fw = "ad103_vbios.bin",
			.caps = VGSP_GA10X_FULL_CAPS,
			.ce_fault_buf_size = 0x5000,
		},
		{
			.pci_device = VGSP_PCI_DEVICE_AD103_RTX4080,
			.arch_id = 0x19, .impl = 0x3,
			.n_gpc = 7, .tpc_per_gpc = 6, .sm_per_tpc = 2,
			.vram_budget_mb = 14336,	/* 16 GiB GDDR6X */
			.name = "NVIDIA GeForce RTX 4080",
			.vbios_fw = "ad103_vbios.bin",
			.caps = VGSP_GA10X_FULL_CAPS,
			.ce_fault_buf_size = 0x5000,
		},
		{
			.pci_device = VGSP_PCI_DEVICE_AD103_RTX4070TIS,
			.arch_id = 0x19, .impl = 0x3,
			.n_gpc = 7, .tpc_per_gpc = 5, .sm_per_tpc = 2,
			.vram_budget_mb = 14336,	/* 16 GiB GDDR6X */
			.name = "NVIDIA GeForce RTX 4070 Ti SUPER",
			.vbios_fw = "ad103_vbios.bin",
			.caps = VGSP_GA10X_FULL_CAPS,
			.ce_fault_buf_size = 0x5000,
		},
		{
			.pci_device = VGSP_PCI_DEVICE_AD104_RTX4070TI,
			.arch_id = 0x19, .impl = 0x4,
			.n_gpc = 5, .tpc_per_gpc = 6, .sm_per_tpc = 2,
			.vram_budget_mb = 10240,	/* 12 GiB GDDR6X */
			.name = "NVIDIA GeForce RTX 4070 Ti",
			.vbios_fw = "ad104_vbios.bin",
			.caps = VGSP_GA10X_FULL_CAPS,
			.ce_fault_buf_size = 0x5000,
		},
		{
			.pci_device = VGSP_PCI_DEVICE_AD104_RTX4070S,
			.arch_id = 0x19, .impl = 0x4,
			.n_gpc = 5, .tpc_per_gpc = 6, .sm_per_tpc = 2,
			.vram_budget_mb = 10240,	/* 12 GiB GDDR6X */
			.name = "NVIDIA GeForce RTX 4070 SUPER",
			.vbios_fw = "ad104_vbios.bin",
			.caps = VGSP_GA10X_FULL_CAPS,
			.ce_fault_buf_size = 0x5000,
		},
		{
			.pci_device = VGSP_PCI_DEVICE_AD104_RTX4070,
			.arch_id = 0x19, .impl = 0x4,
			.n_gpc = 4, .tpc_per_gpc = 6, .sm_per_tpc = 2,
			.vram_budget_mb = 10240,	/* 12 GiB GDDR6X */
			.name = "NVIDIA GeForce RTX 4070",
			.vbios_fw = "ad104_vbios.bin",
			.caps = VGSP_GA10X_FULL_CAPS,
			.ce_fault_buf_size = 0x5000,
		},
		{
			.pci_device = VGSP_PCI_DEVICE_AD104_RTX4000SFF,
			.arch_id = 0x19, .impl = 0x4,
			.n_gpc = 4, .tpc_per_gpc = 6, .sm_per_tpc = 2,
			.vram_budget_mb = 18432,	/* 20 GiB GDDR6 */
			.name = "NVIDIA RTX 4000 SFF Ada Generation",
			.vbios_fw = "ad104_vbios.bin",
			.caps = VGSP_GA10X_FULL_CAPS,
			.ce_fault_buf_size = 0x5000,
		},
		{
			.pci_device = VGSP_PCI_DEVICE_AD104_RTX4500ADA,
			.arch_id = 0x19, .impl = 0x4,
			.n_gpc = 5, .tpc_per_gpc = 6, .sm_per_tpc = 2,
			.vram_budget_mb = 22528,	/* 24 GiB GDDR6 */
			.name = "NVIDIA RTX 4500 Ada Generation",
			.vbios_fw = "ad104_vbios.bin",
			.caps = VGSP_GA10X_FULL_CAPS,
			.ce_fault_buf_size = 0x5000,
		},
		{
			.pci_device = VGSP_PCI_DEVICE_AD104_RTX4000ADA,
			.arch_id = 0x19, .impl = 0x4,
			.n_gpc = 4, .tpc_per_gpc = 6, .sm_per_tpc = 2,
			.vram_budget_mb = 18432,	/* 20 GiB GDDR6 */
			.name = "NVIDIA RTX 4000 Ada Generation",
			.vbios_fw = "ad104_vbios.bin",
			.caps = VGSP_GA10X_FULL_CAPS,
			.ce_fault_buf_size = 0x5000,
		},
		{
			.pci_device = VGSP_PCI_DEVICE_AD104_L4,
			.arch_id = 0x19, .impl = 0x4,
			.n_gpc = 5, .tpc_per_gpc = 6, .sm_per_tpc = 2,
			.vram_budget_mb = 22528,	/* 24 GiB GDDR6 */
			.name = "NVIDIA L4",
			.vbios_fw = "ad104_vbios.bin",
			.caps = VGSP_GA10X_FULL_CAPS,
			.ce_fault_buf_size = 0x5000,
		},
		{
			.pci_device = VGSP_PCI_DEVICE_AD106_RTX4060TI,
			.arch_id = 0x19, .impl = 0x6,
			.n_gpc = 3, .tpc_per_gpc = 6, .sm_per_tpc = 2,	/* 34 SM */
			.vram_budget_mb = 6144,		/* 8 GiB GDDR6 */
			.name = "NVIDIA GeForce RTX 4060 Ti",
			.vbios_fw = "ad106_vbios.bin",
			.caps = VGSP_GA10X_FULL_CAPS,
			.ce_fault_buf_size = 0x5000,
		},
		{
			.pci_device = VGSP_PCI_DEVICE_AD106_RTX4060TI16,
			.arch_id = 0x19, .impl = 0x6,
			.n_gpc = 3, .tpc_per_gpc = 6, .sm_per_tpc = 2,	/* 34 SM */
			.vram_budget_mb = 14336,	/* 16 GiB GDDR6 */
			.name = "NVIDIA GeForce RTX 4060 Ti",
			.vbios_fw = "ad106_vbios.bin",
			.caps = VGSP_GA10X_FULL_CAPS,
			.ce_fault_buf_size = 0x5000,
		},
		{
			.pci_device = VGSP_PCI_DEVICE_AD106_RTX4060,
			.arch_id = 0x19, .impl = 0x6,
			.n_gpc = 3, .tpc_per_gpc = 4, .sm_per_tpc = 2,	/* 24 SM */
			.vram_budget_mb = 6144,		/* 8 GiB GDDR6 */
			.name = "NVIDIA GeForce RTX 4060",
			.vbios_fw = "ad106_vbios.bin",
			.caps = VGSP_GA10X_FULL_CAPS,
			.ce_fault_buf_size = 0x5000,
		},
		{
			.pci_device = VGSP_PCI_DEVICE_AD106_RTX4070M,
			.arch_id = 0x19, .impl = 0x6,
			.n_gpc = 3, .tpc_per_gpc = 6, .sm_per_tpc = 2,	/* 36 SM */
			.vram_budget_mb = 6144,		/* 8 GiB GDDR6 */
			.name = "NVIDIA GeForce RTX 4070 Laptop GPU",
			.vbios_fw = "ad106_vbios.bin",
			.caps = VGSP_GA10X_FULL_CAPS,
			.ce_fault_buf_size = 0x5000,
		},
		{
			.pci_device = VGSP_PCI_DEVICE_AD106_RTX3000M,
			.arch_id = 0x19, .impl = 0x6,
			.n_gpc = 3, .tpc_per_gpc = 6, .sm_per_tpc = 2,	/* 36 SM */
			.vram_budget_mb = 6144,		/* 8 GiB GDDR6 */
			.name = "NVIDIA RTX 3000 Ada Generation Laptop GPU",
			.vbios_fw = "ad106_vbios.bin",
			.caps = VGSP_GA10X_FULL_CAPS,
			.ce_fault_buf_size = 0x5000,
		},
		{
			.pci_device = VGSP_PCI_DEVICE_AD106_RTX4070M2,
			.arch_id = 0x19, .impl = 0x6,
			.n_gpc = 3, .tpc_per_gpc = 6, .sm_per_tpc = 2,	/* 36 SM */
			.vram_budget_mb = 6144,		/* 8 GiB GDDR6 */
			.name = "NVIDIA GeForce RTX 4070 Laptop GPU",
			.vbios_fw = "ad106_vbios.bin",
			.caps = VGSP_GA10X_FULL_CAPS,
			.ce_fault_buf_size = 0x5000,
		},
		{
			.pci_device = VGSP_PCI_DEVICE_AD107_RTX4060,
			.arch_id = 0x19, .impl = 0x7,
			.n_gpc = 2, .tpc_per_gpc = 6, .sm_per_tpc = 2,	/* 24 SM */
			.vram_budget_mb = 6144,		/* 8 GiB GDDR6 */
			.name = "NVIDIA GeForce RTX 4060",
			.vbios_fw = "ad107_vbios.bin",
			.caps = VGSP_GA10X_FULL_CAPS,
			.ce_fault_buf_size = 0x5000,
		},
		{
			.pci_device = VGSP_PCI_DEVICE_AD107_RTX4060M,
			.arch_id = 0x19, .impl = 0x7,
			.n_gpc = 2, .tpc_per_gpc = 6, .sm_per_tpc = 2,	/* 24 SM */
			.vram_budget_mb = 6144,		/* 8 GiB GDDR6 */
			.name = "NVIDIA GeForce RTX 4060 Laptop GPU",
			.vbios_fw = "ad107_vbios.bin",
			.caps = VGSP_GA10X_FULL_CAPS,
			.ce_fault_buf_size = 0x5000,
		},
		{
			.pci_device = VGSP_PCI_DEVICE_AD107_RTX4050M,
			.arch_id = 0x19, .impl = 0x7,
			.n_gpc = 2, .tpc_per_gpc = 5, .sm_per_tpc = 2,	/* 20 SM */
			.vram_budget_mb = 4096,		/* 6 GiB GDDR6 */
			.name = "NVIDIA GeForce RTX 4050 Laptop GPU",
			.vbios_fw = "ad107_vbios.bin",
			.caps = VGSP_GA10X_FULL_CAPS,
			.ce_fault_buf_size = 0x5000,
		},
		{
			.pci_device = VGSP_PCI_DEVICE_AD107_RTX2000ADA,
			.arch_id = 0x19, .impl = 0x7,
			.n_gpc = 2, .tpc_per_gpc = 6, .sm_per_tpc = 2,	/* 22 SM */
			.vram_budget_mb = 14336,	/* 16 GiB GDDR6 */
			.name = "NVIDIA RTX 2000 Ada Generation",
			.vbios_fw = "ad107_vbios.bin",
			.caps = VGSP_GA10X_FULL_CAPS,
			.ce_fault_buf_size = 0x5000,
		},
		{
			.pci_device = VGSP_PCI_DEVICE_AD107_RTX4060M2,
			.arch_id = 0x19, .impl = 0x7,
			.n_gpc = 2, .tpc_per_gpc = 6, .sm_per_tpc = 2,	/* 24 SM */
			.vram_budget_mb = 6144,		/* 8 GiB GDDR6 */
			.name = "NVIDIA GeForce RTX 4060 Laptop GPU",
			.vbios_fw = "ad107_vbios.bin",
			.caps = VGSP_GA10X_FULL_CAPS,
			.ce_fault_buf_size = 0x5000,
		},
		{
			.pci_device = VGSP_PCI_DEVICE_AD107_RTX4050M2,
			.arch_id = 0x19, .impl = 0x7,
			.n_gpc = 2, .tpc_per_gpc = 5, .sm_per_tpc = 2,	/* 20 SM */
			.vram_budget_mb = 4096,		/* 6 GiB GDDR6 */
			.name = "NVIDIA GeForce RTX 4050 Laptop GPU",
			.vbios_fw = "ad107_vbios.bin",
			.caps = VGSP_GA10X_FULL_CAPS,
			.ce_fault_buf_size = 0x5000,
		},
	};
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(variants); i++)
		if (variants[i].pci_device == dev_id)
			return &variants[i];
	return &variants[0];
}

static inline bool vgsp_is_ga10x_pci_dev(u16 dev_id)
{
	return vgsp_ga10x_variant(dev_id)->pci_device == dev_id;
}

/*
 * Drop a capability whose prerequisite is missing. Video lanes are scheduled
 * through the runlist token, so HW_VIDEO needs it, and exact channels need
 * the extended lane slots.
 */
static inline u32 vgsp_caps_complete(u32 caps)
{
	if (!(caps & VGSP_CAP_RUNLIST_TOKEN))
		caps &= ~VGSP_CAP_HW_VIDEO;
	if (!(caps & VGSP_CAP_LANE_VA_EXT))
		caps &= ~VGSP_CAP_EXACT_CHANNELS;
	return caps;
}

/*
 * VGSP_CAP_* of a physical board: only an exact table entry has any, minus
 * those vgsp_caps_complete() drops.
 */
static inline u32 vgsp_ga10x_caps(u16 dev_id)
{
	const struct vgsp_ga10x_variant *v = vgsp_ga10x_variant(dev_id);

	if (v->pci_device != dev_id)
		return 0;
	return vgsp_caps_complete(v->caps);
}

static inline u32 vgsp_arch_caps(enum vgsp_gpu_arch arch, u16 dev_id)
{
	switch (arch) {
	case VGSP_ARCH_GA102:
	case VGSP_ARCH_AD102:
		return vgsp_ga10x_caps(dev_id);
	case VGSP_ARCH_TU104:
		return VGSP_CAP_EXACT_CHANNELS | VGSP_CAP_LANE_VA_EXT |
		       VGSP_CAP_SCRUB_EXEC | VGSP_CAP_FB_ORIGIN_2M |
		       VGSP_CAP_PERF_DEFAULTS | VGSP_CAP_EMU_KICK |
		       VGSP_CAP_L2_INVAL_FAST | VGSP_CAP_FROZEN_FAULT |
		       VGSP_CAP_COMPR_INFO | VGSP_CAP_ZBC_TABLE |
		       VGSP_CAP_RPC_SEQ_MATCH | VGSP_CAP_CHAN_CONTAIN |
		       VGSP_CAP_WDDM_SW_STRIP | VGSP_CAP_GUEST_COMPR |
		       VGSP_CAP_LOW_FB_GDDR6 | VGSP_CAP_QUICK_FREE_REPLY |
		       VGSP_CAP_WDDM_PAGING_CE;
	case VGSP_ARCH_GB202:
		return VGSP_CAP_EXACT_CHANNELS | VGSP_CAP_WINDOWS |
		       VGSP_CAP_RUNLIST_TOKEN | VGSP_CAP_LANE_VA_EXT |
		       VGSP_CAP_COHERENT_LADDER |
		       VGSP_CAP_SCRUB_EXEC | VGSP_CAP_FB_ORIGIN_2M |
		       VGSP_CAP_PERF_DEFAULTS | VGSP_CAP_EMU_KICK |
		       VGSP_CAP_L2_INVAL_FAST | VGSP_CAP_FROZEN_FAULT |
		       VGSP_CAP_ZBC_TABLE | VGSP_CAP_RPC_SEQ_MATCH |
		       VGSP_CAP_CHAN_CONTAIN | VGSP_CAP_WDDM_SW_STRIP |
		       VGSP_CAP_LOW_FB_GDDR6 | VGSP_CAP_QUICK_FREE_REPLY;
	case VGSP_ARCH_GB10B:
		return VGSP_CAP_PERF_DEFAULTS | VGSP_CAP_EMU_KICK |
		       VGSP_CAP_QUICK_FREE_REPLY;
	default:
		return 0;
	}
}

/*
 * VGSP_CAP_* @cap of a vGPU whose guest identity has architecture @arch, on
 * the physical board @host_dev (0 for none). Body of vgsp_has_cap().
 */
static inline bool vgsp_guest_has_cap(enum vgsp_gpu_arch arch, u16 host_dev,
				      u32 cap)
{
	return !!(vgsp_arch_caps(arch, host_dev) & cap);
}

static inline bool vgsp_arch_is_ga102(enum vgsp_gpu_arch a)
{
	return a == VGSP_ARCH_GA102;
}

static inline bool vgsp_arch_is_ad102(enum vgsp_gpu_arch a)
{
	return a == VGSP_ARCH_AD102;
}

static inline bool vgsp_arch_is_ga10x_or_ada(enum vgsp_gpu_arch a)
{
	return a == VGSP_ARCH_GA102 || a == VGSP_ARCH_AD102;
}

static inline bool vgsp_arch_is_gb10b(enum vgsp_gpu_arch a)
{
	return a == VGSP_ARCH_GB10B;
}

static inline bool vgsp_arch_is_gb202(enum vgsp_gpu_arch a)
{
	return a == VGSP_ARCH_GB202;
}

static inline bool vgsp_arch_is_blackwell(enum vgsp_gpu_arch a)
{
	return a == VGSP_ARCH_GB10B || a == VGSP_ARCH_GB202;
}

static inline bool vgsp_arch_is_0fb(enum vgsp_gpu_arch a)
{
	return a == VGSP_ARCH_GB10B;
}

/*
 * Whether the polling threads yield the CPU when the scheduler asks
 * (including lazy preemption), so KVM's deferred guest MSI injection runs
 * at once. Enabled across all supported boards.
 */
static inline bool vgsp_poll_yield(enum vgsp_gpu_arch arch, u16 host_dev)
{
	return vgsp_arch_caps(arch, host_dev) != 0;
}

/*
 * Whether the emulated guest PTIMER (0x9400/0x9410) follows the physical
 * GPU PTIMER. Enabled across all non-Blackwell discrete GPUs (TU104,
 * GA10x, AD10x); Blackwell answers trapped PTIMER reads in bar_emulation.c.
 */
static inline bool vgsp_ptimer_phys(enum vgsp_gpu_arch arch, u16 host_dev)
{
	return !vgsp_arch_is_blackwell(arch) &&
	       vgsp_arch_caps(arch, host_dev) != 0;
}

/*
 * Whether the guest BAR2 window (PCI BAR3) is demand-paged via mmap instead
 * of trapping every write. Enabled across all BAR2-trapped discrete GPUs
 * (GA10x, AD10x, GB202); TU104 and 0FB GB10B do not trap BAR3.
 */
static inline bool vgsp_bar2_mmap(enum vgsp_gpu_arch arch, u16 host_dev)
{
	return (vgsp_arch_is_ga10x_or_ada(arch) ||
		vgsp_arch_is_gb202(arch)) &&
	       vgsp_arch_caps(arch, host_dev) != 0;
}

/*
 * Whether host TLB invalidates of mirrored guest address spaces go directly
 * to VF MMU_INVALIDATE (0xb830b0) instead of GSP-RM DMA_INVALIDATE_TLB.
 * Enabled across all non-Blackwell discrete GPUs (TU104, GA10x, AD10x);
 * Blackwell uses its own direct 0xb830b0 path.
 */
static inline bool vgsp_tlb_inval_direct(enum vgsp_gpu_arch arch,
					 u16 host_dev)
{
	return !vgsp_arch_is_blackwell(arch) &&
	       vgsp_arch_caps(arch, host_dev) != 0;
}

/*
 * Whether the host writes the GMMU v2 page directory of mirrored guest
 * address spaces directly (IS_EXTERNALLY_OWNED) instead of DMA_UPDATE_PDE_2
 * RPCs. Enabled across all non-Blackwell discrete GPUs (TU104, GA10x,
 * AD10x); Blackwell already writes its own GMMU v3 host page directories.
 */
static inline bool vgsp_host_page_dir(enum vgsp_gpu_arch arch, u16 host_dev)
{
	return !vgsp_arch_is_blackwell(arch) &&
	       vgsp_arch_caps(arch, host_dev) != 0;
}

/*
 * Whether the x86 KVM interrupt view delays its second MSI re-signal by
 * 200 us so a guest ISR that services the interrupt does not run twice.
 * Enabled across all discrete GPUs (GB10B is arm64 without intr_view).
 */
static inline bool vgsp_intr_view_resend_defer(enum vgsp_gpu_arch arch,
					       u16 host_dev)
{
	return !vgsp_arch_is_0fb(arch) && vgsp_arch_caps(arch, host_dev) != 0;
}

/*
 * Whether QEMU VFIO_DEVICE_IOEVENTFD guest doorbell writes in the PCI
 * config mirror (BAR0 + 0x88000) are handled in the kernel. Enabled across
 * all supported boards.
 */
static inline bool vgsp_doorbell_eventfd(enum vgsp_gpu_arch arch, u16 host_dev)
{
	return vgsp_arch_caps(arch, host_dev) != 0;
}

/*
 * Whether the host skips the peermem L2 invalidate for dropped MEM_OP_D
 * entries (host page tables never map peer memory). Enabled across all
 * discrete GPUs with VGSP_CAP_L2_INVAL_FAST (override with l2_mode=0).
 */
static inline bool vgsp_l2_skip_peermem(enum vgsp_gpu_arch arch, u16 host_dev)
{
	return vgsp_guest_has_cap(arch, host_dev, VGSP_CAP_L2_INVAL_FAST);
}

/*
 * Whether a Windows guest's video memory promotes into GDDR6 from 64 KiB
 * by default (vertex/index buffers). Enabled across all discrete GPUs with
 * VGSP_CAP_LOW_FB_GDDR6 and VGSP_CAP_PERF_DEFAULTS.
 */
static inline bool vgsp_wddm_low_fb_gddr6(enum vgsp_gpu_arch arch,
					  u16 host_dev)
{
	return vgsp_guest_has_cap(arch, host_dev, VGSP_CAP_LOW_FB_GDDR6) &&
	       vgsp_guest_has_cap(arch, host_dev, VGSP_CAP_PERF_DEFAULTS);
}

/*
 * Whether a Windows guest's active emulation thread uses the same 120 us
 * poll cadence as Linux instead of sleeping a full jiffy. Enabled across
 * all discrete GPUs.
 */
static inline bool vgsp_emu_wddm_poll(enum vgsp_gpu_arch arch, u16 host_dev)
{
	return !vgsp_arch_is_0fb(arch) && vgsp_arch_caps(arch, host_dev) != 0;
}

/*
 * Whether a Windows guest's paging fence release leaves idle VA spaces to
 * their pre-submit sync. Enabled across all discrete GPUs.
 */
static inline bool vgsp_wddm_release_idle_skip(enum vgsp_gpu_arch arch,
					       u16 host_dev)
{
	return !vgsp_arch_is_0fb(arch) && vgsp_arch_caps(arch, host_dev) != 0;
}

/*
 * Whether video memory page ownership is counted in a lock-free per-vGPU
 * RCU array instead of the shared hash. Enabled across all discrete GPUs;
 * never on 0FB GB10B unified memory.
 */
static inline bool vgsp_fb_own_array(enum vgsp_gpu_arch arch, u16 host_dev)
{
	return !vgsp_arch_is_0fb(arch) && vgsp_arch_caps(arch, host_dev) != 0;
}

/*
 * Whether a Linux guest MMU invalidate leaves an idle VA space to its next
 * pre-submit or settle walk. Enabled across all discrete GPUs; never GB10B.
 */
static inline bool vgsp_inval_idle_defer(enum vgsp_gpu_arch arch,
					 u16 host_dev)
{
	return !vgsp_arch_is_0fb(arch) && vgsp_arch_caps(arch, host_dev) != 0;
}

/*
 * Whether a completed guest MMU invalidate or cache flush counts as guest
 * RM activity to keep the short emulation poll alive. Enabled across all
 * supported boards.
 */
static inline bool vgsp_emu_reg_active(enum vgsp_gpu_arch arch, u16 host_dev)
{
	return vgsp_arch_caps(arch, host_dev) != 0;
}

/*
 * Whether the emulation thread polls queued guest RPCs every 10 us while
 * the guest RM is active. Enabled across all supported boards.
 */
static inline bool vgsp_emu_fast_rpc_poll(enum vgsp_gpu_arch arch,
					  u16 host_dev)
{
	return vgsp_arch_caps(arch, host_dev) != 0;
}

/*
 * Whether known guest ZBC references (SET_ZBC_REFERENCED) are answered
 * locally once forwarded in the current backend generation. Enabled across
 * all supported boards.
 */
static inline bool vgsp_zbc_ref_latch(enum vgsp_gpu_arch arch, u16 host_dev)
{
	return vgsp_arch_caps(arch, host_dev) != 0;
}

/* What gsp_phys_gddr6_min_off() decides from, for one vGPU. */
struct vgsp_gddr6_floor_in {
	bool exact_channels;	/* vgsp_exact_channels() */
	bool wddm;		/* a Windows (WDDM) guest */
	bool host_client;	/* the host video client */
	bool perf_cap;		/* VGSP_CAP_PERF_DEFAULTS */
	bool low_cap;		/* VGSP_CAP_LOW_FB_GDDR6 */
	bool wddm_low_board;	/* board flag wddm_low_fb_gddr6 */
	int wddm_low_mode;	/* gsp_phys_gddr6_wddm_low */
	u64 param;		/* gsp_phys_gddr6_min_off, 0 = auto */
};

#define VGSP_GDDR6_MIN_OFF		0x2000000ULL	/* 32 MiB */
#define VGSP_GDDR6_MIN_OFF_TUNED	0x200000ULL	/* 2 MiB */
#define VGSP_GDDR6_MIN_OFF_LOW		0x10000ULL	/* 64 KiB, block 1 */

/*
 * The lowest guest video memory offset that may move into GDDR6, 64 KiB
 * aligned. Auto: 64 KiB for Linux exact-channel guests on boards with
 * VGSP_CAP_PERF_DEFAULTS and VGSP_CAP_LOW_FB_GDDR6, and for Windows guests
 * on such boards where gsp_phys_gddr6_wddm_low selects it (-1: the board
 * flag); 2 MiB for other Linux exact-channel guests and the host client on
 * boards with VGSP_CAP_PERF_DEFAULTS; 32 MiB otherwise. A set parameter is
 * used, but never below 64 KiB where auto is 64 KiB, else 2 MiB.
 */
static inline u64 vgsp_gddr6_min_off_pick(const struct vgsp_gddr6_floor_in *in)
{
	bool perf_linux = !in->wddm && in->perf_cap;
	bool wddm_low = in->wddm && !in->host_client && in->perf_cap &&
			in->low_cap &&
			(in->wddm_low_mode == -1 ? in->wddm_low_board :
						   in->wddm_low_mode == 1);
	bool low = (in->exact_channels && perf_linux && in->low_cap) ||
		   wddm_low;
	u64 floor = low ? VGSP_GDDR6_MIN_OFF_LOW : VGSP_GDDR6_MIN_OFF_TUNED;
	u64 v = in->param;

	if (!v)
		v = low ? VGSP_GDDR6_MIN_OFF_LOW :
		    ((in->exact_channels || in->wddm || in->host_client) &&
		     perf_linux) ? VGSP_GDDR6_MIN_OFF_TUNED :
				   VGSP_GDDR6_MIN_OFF;
	if (v < floor)
		v = floor;
	/* Past the last 64 KiB boundary: nothing is eligible, no wrap to 0. */
	if (v > ~0xffffULL)
		return ~0xffffULL;
	return (v + 0xffffULL) & ~0xffffULL;
}

/*
 * Whether a vGPU with guest identity @arch on physical board @host_dev may
 * reply to Linux-guest FREE and DUP_OBJECT without the legacy 2 ms delay.
 */
static inline bool vgsp_quick_free_reply(enum vgsp_gpu_arch arch,
					 u16 host_dev)
{
	return vgsp_guest_has_cap(arch, host_dev, VGSP_CAP_QUICK_FREE_REPLY);
}

/*
 * Whether a vGPU with guest identity @arch on physical board @host_dev keeps
 * hardware CE/video lanes for WDDM paging-marked VASes (all non-Blackwell
 * discrete GPUs; Blackwell keeps the 1.0.10 exclusion).
 */
static inline bool vgsp_wddm_paging_ce_lanes(enum vgsp_gpu_arch arch,
					     u16 host_dev)
{
	return vgsp_guest_has_cap(arch, host_dev, VGSP_CAP_WDDM_PAGING_CE);
}

/* NV_PMC_BOOT_0 / NV_PMC_BOOT_42 for revision A1 of a GA10x or AD10x die. */
static inline u32 vgsp_ga10x_boot0(const struct vgsp_ga10x_variant *v)
{
	u32 arch = v->arch_id ? (u32)v->arch_id : 0x17u;

	return 0xa00000a1u | (arch << 24) | ((u32)v->impl << 20);
}

static inline u32 vgsp_ga10x_boot42(const struct vgsp_ga10x_variant *v)
{
	u32 arch = v->arch_id ? (u32)v->arch_id : 0x17u;

	return (arch << 24) | ((u32)v->impl << 20) | 0x000a1000u;
}

static inline enum vgsp_gpu_arch vgsp_arch_from_pci_dev(u16 dev_id)
{
	switch (dev_id) {
	case VGSP_PCI_DEVICE_GA102_RTX3090TI:
	case VGSP_PCI_DEVICE_GA102_RTX3090:
	case VGSP_PCI_DEVICE_GA102_RTX3080:
	case VGSP_PCI_DEVICE_GA102_RTX3080TI:
	case VGSP_PCI_DEVICE_GA102_RTX3080_12G:
	case VGSP_PCI_DEVICE_GA102_RTX3080_LHR:
	case VGSP_PCI_DEVICE_GA102_RTXA6000:
	case VGSP_PCI_DEVICE_GA102_RTXA5000:
	case VGSP_PCI_DEVICE_GA104_RTX3070TI:
	case VGSP_PCI_DEVICE_GA104_RTX3070:
	case VGSP_PCI_DEVICE_GA104_RTX3070_LHR:
	case VGSP_PCI_DEVICE_GA104_RTXA4000:
		return VGSP_ARCH_GA102;
	case VGSP_PCI_DEVICE_AD102_RTX4090:
	case VGSP_PCI_DEVICE_AD102_RTX4090D:
	case VGSP_PCI_DEVICE_AD102_RTX6000ADA:
	case VGSP_PCI_DEVICE_AD102_L40:
	case VGSP_PCI_DEVICE_AD102_L40S:
	case VGSP_PCI_DEVICE_AD103_RTX4080S:
	case VGSP_PCI_DEVICE_AD103_RTX4080:
	case VGSP_PCI_DEVICE_AD103_RTX4070TIS:
	case VGSP_PCI_DEVICE_AD104_RTX4070TI:
	case VGSP_PCI_DEVICE_AD104_RTX4070S:
	case VGSP_PCI_DEVICE_AD104_RTX4070:
	case VGSP_PCI_DEVICE_AD104_RTX4000SFF:
	case VGSP_PCI_DEVICE_AD104_RTX4500ADA:
	case VGSP_PCI_DEVICE_AD104_RTX4000ADA:
	case VGSP_PCI_DEVICE_AD104_L4:
	case VGSP_PCI_DEVICE_AD106_RTX4060TI:
	case VGSP_PCI_DEVICE_AD106_RTX4060TI16:
	case VGSP_PCI_DEVICE_AD106_RTX4060:
	case VGSP_PCI_DEVICE_AD106_RTX4070M:
	case VGSP_PCI_DEVICE_AD106_RTX3000M:
	case VGSP_PCI_DEVICE_AD106_RTX4070M2:
	case VGSP_PCI_DEVICE_AD107_RTX4060:
	case VGSP_PCI_DEVICE_AD107_RTX4060M:
	case VGSP_PCI_DEVICE_AD107_RTX4050M:
	case VGSP_PCI_DEVICE_AD107_RTX2000ADA:
	case VGSP_PCI_DEVICE_AD107_RTX4060M2:
	case VGSP_PCI_DEVICE_AD107_RTX4050M2:
		return VGSP_ARCH_AD102;
	case 0x2e12u:
		return VGSP_ARCH_GB10B;
	case VGSP_PCI_DEVICE_GB202_RTX5090:
	case VGSP_PCI_DEVICE_GB202_RTX5090D:
	case VGSP_PCI_DEVICE_GB202_PRO6000W:
	case VGSP_PCI_DEVICE_GB202_PRO6000MQ:
	case VGSP_PCI_DEVICE_GB202_PRO5000:
	case VGSP_PCI_DEVICE_GB202_PRO6000S:
	case VGSP_PCI_DEVICE_GB203_RTX5070TI:
		return VGSP_ARCH_GB202;
	default:
		return VGSP_ARCH_TU104;
	}
}

/*
 * Physical VRAM or unified memory budget (MiB) that all guest mdevs on the
 * board @dev_id share. A listed GA10x or AD10x board takes its table value;
 * an unlisted ID, or 0 for no board, gets the Turing value.
 */
static inline u64 vgsp_board_vram_budget_mb(u16 dev_id)
{
	if (vgsp_is_ga10x_pci_dev(dev_id))
		return vgsp_ga10x_variant(dev_id)->vram_budget_mb;
	switch (dev_id) {
	case 0x2e12:
		return 114688ULL;	/* GB10 121 GiB unified LPDDR5X */
	case VGSP_PCI_DEVICE_GB202_RTX5090:
	case VGSP_PCI_DEVICE_GB202_RTX5090D:
		return 30720ULL;	/* GB202 RTX 5090 32 GiB GDDR7 (~2 GiB GSP/WPR2) */
	case VGSP_PCI_DEVICE_GB202_PRO5000:
		return 45056ULL;	/* GB202 RTX PRO 5000 48 GiB GDDR7 */
	case VGSP_PCI_DEVICE_GB202_PRO6000W:
	case VGSP_PCI_DEVICE_GB202_PRO6000MQ:
	case VGSP_PCI_DEVICE_GB202_PRO6000S:
		return 94208ULL;	/* GB202 RTX PRO 6000 96 GiB GDDR7 */
	case VGSP_PCI_DEVICE_GB203_RTX5070TI:
		return 14336ULL;	/* GB203 RTX 5070 Ti 16 GiB GDDR7 */
	default:
		return 6144ULL;		/* 8 GiB Turing discrete GDDR6 (~2 GiB GSP/WPR2) */
	}
}

static inline const char *vgsp_arch_name(enum vgsp_gpu_arch a)
{
	switch (a) {
	case VGSP_ARCH_GA102: return "GA102";
	case VGSP_ARCH_AD102: return "AD102";
	case VGSP_ARCH_GB10B: return "GB10B";
	case VGSP_ARCH_GB202: return "GB202";
	default:              return "TU104";
	}
}

#endif
