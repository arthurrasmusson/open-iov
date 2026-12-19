// SPDX-License-Identifier: GPL-2.0
/*
 * M0.1 Host Verbatim-Replay Engine for vgsp.ko
 *
 * Mirrors qualifying guest GR0 client VAS page tables (Turing GMMU v2: 4K/64K/2M
 * -> host 4K SYS_COH leaves preserving uncompressed PTE kinds) into dedicated
 * 128 TiB SHARED_MANAGEMENT host VASes and replays guest GPFIFO entries 1:1 on
 * USER-privilege host GR0 lanes with a pure-PBDMA flush/semaphore tail.
 *
 * Lock hierarchy (strictly ordered to prevent deadlocks):
 *   L1: verbatim_lock (mutex)
 *     L2: vas->mirror_lock (mutex; also acquirable alone with kref on vas)
 *       L3a: VFIO IOMMU mutex (inside gsp_sema_service_guest_read/write)
 *       L3b: nv_vgpu_driver.lock -> guest_ram_lock (gsp_phys_gpa_to_hpa_pin_vgpu)
 *       L3c: gsp_phys_rm_lock (inside gsp_phys_hw_*, NEVER nested with L3a/L3b)
 *         L4: gsp_phys_status_walk_lock
 *     L5: svc.chan_lock (spinlock, inside gsp_sema_service_*)
 *       L6: verbatim_exempt_lock / verbatim_gpa_lock (leaf spinlocks)
 *   Disjoint: rm->stat_lock (always drop L1/L2 before posting guest RM events).
 */

#include <linux/atomic.h>
#include "vgsp_debug.h"
#include <linux/bitmap.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/hashtable.h>
#include <linux/highmem.h>
#include <linux/iommu.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/kref.h>
#include <linux/kthread.h>
#include <linux/ktime.h>
#include <linux/list.h>
#include <linux/log2.h>
#include <linux/mm.h>
#include <linux/moduleparam.h>
#include <linux/mutex.h>
#include <linux/rwsem.h>
#include <linux/scatterlist.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/vfio.h>
#include <linux/vmalloc.h>
#include <linux/wait.h>
#include <asm/barrier.h>
#include "vgsp_compat.h"

#include "include/nvidia-vgpu-vfio.h"
#include "gsp_emulation.h"
#include "gsp_phys_booter.h"
#include "gsp_phys_gpu.h"
#include "gsp_phys_verbatim.h"
#include "gsp_rm_emulation.h"
#include "gsp_sema_service.h"
#include "vgsp_host_video.h"
#ifdef CONFIG_VFIO_VGSP_EXP_KV_ISOLATION
#include "vgsp_open_kv_core.h"
#include <linux/highmem.h>
#include <linux/random.h>
#include <linux/string.h>
#include <linux/xarray.h>
static DEFINE_XARRAY(kv_frames);
#endif

/*
 * ============================================================
 * Module parameters (ALL default OFF / safe)
 * ============================================================
 */

uint gsp_phys_verbatim_gl;
module_param_named(gsp_phys_verbatim_gl, gsp_phys_verbatim_gl, uint, 0644);
MODULE_PARM_DESC(gsp_phys_verbatim_gl,
	"M0.1: enable verbatim replay of qualifying guest GR0 channels on USER host lanes (0 = off [default], 1 = TSG-parented 3D clients, 2 = also Device-parented GR0)");

uint gsp_phys_verbatim_ce = 1u;
module_param_named(gsp_phys_verbatim_ce, gsp_phys_verbatim_ce, uint, 0644);
MODULE_PARM_DESC(gsp_phys_verbatim_ce,
	"M1b: promote qualifying guest user async-CE channels (COPY2/COPY3 sharing a verbatim GR0 VAS) onto USER host CE lanes when gsp_phys_verbatim_gl >= 1 (default 1; 0 = disable async CE)");

uint gsp_phys_verbatim_cuda = 1u;
module_param_named(gsp_phys_verbatim_cuda, gsp_phys_verbatim_cuda, uint, 0644);
MODULE_PARM_DESC(gsp_phys_verbatim_cuda,
	"Promote standalone CUDA user compute (0xc5c0) and CE pools directly onto USER host verbatim lanes with lazy HW-slot allocation on first kick (default 1; 0 = legacy V7 bounce)");

static uint gsp_phys_verb_pte_smart;
module_param_named(gsp_phys_verb_pte_smart, gsp_phys_verb_pte_smart,
		   uint, 0644);
MODULE_PARM_DESC(gsp_phys_verb_pte_smart,
	"Optional event-driven pre-submit PDB mirror skip (default 0 = always walk with 2M/64K/4K fast-skip; 1 = skip when pte_gen unchanged past settle window)");

static uint gsp_phys_verb_pte_settle_ms = 100u;
module_param_named(gsp_phys_verb_pte_settle_ms, gsp_phys_verb_pte_settle_ms,
		   uint, 0644);
MODULE_PARM_DESC(gsp_phys_verb_pte_settle_ms,
	"Post-dirty settle window in ms before pte_smart may skip full PDB walk (default 100; covers post-RPC guest CPU PTE writes on GB10B)");

static bool gsp_phys_verb_pipeline = true;
vgsp_dbg_param_named(gsp_phys_verb_pipeline, gsp_phys_verb_pipeline,
		   bool, 0644);
vgsp_dbg_param_desc(gsp_phys_verb_pipeline,
	"Allow up to 32 simultaneous pipelined GPFIFO submissions per lane on GB10B (default 1; 0 = single-inflight serialization)");

uint gsp_phys_verb_full_mirror = 1u;
vgsp_dbg_param_named(gsp_phys_verb_full_mirror, gsp_phys_verb_full_mirror,
		   uint, 0644);
vgsp_dbg_param_desc(gsp_phys_verb_full_mirror,
	"M1: mirror every populated 2 MiB window of the guest VAS (0 = legacy incremental-only window set, 1 = full-PDB mirror [default])");

static uint gsp_phys_verbatim_max_lanes = 128u;
vgsp_dbg_param_named(gsp_phys_verbatim_max_lanes, gsp_phys_verbatim_max_lanes,
		   uint, 0644);
vgsp_dbg_param_desc(gsp_phys_verbatim_max_lanes,
	"M0.1: maximum concurrent logical promoted verbatim GR0 lanes backed by 64 physical HW slots (default 64, clamped 1..64)");

static uint gsp_phys_verbatim_tenant_quota = 1u;
vgsp_dbg_param_named(gsp_phys_verbatim_tenant_quota, gsp_phys_verbatim_tenant_quota,
		   uint, 0644);
vgsp_dbg_param_desc(gsp_phys_verbatim_tenant_quota,
	"Multi-tenant fair-share HW lane/VAS quota when >1 vGPU is active (1 = enabled [default], 0 = disabled)");

static uint gsp_phys_verbatim_debug;
module_param_named(gsp_phys_verbatim_debug, gsp_phys_verbatim_debug,
		   uint, 0644);
MODULE_PARM_DESC(gsp_phys_verbatim_debug,
	"M0.1: bounded verbatim engine diagnostics (0 = lifecycle/faults, 1 = first 64 sync/USERD/batch/inval events, 2 = verbose first 32 GPFIFO entries)");

static uint gsp_phys_verbatim_pid;
vgsp_dbg_param_named(gsp_phys_verbatim_pid, gsp_phys_verbatim_pid, uint, 0644);
vgsp_dbg_param_desc(gsp_phys_verbatim_pid,
	"M0.1: optional guest ProcessID filter for verbatim promotion (0 = any qualifying client)");

static uint gsp_phys_verbatim_pte_mode = 1u;
vgsp_dbg_param_named(gsp_phys_verbatim_pte_mode, gsp_phys_verbatim_pte_mode,
		   uint, 0644);
vgsp_dbg_param_desc(gsp_phys_verbatim_pte_mode,
	"M0.1: host mirror leaf PTE sysmem flags (1 = 0xd SYS_COH|VOL=1 [default], 2 = 0x5 SYS_COH|VOL=0)");

static uint gsp_phys_verbatim_timeout_ms = 60000u;
module_param_named(gsp_phys_verbatim_timeout_ms, gsp_phys_verbatim_timeout_ms,
		   uint, 0644);
MODULE_PARM_DESC(gsp_phys_verbatim_timeout_ms,
	"M0.1: per-batch completion watchdog timeout in ms (default 60000, clamped 500..1800000)");

/*
 * GRWD: per-frame GR watchdog workaround (default 0 = exact legacy replay).
 *
 * The guest's glcore frame-end batch carries a dedicated GPFIFO entry whose
 * only methods are channel-class MEM_OP_D L2_SYSMEM/L2_PEERMEM invalidates
 * on subchannel 6 (`2001c00d 70000000 2001c00d 68000000`). Those are
 * virtual-function cache-maintenance ops the guest's vGPU host services out
 * of band; on the physical USER host lane there is no host-software-method
 * handler for them, the PBDMA parks on the subchannel-6 method, and the
 * flush tail's WFI/SEM release behind it never executes -> one 5 s watchdog
 * and a teardown/re-promote per frame. Bit 0 drops only that exact pure
 * entry from the host submission (the guest cursor/GP_GET accounting still
 * advances over it); bit 1 additionally reads the FE's latched semaphore at
 * watchdog time and, when the FE is waiting on an unsatisfied acquire,
 * authors the acquire payload through the verified release resolver.
 * 0 keeps every byte and every decision of the legacy path.
 */
static uint gsp_phys_verbatim_grwd;
module_param_named(gsp_phys_verbatim_grwd, gsp_phys_verbatim_grwd, uint, 0644);
MODULE_PARM_DESC(gsp_phys_verbatim_grwd,
	"GR watchdog heal: bit0=drop pure subch-6 MEM_OP_D L2-invalidate GPFIFO entries, bit1=name/satisfy the FE's latched acquire at watchdog time (default 0 = legacy)");

#define GSP_VERBATIM_GRWD_DROP_MEMOP_D	BIT(0)
#define GSP_VERBATIM_GRWD_SEM_HEAL	BIT(1)
#define GSP_VERBATIM_GRWD_HEAL_MAX	8u
#define GSP_VERBATIM_GRWD_DELTA_MAX	0x100000u

/*
 * M1 tail guard (default 0 = exact legacy replay).
 *
 * The guest commits a large frame pushbuffer in pieces. A commit boundary
 * (the guest GP_PUT we are asked to replay) is not necessarily a
 * method-run boundary: an INC/NON_INC/ONE_INC header can declare more data
 * words than the committed entries carry, with the rest in the next,
 * not-yet-committed GPFIFO entry. Appending the 18-dword flush tail at
 * that point makes the PBDMA consume the tail's WFI/MEM_OP/SEM dwords as
 * the open run's data: SEMAPHORE_RELEASE never executes, the lane parks on
 * sem=seq-1 (host_get == host_put-1) and only a 5 s watchdog recovers it.
 * With bit 0 set the tail is withheld while the last run is open; the
 * chunk is replayed without a tail and the burst stays active until the
 * guest commits the continuation (a later commit ends on a method
 * boundary and then takes the tail). Bounded by the scan budget below and
 * the existing watchdog timeout; on timeout the legacy tail is appended.
 */
static uint gsp_phys_verbatim_tail_guard;
vgsp_dbg_param_named(gsp_phys_verbatim_tail_guard,
		   gsp_phys_verbatim_tail_guard, uint, 0644);
vgsp_dbg_param_desc(gsp_phys_verbatim_tail_guard,
	"M1: bit0=withhold the flush tail while the guest's final method run is still open (default 0 = legacy byte-identical)");

#define GSP_VERBATIM_TAIL_GUARD_OPEN_METHOD	BIT(0)
/* Per-chunk pushbuffer-word scan budget; beyond it the burst stays legacy. */
#define GSP_VERBATIM_PB_SCAN_DW_MAX	131072u

/*
 * M1 no-tail A/B knob (default 0 = legacy tail).
 *
 * Nonzero submits the guest's committed GPFIFO entries exactly as written,
 * with no 18-dword synthetic flush/semaphore tail. The burst still streams
 * intermediate chunks; when the last committed chunk has been replayed the
 * host considers the burst consumed (guest GP_GET is published from the
 * guest-committed GP_PUT boundary) so the same entries are not replayed
 * again. The guest's own in-pushbuffer fences/semaphores remain the only
 * completion signal, which is what this A/B is meant to measure.
 */
static uint gsp_phys_verbatim_no_tail;
vgsp_dbg_param_named(gsp_phys_verbatim_no_tail, gsp_phys_verbatim_no_tail,
		   uint, 0644);
vgsp_dbg_param_desc(gsp_phys_verbatim_no_tail,
	"M1 A/B: 1 = never append the synthetic flush tail, replay only the guest's committed entries (default 0 = legacy tail)");

bool gsp_sema_verbatim_fast_poll = true;
vgsp_dbg_param_named(gsp_sema_verbatim_fast_poll, gsp_sema_verbatim_fast_poll,
		   bool, 0644);
vgsp_dbg_param_desc(gsp_sema_verbatim_fast_poll,
	"Fast-poll inflight verbatim lanes and defer heavy guest-RAM/BAR1 scans while verbatim is busy (default 1)");

static bool gsp_phys_verbatim_thread = true;
vgsp_dbg_param_named(gsp_phys_verbatim_thread, gsp_phys_verbatim_thread,
		   bool, 0644);
vgsp_dbg_param_desc(gsp_phys_verbatim_thread,
	"Run a dedicated low-latency gsp-verbatim polling kthread decoupled from gsp-sema-svc housekeeping (default 1)");

static bool gsp_phys_verb_gb10b_huge = true;
vgsp_dbg_param_named(gsp_phys_verb_gb10b_huge, gsp_phys_verb_gb10b_huge,
		   bool, 0644);
vgsp_dbg_param_desc(gsp_phys_verb_gb10b_huge,
	"GB10B: map full 2 MiB windows as contiguous SMMUv3 sg_table + Blackwell GMMU v3 2 MiB huge leaf PTEs (default 1)");

static uint gsp_phys_verb_gb10b_pte_mode = 1u;
vgsp_dbg_param_named(gsp_phys_verb_gb10b_pte_mode, gsp_phys_verb_gb10b_pte_mode,
		   uint, 0644);
vgsp_dbg_param_desc(gsp_phys_verb_gb10b_pte_mode,
	"GB10B leaf PTE attribute mode: 0=force SYSMEM_COH (0x5), 1=preserve guest aperture+PCF [default], 2=preserve + clear UNCACHED on non-coh, 3=force NON_COH+CACHED on 2 MiB huge leaves");

static uint gsp_phys_verb_mirror_debounce_ms;
vgsp_dbg_param_named(gsp_phys_verb_mirror_debounce_ms,
		   gsp_phys_verb_mirror_debounce_ms, uint, 0644);
vgsp_dbg_param_desc(gsp_phys_verb_mirror_debounce_ms,
	"Optional A/B debounce (ms) for pre-submit PDB mirror re-walks (default 0 = always walk; guest may write new PTEs without MMU_INVALIDATE)");

/*
 * ============================================================
 * Constants & Data Structures
 * ============================================================
 */

#define GSP_VERBATIM_WIN_HASH_BITS	14	/* 16384 buckets (O(1) at 128 GiB) */
#define GSP_VERBATIM_WIN_MAX		4096u	/* up to 8 GiB mapped VA/VAS (Turing) */
#define GSP_VERBATIM_FULL_MIRROR_WIN_MAX 4096u	/* M1 full-PDB mirror cap (Turing) */
#define GSP_VERBATIM_WIN_MAX_GB10B	65536u	/* up to 128 GiB mapped VA/VAS (GB10B) */
#define GSP_VERBATIM_PDB_MAX_ENTRIES	256u	/* bounded guest PDB walk */
#define GSP_VERBATIM_MAX_VAS		63u	/* slots 0..62 (slot 63 = GDDR6 mig) */
#define GSP_VERBATIM_MAX_VAS_ALIASES	512u	/* DUP_OBJECT / WDDM VAS alias pairs */
#define GSP_VERBATIM_HW_GR_MAX		128u	/* global GR0 HW RM slots 0..127 */
#define GSP_VERBATIM_HW_CE_MAX		63u	/* slots 0..62 (slot 63 = GDDR6 mig) */
#define GSP_VERBATIM_GR_VA_SLOTS	128u	/* per-VAS GR0 VA slices 0..127 (0..27 @4GiB, 28..127 @1008GiB) */
#define GSP_VERBATIM_CE_VA_SLOTS	32u	/* per-VAS CE  VA slices 0..31 */
#define GSP_VERBATIM_HW_SLOT_NONE	(~0u)
#define GSP_VERBATIM_MAX_GR_LANES	128u	/* logical GR0 lanes (lazy HW) */
#define GSP_VERBATIM_MAX_CE_LANES	128u	/* logical CE  lanes (lazy HW) */
#define GSP_VERBATIM_MAX_LANES		(GSP_VERBATIM_MAX_GR_LANES + GSP_VERBATIM_MAX_CE_LANES)
#define GSP_VERBATIM_MAX_CANDS		512u	/* tracked pre-promotion channels */
#define GSP_VERBATIM_RING_ENT		4096u	/* 8-page (32 KiB) host ring */
#define GSP_VERBATIM_BATCH_MAX		4094u	/* leaves 1 tail + 1 full slot */
#define GSP_VERBATIM_USERD_RELATCH_MS	3000u	/* bounded no-advance re-latch */
#define GSP_VERBATIM_USERD_RELATCH_MAX	4u
#define GSP_VERBATIM_USERD_REJECT_MAX	8u
#define GSP_VERBATIM_USERD_DIAG_TRIES	20u	/* ~500 ms bounded miss diag */
#define GSP_VERBATIM_FRONTIER_GRACE_MS	200u	/* mode=2 ring-frontier grace */
#define GSP_VERBATIM_FRONTIER_MAX	256u	/* max entries/frontier probe */
#define GSP_VERBATIM_GPA_HASH_BITS	16	/* 65536 buckets (O(1) at 128 GiB) */

#define GSP_VERBATIM_HOST_VA_LIMIT	0x800000000000ULL /* 128 TiB */
#define GSP_VERBATIM_RSVD_VA_LO		0x100000000ULL    /* 4 GiB */
#define GSP_VERBATIM_RSVD_VA_HI		0x120000000ULL    /* 4.5 GiB */
#define GSP_VERBATIM_RSVD_PDE_LO	2048u
#define GSP_VERBATIM_RSVD_PDE_HI	2303u
#define GSP_VERBATIM_RSVD_EXT_VA_LO	0x000000fc00000000ULL /* 1008 GiB */
#define GSP_VERBATIM_RSVD_EXT_VA_HI	0x000000fc64000000ULL /* +100 x 16 MiB (1009.5625 GiB) */
#define GSP_VERBATIM_RSVD_EXT_PDE_LO	((u32)(GSP_VERBATIM_RSVD_EXT_VA_LO >> 21))
#define GSP_VERBATIM_RSVD_EXT_PDE_HI	((u32)((GSP_VERBATIM_RSVD_EXT_VA_HI >> 21) - 1u))
#define GSP_VERBATIM_CUDA_POOL_VA_LO	0x200000000ULL    /* 8 GiB */
#define GSP_VERBATIM_CUDA_POOL_VA_HI	0x300000000ULL    /* 12 GiB */

#define GSP_VERBATIM_AP_SYS		1u
#define GSP_VERBATIM_AP_FB		2u
#define GSP_VERBATIM_AP_GDDR6		3u	/* real physical host GDDR6 FBMEM */
#define GSP_VERBATIM_AP_PT		4u	/* pinned guest PT page in pt_cache_ht */
#define GSP_VERBATIM_AP_LANE		5u	/* pinned guest USERD/GPFIFO ring page */

#define GSP_VERBATIM_RING_PIN_MAX	16u	/* up to 64 KiB guest GPFIFO ring */
#define GSP_VERBATIM_PIPE_MAX		64u	/* max simultaneous inflight tails on GB10B */

#define GSP_GDDR6_BLK_SHIFT		16u	/* 64 KiB coherence blocks */
#define GSP_GDDR6_BLK_SIZE		(1ULL << GSP_GDDR6_BLK_SHIFT)
#define GSP_GDDR6_BLK_MAX		65536u	/* up to 4 GiB guest VIDMEM */

enum gsp_gddr6_blk_state {
	GDDR6_BLK_SYSMEM = 0,	/* authoritative in vgpu->bars[1].vaddr */
	GDDR6_BLK_GDDR6 = 1,	/* authoritative in real physical host GDDR6 */
	GDDR6_BLK_BAR1_PIN = 2,	/* guest BAR1 mapped -> pinned in SYSMEM */
	GDDR6_BLK_PT_PIN = 3,	/* guest PT / ring / USERD -> pinned SYSMEM */
};

#define GSP_VERBATIM_USERD_GPGET_OFF	0x88u
#define GSP_VERBATIM_USERD_GPPUT_OFF	0x8cu
#define GSP_VERBATIM_USERD_SCAN_LIM	0x20000000ULL     /* 512 MiB */

#define GSP_VERBATIM_CLASS_2D		0x902du
#define GSP_VERBATIM_CLASS_I2M		0xa140u
#define GSP_VERBATIM_CLASS_I2M_BW	0xcd40u
#define GSP_VERBATIM_CLASS_CE		0xc5b5u
#define GSP_VERBATIM_CLASS_CE_AMP	0xc7b5u
#define GSP_VERBATIM_CLASS_CE_BW_A	0xc9b5u
#define GSP_VERBATIM_CLASS_CE_BW_B	0xcab5u
#define GSP_VERBATIM_CLASS_GR3D		0xc597u
#define GSP_VERBATIM_CLASS_GR3D_AMP	0xc797u
#define GSP_VERBATIM_CLASS_GR3D_BW_A	0xcd97u
#define GSP_VERBATIM_CLASS_GR3D_BW	0xce97u
#define GSP_VERBATIM_CLASS_COMPUTE	0xc5c0u
#define GSP_VERBATIM_CLASS_COMPUTE_AMP	0xc7c0u
#define GSP_VERBATIM_CLASS_COMPUTE_BW_A	0xcdc0u
#define GSP_VERBATIM_CLASS_COMPUTE_BW	0xcec0u
#define GSP_VERBATIM_CLASS_CH_TURING	0xc46fu
#define GSP_VERBATIM_CLASS_CH_AMPERE	0xc56fu
#define GSP_VERBATIM_CLASS_CH_VOLTA	0xc36fu
#define GSP_VERBATIM_CLASS_CH_BW_A	0xc96fu
#define GSP_VERBATIM_CLASS_CH_BW_B	0xca6fu

static inline bool verbatim_is_ch_class(u32 cls)
{
	return cls == GSP_VERBATIM_CLASS_CH_TURING ||
	       cls == GSP_VERBATIM_CLASS_CH_AMPERE ||
	       cls == GSP_VERBATIM_CLASS_CH_VOLTA ||
	       cls == GSP_VERBATIM_CLASS_CH_BW_A ||
	       cls == GSP_VERBATIM_CLASS_CH_BW_B;
}

static inline bool verbatim_is_ce_class(u32 cls)
{
	return cls == GSP_VERBATIM_CLASS_CE ||
	       cls == GSP_VERBATIM_CLASS_CE_AMP ||
	       cls == GSP_VERBATIM_CLASS_CE_BW_A ||
	       cls == GSP_VERBATIM_CLASS_CE_BW_B;
}

static inline bool verbatim_is_gr3d_class(u32 cls)
{
	return cls == GSP_VERBATIM_CLASS_GR3D ||
	       cls == GSP_VERBATIM_CLASS_GR3D_AMP ||
	       cls == GSP_VERBATIM_CLASS_GR3D_BW_A ||
	       cls == GSP_VERBATIM_CLASS_GR3D_BW;
}

static inline bool verbatim_is_compute_class(u32 cls)
{
	return cls == GSP_VERBATIM_CLASS_COMPUTE ||
	       cls == GSP_VERBATIM_CLASS_COMPUTE_AMP ||
	       cls == GSP_VERBATIM_CLASS_COMPUTE_BW_A ||
	       cls == GSP_VERBATIM_CLASS_COMPUTE_BW;
}

#define GSP_VERBATIM_DBG1_CAP		64u
#define GSP_VERBATIM_DBG2_CAP		32u
#define GSP_VERBATIM_CE_COV_CAP		16u

#define GSP_VERBATIM_PT_CACHE_BITS	12	/* 4096 buckets for pinned PT pages */
#define GSP_VERBATIM_PD0_SNAP_BITS	10	/* 1024 buckets (~256 PD0s @ 128 GiB) */

struct gsp_verbatim_pd0_snap {
	struct hlist_node node;
	u32 pd0_key;			/* pde_index >> 8 (512 MiB PD0 slot) */
	u64 pd0_pa;			/* guest sysmem PA of PD0 page */
	u32 sync_gen;			/* last vas->sync_gen that fast-skipped */
	u32 win_count;			/* live installed windows in this PD0 */
	bool valid;			/* all non-empty slots installed (shape 2/3/4) */
	bool all_huge_2m;		/* all non-empty slots are 2 MiB huge leaves */
	u64 snap[512];			/* exact 4 KiB snapshot of guest PD0 */
};

struct gsp_verbatim_pt_page {
	struct hlist_node node;
	u64 gpa_page;			/* PAGE_ALIGNED guest IOVA */
	struct page *pg;		/* pinned via vfio_pin_pages or shmem */
	bool from_shmem;		/* true = put_page(); false = vfio_unpin_pages() */
};

struct gsp_verbatim_win {
	struct hlist_node node;
	u32 pde_index;
	bool installed;
	bool live;		/* currently has valid mirrored mapping(s) */
	bool promote_pending;	/* deferred SYSMEM -> GDDR6 promote on next L1 sync */
	u8 fast_shape;		/* 2 = 2M huge leaf, 3 = 64K leaf table, 4 = 4K leaf table */
	u64 fast_big;		/* big PDE (shape 2/3) or small PDE (shape 4) */
	u64 fast_pt64k[32];
	u64 pte_hash;
	u32 gen;
	struct gsp_phys_hw_pt pt;
	u64 guest_pte[512];
	u64 host_pte[512];
	struct page *pinned[512];
	dma_addr_t pinned_dma[512];	/* GB10B SMMUv3 dev IOVA */
	u64 pinned_pa[512];		/* 4K aligned SYS GPA/IOVA or FB off */
	u8 pinned_ap[512];		/* 0=none, 1=SYS, 2=FB */
	u64 pinned_pa_min;		/* inclusive min pinned_pa in window */
	u64 pinned_pa_max;		/* exclusive max pinned_pa + PAGE_SIZE */
	bool gb10b_huge;		/* mapped via huge_sgt as 2 MiB huge leaf */
	bool gb10b_batch_pinned;	/* 4K split window still holding batch VFIO pins */
	struct sg_table huge_sgt;	/* 512-page SMMUv3 scatter-gather table */
	dma_addr_t huge_dma;		/* 2 MiB-aligned contiguous SMMUv3 IOVA */
	u64 huge_pte;			/* Blackwell GMMU v3 2 MiB leaf PTE */
};

/* Per-VAS walk workspace (kvzalloc'd when hw_vas activates, under mirror_lock). */
struct gsp_verbatim_sync_scratch {
	u64 pd4[4];			/* GB10B 5-level PD4 root */
	u64 pd3[GSP_VERBATIM_PDB_MAX_ENTRIES];
	u64 pd2[512];
	u64 pd1[512];
	u64 pd0[512];			/* 256 dual entries (big, small) */
	u64 pt4k[512];
	u64 pt64k[32];
	u64 eff_pte[512];
	u32 ops_cap;
	struct gsp_phys_hw_pde2_op *new_ops;
	struct gsp_verbatim_win **new_wins;
};

struct gsp_verbatim_vas {
	struct kref ref;
	struct list_head list;
	bool dead;

	struct nv_vgpu_device *vgpu;
	u32 h_client;
	u32 h_vaspace;

	/* Authoritative guest PDB metadata */
	u64 guest_pdb_pa;
	u32 guest_pdb_entries;
	bool guest_pdb_vidmem;

	/* Heavy host mirror state — protected by mirror_lock */
	struct mutex mirror_lock;
#ifdef CONFIG_VFIO_VGSP_EXP_KV_ISOLATION
	struct vgsp_kv_guard *kv;
#endif
	u32 lane_refs;
	atomic_t inflight_lanes;
	bool unmap_deferred;
	DECLARE_BITMAP(gr_va_slots, GSP_VERBATIM_GR_VA_SLOTS);
	DECLARE_BITMAP(ce_va_slots, GSP_VERBATIM_CE_VA_SLOTS);
	struct gsp_phys_hw_vas hw_vas;
	struct gsp_verbatim_sync_scratch *scratch;
	DECLARE_HASHTABLE(win_ht, GSP_VERBATIM_WIN_HASH_BITS);
	u32 nwins;
	u32 live_wins;		/* windows with w->live == true */
	DECLARE_HASHTABLE(pt_cache_ht, GSP_VERBATIM_PT_CACHE_BITS);
	DECLARE_HASHTABLE(pd0_snap_ht, GSP_VERBATIM_PD0_SNAP_BITS);
	u32 pt_cache_cnt;
	u64 pt_cache_last_gpa;
	struct page *pt_cache_last_pg;
	bool has_z_kind;
	bool promote_pending;
	u32 sync_gen;
	u64 sync_count;
	u64 last_sync_ns;
	u64 last_sync_start_ns;
	u64 synced_pte_gen;
	u64 synced_gddr6_gen;
	u64 inval_count;
	u32 dbg_log;
	u32 fm_log;
	u32 rebase_log;
	u32 last_root_entries;
	u32 last_added;
	u32 last_seen;
	u32 last_added_first_pde;
	u64 last_added_first_va;
	u64 last_added_va[4];
	u64 last_root_e[4];
};

/* Candidate channel seen at ALLOC(0xc46f/0xc36f) before 0xc597/0xc5b5 arrives. */
struct gsp_verbatim_cand {
	bool used;
	bool is_ce;			/* true = user async-CE candidate */
	bool ce_ready;			/* true once child 0xc5b5 allocated */
	struct nv_vgpu_device *vgpu;
	u32 h_client;
	u32 h_channel;
	u32 h_tsg;
	u32 h_ctxshare;
	u32 h_vaspace;
	u32 raw_engine_type;
	u32 internal_flags;
	u32 process_id;
	u32 guest_cid;
	u32 ch_class;
	u32 child_mask;
	u32 ce_engine_type;
	u64 gpfifo_va;
	u32 gpfifo_entries;
	u64 userd_wire_pa;
	u32 userd_wire_as;
};

enum gsp_verbatim_lane_state {
	VERBATIM_LANE_FREE = 0,
	VERBATIM_LANE_PROMOTED,
	VERBATIM_LANE_READY,
	VERBATIM_LANE_FAULTED,
};

struct gsp_verbatim_pipe_ent {
	u32 seq;
	u32 guest_end;
	u32 host_end;
};

struct gsp_verbatim_selfmod_state {
	u32 ce_hi, ce_lo;
	bool ce_have_hi, ce_have_lo;
	u32 i2m_hi, i2m_lo;
	bool i2m_have_hi, i2m_have_lo;
	u32 gr_hi, gr_lo;
	bool gr_have_hi, gr_have_lo;
};

struct gsp_verbatim_lane {
	enum gsp_verbatim_lane_state state;
	u32 slot;			/* 0..63 = GR0, 64..127 = async CE */
	u32 hw_slot;			/* global host RM slot or NONE */
	u32 va_slot;			/* per-VAS VA slice (0..27 GR0 / 0..31 CE) or NONE */
	bool is_ce;
	bool lazy_on_kick;		/* defer HW build until wire GP_PUT != 0 */

	struct nv_vgpu_device *vgpu;
	u32 h_client;
	u32 h_channel;
	u32 h_gr3d;			/* guest 0xc597 child handle (event src) */

	u32 h_tsg;
	u32 h_ctxshare;
	u32 h_vaspace;
	u32 raw_engine_type;
	u32 internal_flags;
	u32 process_id;
	u32 guest_cid;
	u32 ch_class;
	u32 child_mask;
	u32 ce_engine_type;

	u64 guest_gpfifo_va;
	u32 guest_gpfifo_entries;
	u64 guest_userd_wire_pa;
	u32 guest_userd_wire_as;
	u64 guest_userd_pa;
	u32 guest_userd_as;
	bool guest_userd_latched;
	struct page *userd_pin_page;	/* GB10B pinned guest USERD page */
	u64 userd_pin_gpa;		/* page-aligned GPA of userd_pin_page */
	struct page *ring_pin_pages[GSP_VERBATIM_RING_PIN_MAX];
	u64 ring_pin_gpas[GSP_VERBATIM_RING_PIN_MAX];
	u32 ring_pin_n;
	u32 guest_get;
	u32 guest_submitted;		/* next guest GPFIFO index to submit */
	u32 userd_scan_tries;
	u32 userd_bar1_misses;
	unsigned long userd_scan_at;
	u32 userd_initial_put;
	u32 userd_last_put;
	bool userd_put_advanced;
	unsigned long userd_last_adv_at;
	u64 userd_latched_pokes;
	u32 userd_relatch_count;
	u64 userd_reject_offs[GSP_VERBATIM_USERD_REJECT_MAX];
	u32 userd_reject_n;
	u64 promote_pokes;		/* doorbell pokes at promotion */
	unsigned long ready_since;	/* jiffies when lane reached READY */
	u64 userd_scan_pokes;		/* doorbell pokes at last USERD scan */
	bool userd_diag_logged;		/* bounded miss diag logged once */
	bool ring_frontier_active;	/* mode=2 unlatched ring-frontier */
	bool ring_frontier_logged;	/* bounded ring-frontier entry log */
	u32 ring_frontier_put;		/* last frontier cursor when unlatched */
	u32 ring_shadow_entries;	/* allocated slots in ring_shadow */
	struct gsp_phys_gp_entry *ring_shadow; /* last-submitted raw entries */

	struct gsp_verbatim_vas *vas;
	struct gsp_phys_hw_lane hw;
#ifdef CONFIG_VFIO_VGSP_EXP_KV_ISOLATION
	u64 kv_lease;
#endif

	u32 host_put;
	u32 host_get_cached;
	u32 tail_seq;
	bool burst_active;
	u32 burst_target_put;
	u32 burst_cursor;
	unsigned long burst_since;
	bool inflight;
	u32 inflight_seq;
	u32 inflight_guest_end;
	unsigned long inflight_since;
	u64 inflight_since_ns;
	struct gsp_verbatim_pipe_ent pipe_q[GSP_VERBATIM_PIPE_MAX];
	u32 pipe_head;
	u32 pipe_tail;
	u32 pipe_cnt;
	unsigned long last_event_at;
	u64 last_activity_ns;		/* lockless monotonic ns of last active tick */
	u64 last_mid_irq_ns;		/* GB10B mid-batch non-stall IRQ pulse */
	u64 batches_submitted;
	u64 entries_submitted;

	u32 dbg1_log;
	u32 dbg2_log;
	u32 ce_cov_log;
	u32 ce_cov_post_log;
	bool ce_cov_pending;
	u64 ce_cov_src;
	u64 ce_cov_dst;
	u32 ce_cov_bytes;
	u32 ce_cov_dma;
	u64 ce_cov_pre_src8;
	u64 ce_cov_pre_dst8;
	u32 ce_sync_log;
	u32 grwd_drop_log;		/* GRWD bit0: bounded drop receipts */
	u32 grwd_heals;			/* GRWD bit1: acquire authors */
	u32 zeta_2d_patch_log;		/* bounded NV902D Z-clear splice logs */
	u32 pb_run_left;		/* tail guard: open-run data words owed */
	bool pb_run_unknown;		/* tail guard: scan budget exceeded */
	bool tail_deferred;		/* tail withheld for an open run */
	unsigned long tail_deferred_since;
	u32 tail_defer_log;		/* bounded defer receipts */
	u32 tail_scan_log;		/* bounded routine PERF-TAIL/TAIL-SCAN logs */
	/* Persistent WDDM self-modifying GPFIFO destination registers per subch. */
	struct gsp_verbatim_selfmod_state selfmod;
	/* PERF: wall-clock breakdown of the batch that owns the tail. */
	u64 perf_start_ns;		/* guest SUBMIT detection */
	u64 perf_first_write_ns;	/* just before the host ring write */
	u64 perf_last_write_ns;		/* just after the host ring write */
	u32 perf_n;			/* entries replayed */
	u32 perf_tail;			/* tail appended (0/1) */
	u32 perf_guest_start;		/* guest cursor at submit */
	u32 perf_host_put;		/* host ring put after submit */
	unsigned long pb_wait_since;	/* bounded wait for unmapped PB VA */
	unsigned long open_pb_wait_since; /* bounded wait for open WDDM method */
	struct gsp_phys_gp_entry *batch_buf; /* GSP_VERBATIM_BATCH_MAX */
};

struct gsp_verbatim_exempt_ent {
	bool active;
	struct nv_vgpu_device *vgpu;
	u32 h_client;
	u32 h_channel;
};

struct gsp_verbatim_page_node {
	struct hlist_node node;
	struct nv_vgpu_device *vgpu;
	u64 page_base;
	u32 ap;				/* 1 = SYS, 2 = FB */
	u32 refcnt;
};

struct gsp_verbatim_unpin_ent {
	struct page *pg;
	dma_addr_t dma;
	u64 page_base;
	u8 ap;
};

struct gsp_verbatim_unpin_vec {
	struct gsp_verbatim_unpin_ent *items;
	u32 n;
	u32 cap;
};

/*
 * ============================================================
 * Global State & Locks
 * ============================================================
 */

static DEFINE_MUTEX(verbatim_lock);			/* L1 */
static LIST_HEAD(verbatim_vas_list);			/* under L1 */
static u32 verbatim_vas_count;				/* under L1 */
static DECLARE_BITMAP(verbatim_vas_slots, GSP_VERBATIM_MAX_VAS); /* under L1 */
static DECLARE_BITMAP(verbatim_gr_hw_slots, GSP_VERBATIM_HW_GR_MAX); /* under L1 */
static DECLARE_BITMAP(verbatim_ce_hw_slots, GSP_VERBATIM_HW_CE_MAX); /* under L1 */

struct gsp_verbatim_vas_alias_ent {
	struct nv_vgpu_device *vgpu;
	u32 dst_client;
	u32 dst_obj;
	u32 src_client;
	u32 src_obj;
};
static struct gsp_verbatim_vas_alias_ent verbatim_vas_aliases[GSP_VERBATIM_MAX_VAS_ALIASES]; /* L1 */
static u32 verbatim_vas_alias_cursor; /* L1 */

static struct gsp_verbatim_cand verbatim_cands[GSP_VERBATIM_MAX_CANDS]; /* L1 */
static struct gsp_verbatim_lane verbatim_lanes[GSP_VERBATIM_MAX_LANES]; /* L1 */

static atomic_t verbatim_active_lanes = ATOMIC_INIT(0);
static atomic_t verbatim_exempt_refs = ATOMIC_INIT(0);
static atomic_t verbatim_state_refs = ATOMIC_INIT(0);
static atomic64_t verbatim_doorbell_pokes = ATOMIC64_INIT(0);
static atomic64_t verbatim_pte_gen = ATOMIC64_INIT(1);
static u64 verbatim_pte_dirty_ns;

static DEFINE_SPINLOCK(verbatim_exempt_lock);		/* L6 */
static struct gsp_verbatim_exempt_ent verbatim_exempt[GSP_VERBATIM_MAX_LANES];
static struct gsp_verbatim_exempt_ent verbatim_cand_exempt[GSP_VERBATIM_MAX_CANDS];

static DEFINE_SPINLOCK(verbatim_gpa_lock);		/* L6 */
static DEFINE_HASHTABLE(verbatim_page_ht, GSP_VERBATIM_GPA_HASH_BITS);

/*
 * Per-vGPU, per-64 KiB guest VIDMEM residency state.
 * Strict lock order: L1 (verbatim_lock) -> L2 (vas->mirror_lock) ->
 * L2b (verbatim_gddr6_lock) -> L3a (gsp_phys_gddr6_lock) -> L3b (gsp_phys_rm_lock).
 * Each vGPU owns a strictly disjoint physical host GDDR6 slice and its own
 * coherence block table (vgpu->gddr6_blk / gddr6_bar1_epoch), so concurrent
 * tenants can never alias physical VRAM or clobber sibling coherence state.
 * Fast-path readers use lockless READ_ONCE before taking any lock.
 */
static DEFINE_MUTEX(verbatim_gddr6_lock);		/* L2b */
static atomic64_t verbatim_gddr6_promotes = ATOMIC64_INIT(0);
static atomic64_t verbatim_gddr6_demotes = ATOMIC64_INIT(0);
static atomic64_t verbatim_gddr6_zero_fast = ATOMIC64_INIT(0);
static u32 verbatim_gddr6_log_cnt;

static int verbatim_gddr6_vgpu_ensure_l2b(struct nv_vgpu_device *vgpu,
					  u64 fb_size)
{
	u32 blk_count;
	u8 *blk = NULL;
	u64 *epoch = NULL;
	u64 slice_off = 0, slice_bytes = 0;
	int ret;

	if (!vgpu || !fb_size)
		return -EINVAL;
	if (READ_ONCE(vgpu->gddr6_slice_valid) && READ_ONCE(vgpu->gddr6_blk))
		return 0;

	blk_count = (u32)min_t(u64,
			       DIV_ROUND_UP(fb_size, GSP_GDDR6_BLK_SIZE),
			       GSP_GDDR6_BLK_MAX);
	if (!blk_count)
		return -EINVAL;

	if (!vgpu->gddr6_blk) {
		blk = kvcalloc(blk_count, sizeof(*blk), GFP_KERNEL);
		epoch = kvcalloc(blk_count, sizeof(*epoch), GFP_KERNEL);
		if (!blk || !epoch) {
			kvfree(blk);
			kvfree(epoch);
			return -ENOMEM;
		}
		vgpu->gddr6_blk_count = blk_count;
		/* Publish preceding stores before advancing shared index/flag */
		smp_wmb();
		WRITE_ONCE(vgpu->gddr6_bar1_epoch, epoch);
		WRITE_ONCE(vgpu->gddr6_blk, blk);
	}

	if (!vgpu->gddr6_slice_valid) {
		ret = gsp_phys_gddr6_slice_alloc(vgpu, fb_size,
						 &slice_off, &slice_bytes);
		if (ret)
			return ret;
		vgpu->gddr6_slice_off = slice_off;
		vgpu->gddr6_slice_bytes = slice_bytes;
		/* Publish preceding stores before advancing shared index/flag */
		smp_wmb();
		WRITE_ONCE(vgpu->gddr6_slice_valid, true);
	}
	return 0;
}

static void verbatim_gddr6_vgpu_release_l2b(struct nv_vgpu_device *vgpu)
{
	u8 *blk;
	u64 *epoch;
	bool had_slice;

	if (!vgpu)
		return;
	blk = vgpu->gddr6_blk;
	epoch = vgpu->gddr6_bar1_epoch;
	had_slice = vgpu->gddr6_slice_valid;

	WRITE_ONCE(vgpu->gddr6_slice_valid, false);
	WRITE_ONCE(vgpu->gddr6_blk, NULL);
	WRITE_ONCE(vgpu->gddr6_bar1_epoch, NULL);
	vgpu->gddr6_blk_count = 0;
	vgpu->gddr6_slice_off = 0;
	vgpu->gddr6_slice_bytes = 0;
	atomic_set(&vgpu->gddr6_active_blks, 0);
	atomic64_set(&vgpu->gddr6_state_gen, 0);

	if (had_slice)
		gsp_phys_gddr6_slice_free(vgpu);
	kvfree(blk);
	kvfree(epoch);
}

/*
 * Wait (bounded) for all currently inflight verbatim lanes on @vgpu to retire
 * their active hardware batch by polling their coherent host semaphore directly
 * (safe while verbatim_lock is held because the physical GPU updates the
 * semaphore via DMA independently of verbatim_lock).
 */
static void verbatim_fb_quiesce_gpu_locked(struct nv_vgpu_device *vgpu)
{
	/*
	 * On Windows WDDM, a GR0 lane (e.g. KMD slot=2 or a user GR0 channel)
	 * can sit inflight parked in a hardware SEMAPHORE_ACQUIRE waiting for
	 * svc_thread() (software CE) or guest BAR1 CPU writes to complete and
	 * release that semaphore. Waiting 500 ms per demoted 64 KiB block on
	 * such a semaphore-parked lane stalls svc_thread() for 60 s and trips
	 * the GR0 watchdog (AB-BA deadlock). Skip the KMD VAS (0xff000870,
	 * pinned in sysmem with zero GDDR6 pages) and bound WDDM quiesce to
	 * 5 ms so active microsecond draws drain while semaphore-parked lanes
	 * never deadlock svc_thread().
	 */
	bool fast_quiesce = vgpu &&
		(vgpu->is_wddm_guest || vgsp_is_host_client(vgpu));
	u64 now_ns = ktime_get_ns();
	ktime_t deadline = fast_quiesce ?
		ktime_add_ms(ktime_get(), 8) :
		ktime_add_ms(ktime_get(), 500);
	u32 i;

	for (;;) {
		bool any_busy = false;

		for (i = 0; i < GSP_VERBATIM_MAX_LANES; i++) {
			struct gsp_verbatim_lane *lane = &verbatim_lanes[i];
			u32 got;

			if (lane->state != VERBATIM_LANE_READY ||
			    lane->vgpu != vgpu || !lane->inflight ||
			    !lane->hw.c[GSP_PHYS_HW_C_SEM].va)
				continue;
			if (fast_quiesce) {
				if (vgpu->is_wddm_guest && lane->vas &&
				    lane->vas->h_vaspace == 0xff000870u)
					continue;
				/*
				 * A lane already inflight >= 10 ms is parked on
				 * a hardware SEMAPHORE_ACQUIRE waiting on a
				 * sibling channel (e.g. CUDA/Vulkan GR0 waiting
				 * on CE sync_vas) or guest CPU; spinning here
				 * under verbatim_lock cannot drain it and
				 * starves gsp-verbatim, while active 1-4 ms
				 * GPU batches drain cleanly.
				 */
				if (lane->inflight_since_ns &&
				    now_ns > lane->inflight_since_ns &&
				    (now_ns - lane->inflight_since_ns) >=
				    10000000ULL)
					continue;
			}
			got = READ_ONCE(*(u32 *)lane->hw.c[GSP_PHYS_HW_C_SEM].va);
			if (got != lane->inflight_seq) {
				any_busy = true;
				break;
			}
		}
		if (!any_busy)
			return;
		if (ktime_after(ktime_get(), deadline)) {
			if (!fast_quiesce)
				pr_warn_ratelimited("vgsp-gddr6: quiesce_gpu timed out waiting for inflight batch\n");
			return;
		}
		cpu_relax();
	}
}

/*
 * Flip any mirrored host GDDR6 PTEs in [b0..b1] back to SYSMEM inside one
 * already-locked VAS (caller holds L2 vas->mirror_lock).
 */
static void verbatim_fb_flip_one_vas_locked(struct gsp_verbatim_vas *vas,
					    u32 b0, u32 b1)
{
	u64 lo = (u64)b0 << GSP_GDDR6_BLK_SHIFT;
	u64 hi = ((u64)b1 + 1ULL) << GSP_GDDR6_BLK_SHIFT;
	u64 pte_low = (READ_ONCE(gsp_phys_verbatim_pte_mode) == 2u) ?
		      0x5ULL : 0xdULL;
	struct gsp_verbatim_win *w;
	u32 bkt, s;
	bool vas_dirty = false;

	if (!vas || !vas->vgpu || !vas->hw_vas.active)
		return;

	hash_for_each(vas->win_ht, bkt, w, node) {
		bool win_dirty = false;

		for (s = 0; s < 512u; s++) {
			u64 g_pa, hpa = 0, e;
			struct page *pg = NULL;
			u32 kind;

			if (w->pinned_ap[s] != GSP_VERBATIM_AP_GDDR6)
				continue;
			g_pa = w->pinned_pa[s];
			if (g_pa < lo || g_pa >= hi)
				continue;
			if (gsp_sema_fb_shadow_page_vgpu(vas->vgpu, g_pa,
							 &hpa, &pg) ||
			    !pg)
				continue;
			e = w->guest_pte[s];
			kind = (u32)((le64_to_cpu(w->host_pte[s]) >> 56) &
				     0xffu);
			w->host_pte[s] = cpu_to_le64(
				pte_low |
				(e & 0x60ULL) |
				((hpa >> 12) << 8) |
				((u64)kind << 56));
			w->pinned[s] = pg;
			w->pinned_ap[s] = (u8)GSP_VERBATIM_AP_FB;
			win_dirty = true;
		}
		if (win_dirty) {
			if (w->installed && w->pt.va)
				memcpy(w->pt.va, w->host_pte,
				       sizeof(w->host_pte));
			w->fast_shape = 0u;
			vas_dirty = true;
		}
	}

	if (vas_dirty) {
		dma_wmb();
		gsp_phys_hw_tlb_invalidate(vas->hw_vas.h_vas);
	}
}

/*
 * Reconcile all installed FB/GDDR6 leaf PTEs in @vas with the current
 * per-vGPU GDDR6 residency table (vgpu->gddr6_blk[]). Handles both:
 *  - SYSMEM -> GDDR6 promotions done by this or any sibling VAS (so multi-
 *    process WDDM shared surfaces like DWM/DXGI/app swapchains never split
 *    between bars[1].vaddr and physical GDDR6), and
 *  - GDDR6 -> SYSMEM demotions done while another VAS held mirror_lock.
 *
 * Caller MUST hold L2 (vas->mirror_lock) and NOT L2b (verbatim_gddr6_lock).
 */
static inline u64 verbatim_gb10b_pte_low12(u64 guest_pte, bool is_huge);

static void verbatim_fb_reconcile_one_vas_locked(struct gsp_verbatim_vas *vas)
{
	struct nv_vgpu_device *vgpu;
	struct gsp_verbatim_win *w;
	struct page *put_batch[64];
	u64 ggen, min_off, pte_low;
	u8 *blk;
	u32 blk_cnt, bkt, s, n_put = 0;
	bool slice_ok, vas_dirty = false;

	if (!vas || !vas->vgpu || vas->vgpu->is_gb10b || !vas->hw_vas.active)
		return;
	vgpu = vas->vgpu;
	if (!gsp_phys_gddr6_enabled())
		return;

	ggen = (u64)atomic64_read(&vgpu->gddr6_state_gen);
	if (vas->synced_gddr6_gen == ggen)
		return;
	/* Pair with producer write barrier before reading shared payload */
	smp_rmb();

	blk = READ_ONCE(vgpu->gddr6_blk);
	blk_cnt = READ_ONCE(vgpu->gddr6_blk_count);
	slice_ok = READ_ONCE(vgpu->gddr6_slice_valid);
	min_off = gsp_phys_gddr6_min_off();
	pte_low = (READ_ONCE(gsp_phys_verbatim_pte_mode) == 2u) ?
		  0x5ULL : 0xdULL;

	hash_for_each(vas->win_ht, bkt, w, node) {
		bool win_dirty = false;

		if (!w->installed)
			continue;
		for (s = 0; s < 512u; s++) {
			u8 ap = w->pinned_ap[s];
			u64 g_pa, e;
			u32 b, kind;

			if (ap == GSP_VERBATIM_AP_FB) {
				u64 host_fb_pa = 0;

				g_pa = w->pinned_pa[s];
				if (g_pa < min_off || !blk || !slice_ok)
					continue;
				b = (u32)(g_pa >> GSP_GDDR6_BLK_SHIFT);
				if (b >= blk_cnt ||
				    READ_ONCE(blk[b]) != GDDR6_BLK_GDDR6)
					continue;
				if (gsp_phys_gddr6_fb_pa(
						vgpu->gddr6_slice_off,
						vgpu->gddr6_slice_bytes,
						g_pa, &host_fb_pa))
					continue;
				e = w->guest_pte[s];
				if (vgsp_arch_is_blackwell(vgpu->arch)) {
					w->host_pte[s] = cpu_to_le64(
						0x1ULL |
						(e & 0x0f28ULL) |
						(host_fb_pa &
						 0x000000fffffff000ULL));
				} else {
					kind = (u32)((le64_to_cpu(w->host_pte[s]) >> 56) &
						     0xffu);
					w->host_pte[s] = cpu_to_le64(
						0x1ULL |
						(e & 0x68ULL) |
						((host_fb_pa >> 12) << 8) |
						((u64)kind << 56));
				}
				if (w->pinned[s]) {
					put_batch[n_put++] = w->pinned[s];
					w->pinned[s] = NULL;
					if (n_put == ARRAY_SIZE(put_batch)) {
						if (w->pt.va)
							memcpy(w->pt.va,
							       w->host_pte,
							       sizeof(w->host_pte));
						dma_wmb();
						gsp_phys_hw_tlb_invalidate(
							vas->hw_vas.h_vas);
						while (n_put)
							put_page(put_batch[--n_put]);
					}
				}
				w->pinned_dma[s] = 0;
				w->pinned_ap[s] = (u8)GSP_VERBATIM_AP_GDDR6;
				win_dirty = true;
			} else if (ap == GSP_VERBATIM_AP_GDDR6) {
				u64 hpa = 0;
				struct page *pg = NULL;

				g_pa = w->pinned_pa[s];
				b = (u32)(g_pa >> GSP_GDDR6_BLK_SHIFT);
				if (blk && slice_ok && b < blk_cnt &&
				    READ_ONCE(blk[b]) == GDDR6_BLK_GDDR6)
					continue;
				if (gsp_sema_fb_shadow_page_vgpu(vgpu, g_pa,
								 &hpa, &pg) ||
				    !pg)
					continue;
				e = w->guest_pte[s];
				if (vgsp_arch_is_blackwell(vgpu->arch)) {
					w->host_pte[s] = cpu_to_le64(
						verbatim_gb10b_pte_low12(e, false) |
						(hpa & 0x000ffffffffff000ULL));
				} else {
					kind = (u32)((le64_to_cpu(w->host_pte[s]) >> 56) &
						     0xffu);
					w->host_pte[s] = cpu_to_le64(
						pte_low |
						(e & 0x60ULL) |
						((hpa >> 12) << 8) |
						((u64)kind << 56));
				}
				w->pinned[s] = pg;
				w->pinned_ap[s] = (u8)GSP_VERBATIM_AP_FB;
				win_dirty = true;
			}
		}
		if (win_dirty) {
			if (w->pt.va)
				memcpy(w->pt.va, w->host_pte,
				       sizeof(w->host_pte));
			vas_dirty = true;
		}
	}

	if (vas_dirty || n_put) {
		dma_wmb();
		gsp_phys_hw_tlb_invalidate(vas->hw_vas.h_vas);
		while (n_put)
			put_page(put_batch[--n_put]);
	}
	WRITE_ONCE(vas->synced_gddr6_gen, ggen);
}

/*
 * Reconcile every live VAS of @vgpu whose GDDR6 residency generation lags
 * vgpu->gddr6_state_gen. Caller MUST hold L1 (verbatim_lock) and NO L2
 * (mirror_lock).
 */
static void verbatim_fb_reconcile_all_vas_locked(struct nv_vgpu_device *vgpu)
{
	struct gsp_verbatim_vas *vas;
	u64 ggen;

	if (!vgpu || vgpu->is_gb10b || !gsp_phys_gddr6_enabled())
		return;
	ggen = (u64)atomic64_read(&vgpu->gddr6_state_gen);
	list_for_each_entry(vas, &verbatim_vas_list, list) {
		if (vas->dead || vas->vgpu != vgpu || !vas->hw_vas.active)
			continue;
		if (READ_ONCE(vas->synced_gddr6_gen) == ggen)
			continue;
		mutex_lock(&vas->mirror_lock);
		if (!vas->dead && vas->hw_vas.active)
			verbatim_fb_reconcile_one_vas_locked(vas);
		mutex_unlock(&vas->mirror_lock);
	}
}

/*
 * Rewrite any mirrored host GDDR6 PTEs in [b0..b1] back to host DRAM SYSMEM
 * across all live verbatim VASes of @vgpu. Caller MUST hold L1 verbatim_lock
 * (and NOT hold any L2 mirror_lock).
 */
static void verbatim_fb_flip_ptes_to_sysmem_locked(
		struct nv_vgpu_device *vgpu, u32 b0, u32 b1)
{
	struct gsp_verbatim_vas *vas;

	list_for_each_entry(vas, &verbatim_vas_list, list) {
		if (vas->vgpu != vgpu || !vas->hw_vas.active)
			continue;
		mutex_lock(&vas->mirror_lock);
		verbatim_fb_flip_one_vas_locked(vas, b0, b1);
		mutex_unlock(&vas->mirror_lock);
	}
}

/*
 * Pull any GDDR6 blocks in [b0..b1] back to bars[1].vaddr under L2b
 * (verbatim_gddr6_lock) and set their state to >= min_state. Returns true if
 * at least one block was demoted from GDDR6. Safe under L1, L2, or unlocked.
 */
static bool verbatim_fb_pull_blocks_l2b(struct nv_vgpu_device *vgpu,
					u32 b0, u32 b1, u8 min_state,
					u64 bar1_epoch)
{
	u32 b, run_start = 0, run_cnt = 0;
	u8 *blk;
	u64 *epoch;
	bool any_gddr6 = false;

	mutex_lock(&verbatim_gddr6_lock);
	blk = vgpu->gddr6_blk;
	epoch = vgpu->gddr6_bar1_epoch;
	if (!blk || !epoch) {
		if (min_state == GDDR6_BLK_SYSMEM) {
			mutex_unlock(&verbatim_gddr6_lock);
			return false;
		}
		/* Allocate per-vGPU table for BAR1/PT pin tracking before first promote. */
		u32 cnt = (u32)min_t(u64,
				     DIV_ROUND_UP(nv_vgpu_fb_emul_size(vgpu),
						  GSP_GDDR6_BLK_SIZE),
				     GSP_GDDR6_BLK_MAX);
		if (!cnt) {
			mutex_unlock(&verbatim_gddr6_lock);
			return false;
		}
		blk = kvcalloc(cnt, sizeof(*blk), GFP_KERNEL);
		epoch = kvcalloc(cnt, sizeof(*epoch), GFP_KERNEL);
		if (!blk || !epoch) {
			kvfree(blk);
			kvfree(epoch);
			mutex_unlock(&verbatim_gddr6_lock);
			return false;
		}
		vgpu->gddr6_blk_count = cnt;
		/* Publish preceding stores before advancing shared index/flag */
		smp_wmb();
		WRITE_ONCE(vgpu->gddr6_bar1_epoch, epoch);
		WRITE_ONCE(vgpu->gddr6_blk, blk);
	}
	if (b0 >= vgpu->gddr6_blk_count) {
		mutex_unlock(&verbatim_gddr6_lock);
		return false;
	}
	if (b1 >= vgpu->gddr6_blk_count)
		b1 = vgpu->gddr6_blk_count - 1u;

	for (b = b0; b <= b1; b++) {
		if (blk[b] == GDDR6_BLK_GDDR6) {
			any_gddr6 = true;
			break;
		}
	}
	if (any_gddr6 && vgpu->gddr6_slice_valid) {
		for (b = b0; b <= b1 + 1u; b++) {
			bool is_fb = (b <= b1) && (blk[b] == GDDR6_BLK_GDDR6);

			if (is_fb) {
				if (!run_cnt)
					run_start = b;
				run_cnt++;
			} else if (run_cnt) {
				u64 roff = (u64)run_start << GSP_GDDR6_BLK_SHIFT;
				u32 rlen = run_cnt << GSP_GDDR6_BLK_SHIFT;
				int rc;

				rc = gsp_phys_gddr6_copy_from_fb(
					vgpu->gddr6_slice_off,
					vgpu->gddr6_slice_bytes,
					roff, (u8 *)vgpu->bars[1].vaddr + roff,
					rlen);
				if (rc)
					pr_warn_ratelimited("vgsp-gddr6: demote copy_from_fb off=0x%llx len=0x%x rc=%d\n",
							    roff, rlen, rc);
				atomic_sub((int)run_cnt,
					   &vgpu->gddr6_active_blks);
				atomic64_add(run_cnt, &verbatim_gddr6_demotes);
				run_cnt = 0;
			}
		}
		for (b = b0; b <= b1; b++) {
			if (blk[b] == GDDR6_BLK_GDDR6)
				WRITE_ONCE(blk[b], min_state);
		}
		/* Publish preceding stores before advancing shared index/flag */
		smp_wmb();
		atomic64_inc(&vgpu->gddr6_state_gen);
		gsp_phys_verbatim_note_pte_dirty();
	}
	if (min_state != GDDR6_BLK_SYSMEM) {
		for (b = b0; b <= b1; b++) {
			if (blk[b] < min_state)
				WRITE_ONCE(blk[b], min_state);
			if (min_state == GDDR6_BLK_BAR1_PIN &&
			    epoch[b] < bar1_epoch)
				WRITE_ONCE(epoch[b], bar1_epoch);
		}
	}
	mutex_unlock(&verbatim_gddr6_lock);
	return any_gddr6;
}

/*
 * Ensure every 64 KiB block overlapping [fb_off, fb_off+len) is authoritative
 * in vgpu->bars[1].vaddr.
 * - When @locked_vas == NULL: caller holds L1 (verbatim_lock), NOT L2.
 * - When @locked_vas != NULL: caller holds L2 (locked_vas->mirror_lock), NOT
 *   necessarily L1 (e.g. MMU_INVALIDATE path); only L2b -> L3 are taken.
 */
static void verbatim_fb_ensure_sysmem_locked(
		struct nv_vgpu_device *vgpu, u64 fb_off, size_t len,
		u8 min_state, u64 bar1_epoch,
		struct gsp_verbatim_vas *locked_vas)
{
	u64 min_off = gsp_phys_gddr6_min_off();
	u64 end;
	u32 b0, b1;
	bool demoted;

	if (!vgpu || !vgpu->bars[1].vaddr || !len)
		return;
	if (fb_off + len < fb_off || fb_off + len > nv_vgpu_fb_emul_size(vgpu))
		return;
	if (fb_off + len <= min_off)
		return;

	end = fb_off + len - 1ULL;
	b0 = (u32)(max_t(u64, fb_off, min_off) >> GSP_GDDR6_BLK_SHIFT);
	b1 = (u32)(end >> GSP_GDDR6_BLK_SHIFT);
	if (b0 >= GSP_GDDR6_BLK_MAX)
		return;
	if (b1 >= GSP_GDDR6_BLK_MAX)
		b1 = GSP_GDDR6_BLK_MAX - 1u;

	/*
	 * Quiesce GPU batches only when called with L1 (top-level demote) AND
	 * at least one block in [b0..b1] is actually resident in GDDR6. Pure
	 * SYSMEM -> BAR1_PIN epoch bumps never need to stall inflight GR work.
	 */
	if (!locked_vas) {
		u8 *blk = READ_ONCE(vgpu->gddr6_blk);
		u32 blk_count = READ_ONCE(vgpu->gddr6_blk_count);
		bool need_quiesce = false;

		if (blk && blk_count) {
			u32 b, lim = min_t(u32, b1, blk_count - 1u);

			for (b = b0; b <= lim; b++) {
				if (READ_ONCE(blk[b]) == GDDR6_BLK_GDDR6) {
					need_quiesce = true;
					break;
				}
			}
		}
		if (need_quiesce)
			verbatim_fb_quiesce_gpu_locked(vgpu);
	}

	demoted = verbatim_fb_pull_blocks_l2b(vgpu, b0, b1, min_state,
					      bar1_epoch);
	if (demoted) {
		if (locked_vas)
			verbatim_fb_flip_one_vas_locked(locked_vas, b0, b1);
		else
			verbatim_fb_flip_ptes_to_sysmem_locked(vgpu, b0, b1);
		if (verbatim_gddr6_log_cnt < 32u) {
			verbatim_gddr6_log_cnt++;
			pr_info("vgsp-gddr6: demoted blks [%u..%u] (0x%llx..0x%llx) -> state=%u (active=%d)\n",
				b0, b1, (u64)b0 << GSP_GDDR6_BLK_SHIFT,
				((u64)b1 + 1ULL) << GSP_GDDR6_BLK_SHIFT,
				min_state,
				atomic_read(&vgpu->gddr6_active_blks));
		}
	}
}

/*
 * Batch-promote contiguous SYSMEM blocks overlapping an array of 512 effective
 * guest PTEs into this vGPU's isolated physical host GDDR6 slice. Caller holds
 * verbatim_lock + vas->mirror_lock.
 */
static void verbatim_fb_prepromote_win_locked(struct gsp_verbatim_vas *vas,
					      const u64 *eff_pte,
					      bool allow_promote)
{
	struct nv_vgpu_device *vgpu = vas->vgpu;
	u64 min_off, max_off, fb_size;
	u32 run_b = 0, run_cnt = 0, promoted = 0;
	u8 *blk;
	u32 blk_count, s;

	if (!gsp_phys_gddr6_enabled() || !vgpu || !vgpu->bars[1].vaddr)
		return;
	fb_size = nv_vgpu_fb_emul_size(vgpu);
	min_off = gsp_phys_gddr6_min_off();
	/*
	 * On Windows WDDM, nvlddmkm places global KMD engine fences,
	 * semaphore pages (e.g. 0xf8ba0xxx), KMD page tables, and instance
	 * blocks in the top 128 MiB of virtual FB. Keep that KMD control
	 * region permanently in coherent sysmem so software-CE semaphore
	 * writes never trigger a GDDR6 demote/quiesce while GR0 is inflight
	 * waiting on that same semaphore; all user textures, render targets,
	 * Z-buffers, shaders, and CUDA buffers below live in physical GDDR6.
	 */
	max_off = (vgpu->is_wddm_guest && fb_size > 0x10000000ULL) ?
		  (fb_size - 0x08000000ULL) : fb_size;
	if (max_off <= min_off)
		return;

	/*
	 * On Windows WDDM, the KMD system VAS (hVas=0xff000870) maps all KMD
	 * control buffers, global engine fences/semaphores, and VIDMEM page
	 * tables (updated by the paging CE and read by guest PT walks and CPU
	 * BAR1). Pin every FB block mapped in 0xff000870 as GDDR6_BLK_PT_PIN
	 * (permanent coherent sysmem) so neither 0xff000870 nor any user VAS
	 * sharing those KMD pages ever promotes them into GDDR6; all user
	 * textures, render targets, Z-buffers, and CUDA buffers in per-process
	 * VASes promote cleanly to physical GDDR6 below.
	 */
	if (vgpu->is_wddm_guest && vas->h_vaspace == 0xff000870u) {
		mutex_lock(&verbatim_gddr6_lock);
		if (!verbatim_gddr6_vgpu_ensure_l2b(vgpu, fb_size)) {
			blk = vgpu->gddr6_blk;
			blk_count = vgpu->gddr6_blk_count;
			for (s = 0; s < 512u; s++) {
				u64 e = eff_pte[s];
				u64 g_pa;
				u32 b;

				if (!(e & 1ULL) || ((e >> 1) & 3u) != 0u)
					continue;
				g_pa = ((e >> 8) & 0x01ffffffULL) << 12;
				if (g_pa < min_off ||
				    g_pa + GSP_GDDR6_BLK_SIZE > fb_size)
					continue;
				b = (u32)(g_pa >> GSP_GDDR6_BLK_SHIFT);
				if (b < blk_count &&
				    blk[b] != GDDR6_BLK_GDDR6 &&
				    blk[b] < GDDR6_BLK_PT_PIN)
					WRITE_ONCE(blk[b], GDDR6_BLK_PT_PIN);
			}
		}
		mutex_unlock(&verbatim_gddr6_lock);
		return;
	}

	if (!allow_promote)
		return;

	/*
	 * Quiesce active physical GPU batches BEFORE taking verbatim_gddr6_lock
	 * and copying SYSMEM -> GDDR6 if any block in this window is eligible
	 * for promotion, so an inflight sibling lane cannot finish writing into
	 * bars[1].vaddr after the snapshot copy has started. Caller holds L1
	 * verbatim_lock when allow_promote == true.
	 */
	{
		u8 *qblk = READ_ONCE(vgpu->gddr6_blk);
		u32 qcnt = READ_ONCE(vgpu->gddr6_blk_count);
		bool need_promote = false;

		for (s = 0; s < 512u; s++) {
			u64 e = eff_pte[s];
			u64 g_pa;
			u32 b;

			if (!(e & 1ULL) || ((e >> 1) & 3u) != 0u)
				continue;
			g_pa = ((e >> 8) & 0x01ffffffULL) << 12;
			if (g_pa < min_off ||
			    g_pa + GSP_GDDR6_BLK_SIZE > max_off)
				continue;
			b = (u32)(g_pa >> GSP_GDDR6_BLK_SHIFT);
			if (!qblk || (b < qcnt &&
				      READ_ONCE(qblk[b]) == GDDR6_BLK_SYSMEM)) {
				need_promote = true;
				break;
			}
		}
		if (!need_promote)
			return;
		verbatim_fb_quiesce_gpu_locked(vgpu);
	}

	mutex_lock(&verbatim_gddr6_lock);
	if (verbatim_gddr6_vgpu_ensure_l2b(vgpu, fb_size)) {
		mutex_unlock(&verbatim_gddr6_lock);
		return;
	}
	blk = vgpu->gddr6_blk;
	blk_count = vgpu->gddr6_blk_count;

	for (s = 0; s < 512u; s++) {
		u64 e = eff_pte[s];
		u64 g_pa;
		u32 b;

		if (!(e & 1ULL) || ((e >> 1) & 3u) != 0u)
			goto flush_run;
		g_pa = ((e >> 8) & 0x01ffffffULL) << 12;
		if (g_pa < min_off || g_pa + GSP_GDDR6_BLK_SIZE > max_off)
			goto flush_run;
		b = (u32)(g_pa >> GSP_GDDR6_BLK_SHIFT);
		if (b >= blk_count)
			goto flush_run;
		if (blk[b] != GDDR6_BLK_SYSMEM)
			goto flush_run;

		if (!run_cnt) {
			run_b = b;
			run_cnt = 1u;
		} else if (b == run_b + run_cnt - 1u) {
			/* Same 64 KiB block (next 4 KiB page inside it). */
			continue;
		} else if (b == run_b + run_cnt && run_cnt < 32u) {
			run_cnt++;
		} else {
			goto flush_and_start;
		}
		continue;

flush_and_start:
		{
			u64 roff = (u64)run_b << GSP_GDDR6_BLK_SHIFT;
			u32 rlen = run_cnt << GSP_GDDR6_BLK_SHIFT;
			u32 k;

			if (!gsp_phys_gddr6_copy_to_fb(
					vgpu->gddr6_slice_off,
					vgpu->gddr6_slice_bytes,
					roff, (u8 *)vgpu->bars[1].vaddr + roff,
					rlen)) {
				for (k = 0; k < run_cnt; k++)
					WRITE_ONCE(blk[run_b + k],
						   GDDR6_BLK_GDDR6);
				atomic_add((int)run_cnt,
					   &vgpu->gddr6_active_blks);
				atomic64_add(run_cnt, &verbatim_gddr6_promotes);
				promoted += run_cnt;
			}
			run_b = b;
			run_cnt = 1u;
			continue;
		}

flush_run:
		if (run_cnt) {
			u64 roff = (u64)run_b << GSP_GDDR6_BLK_SHIFT;
			u32 rlen = run_cnt << GSP_GDDR6_BLK_SHIFT;
			u32 k;

			if (!gsp_phys_gddr6_copy_to_fb(
					vgpu->gddr6_slice_off,
					vgpu->gddr6_slice_bytes,
					roff, (u8 *)vgpu->bars[1].vaddr + roff,
					rlen)) {
				for (k = 0; k < run_cnt; k++)
					WRITE_ONCE(blk[run_b + k],
						   GDDR6_BLK_GDDR6);
				atomic_add((int)run_cnt,
					   &vgpu->gddr6_active_blks);
				atomic64_add(run_cnt, &verbatim_gddr6_promotes);
				promoted += run_cnt;
			}
			run_cnt = 0;
		}
	}

	if (run_cnt) {
		u64 roff = (u64)run_b << GSP_GDDR6_BLK_SHIFT;
		u32 rlen = run_cnt << GSP_GDDR6_BLK_SHIFT;
		u32 k;

		if (!gsp_phys_gddr6_copy_to_fb(
				vgpu->gddr6_slice_off,
				vgpu->gddr6_slice_bytes,
				roff, (u8 *)vgpu->bars[1].vaddr + roff, rlen)) {
			for (k = 0; k < run_cnt; k++)
				WRITE_ONCE(blk[run_b + k], GDDR6_BLK_GDDR6);
			atomic_add((int)run_cnt, &vgpu->gddr6_active_blks);
			atomic64_add(run_cnt, &verbatim_gddr6_promotes);
			promoted += run_cnt;
		}
	}
	if (promoted) {
		/* Publish preceding stores before advancing shared index/flag */
		smp_wmb();
		atomic64_inc(&vgpu->gddr6_state_gen);
		gsp_phys_verbatim_note_pte_dirty();
	}
	mutex_unlock(&verbatim_gddr6_lock);
}

bool gsp_phys_verbatim_fb_needs_sysmem_epoch(struct nv_vgpu_device *vgpu,
					     u64 fb_off, size_t len,
					     bool pin_bar1, u64 bar1_epoch)
{
	u64 min_off;
	u8 *blk;
	u64 *epoch;
	u32 blk_count, b0, b1, b;

	if (!vgpu || !len || !gsp_phys_gddr6_enabled())
		return false;
	min_off = gsp_phys_gddr6_min_off();
	if (fb_off + len < fb_off || fb_off + len <= min_off)
		return false;
	if (!pin_bar1 && !atomic_read(&vgpu->gddr6_active_blks))
		return false;

	blk = READ_ONCE(vgpu->gddr6_blk);
	epoch = READ_ONCE(vgpu->gddr6_bar1_epoch);
	blk_count = READ_ONCE(vgpu->gddr6_blk_count);
	if (!blk || !epoch || !blk_count)
		return pin_bar1;

	b0 = (u32)(max_t(u64, fb_off, min_off) >> GSP_GDDR6_BLK_SHIFT);
	b1 = (u32)((fb_off + len - 1ULL) >> GSP_GDDR6_BLK_SHIFT);
	if (b0 >= blk_count)
		return false;
	if (b1 >= blk_count)
		b1 = blk_count - 1u;

	for (b = b0; b <= b1; b++) {
		u8 st = READ_ONCE(blk[b]);

		if (st == GDDR6_BLK_GDDR6)
			return true;
		if (pin_bar1) {
			if (st == GDDR6_BLK_SYSMEM)
				return true;
			if (st == GDDR6_BLK_BAR1_PIN &&
			    READ_ONCE(epoch[b]) < bar1_epoch)
				return true;
		}
	}
	return false;
}

bool gsp_phys_verbatim_fb_needs_sysmem(struct nv_vgpu_device *vgpu, u64 fb_off,
				       size_t len, bool pin_bar1)
{
	return gsp_phys_verbatim_fb_needs_sysmem_epoch(vgpu, fb_off, len,
						       pin_bar1, 0);
}

void gsp_phys_verbatim_fb_require_sysmem_epoch(struct nv_vgpu_device *vgpu,
					       u64 fb_off, size_t len,
					       bool pin_bar1, u64 bar1_epoch)
{
	if (!gsp_phys_verbatim_fb_needs_sysmem_epoch(vgpu, fb_off, len,
						     pin_bar1, bar1_epoch))
		return;
	mutex_lock(&verbatim_lock);
	verbatim_fb_ensure_sysmem_locked(vgpu, fb_off, len,
					 pin_bar1 ? GDDR6_BLK_BAR1_PIN :
						    GDDR6_BLK_SYSMEM,
					 bar1_epoch, NULL);
	mutex_unlock(&verbatim_lock);
}

void gsp_phys_verbatim_fb_require_sysmem(struct nv_vgpu_device *vgpu,
					 u64 fb_off, size_t len, bool pin_bar1)
{
	gsp_phys_verbatim_fb_require_sysmem_epoch(vgpu, fb_off, len,
						  pin_bar1, 0);
}

#ifdef CONFIG_VFIO_VGSP_EXP_HOST_VIDEO
void gsp_phys_verbatim_fb_ensure_state(struct nv_vgpu_device *vgpu)
{
	u64 fb_size;

	if (!vgpu || !gsp_phys_gddr6_enabled())
		return;
	fb_size = nv_vgpu_fb_emul_size(vgpu);
	if (!fb_size)
		return;
	mutex_lock(&verbatim_gddr6_lock);
	(void)verbatim_gddr6_vgpu_ensure_l2b(vgpu, fb_size);
	mutex_unlock(&verbatim_gddr6_lock);
}

void gsp_phys_verbatim_fb_pin_bar1_atomic(struct nv_vgpu_device *vgpu,
					  u64 fb_off, size_t len)
{
	u64 min_off, ep;
	u8 *blk;
	u64 *epoch;
	u32 blk_count, b0, b1, b;

	if (!vgpu || !len || !gsp_phys_gddr6_enabled())
		return;
	min_off = gsp_phys_gddr6_min_off();
	if (fb_off + len < fb_off || fb_off + len <= min_off)
		return;

	blk = READ_ONCE(vgpu->gddr6_blk);
	epoch = READ_ONCE(vgpu->gddr6_bar1_epoch);
	blk_count = READ_ONCE(vgpu->gddr6_blk_count);
	if (!blk || !epoch || !blk_count)
		return;

	b0 = (u32)(max_t(u64, fb_off, min_off) >> GSP_GDDR6_BLK_SHIFT);
	b1 = (u32)((fb_off + len - 1ULL) >> GSP_GDDR6_BLK_SHIFT);
	if (b0 >= blk_count)
		return;
	if (b1 >= blk_count)
		b1 = blk_count - 1u;

	ep = (u64)atomic64_read(&vgpu->bar1_invals);
	for (b = b0; b <= b1; b++) {
		if (READ_ONCE(blk[b]) == GDDR6_BLK_SYSMEM)
			(void)cmpxchg(&blk[b], GDDR6_BLK_SYSMEM,
				      GDDR6_BLK_BAR1_PIN);
		if (READ_ONCE(blk[b]) == GDDR6_BLK_BAR1_PIN &&
		    READ_ONCE(epoch[b]) < ep)
			WRITE_ONCE(epoch[b], ep);
	}
}
#endif

bool gsp_phys_verbatim_fb_zero_if_gddr6(struct nv_vgpu_device *vgpu,
					u64 fb_off, size_t len)
{
	u64 min_off;
	u8 *blk;
	u32 blk_count, b0, b1, b;
	bool handled = false;

	if (!vgpu || !len || !gsp_phys_gddr6_enabled() ||
	    !atomic_read(&vgpu->gddr6_active_blks))
		return false;
	min_off = gsp_phys_gddr6_min_off();
	if (fb_off < min_off || fb_off + len < fb_off ||
	    fb_off + len > nv_vgpu_fb_emul_size(vgpu))
		return false;

	blk = READ_ONCE(vgpu->gddr6_blk);
	blk_count = READ_ONCE(vgpu->gddr6_blk_count);
	if (!blk || !blk_count)
		return false;

	b0 = (u32)(fb_off >> GSP_GDDR6_BLK_SHIFT);
	b1 = (u32)((fb_off + len - 1ULL) >> GSP_GDDR6_BLK_SHIFT);
	if (b1 >= blk_count)
		return false;
	for (b = b0; b <= b1; b++) {
		if (READ_ONCE(blk[b]) != GDDR6_BLK_GDDR6)
			return false;
	}

	mutex_lock(&verbatim_lock);
	mutex_lock(&verbatim_gddr6_lock);
	blk = vgpu->gddr6_blk;
	if (!blk || !vgpu->gddr6_slice_valid || b1 >= vgpu->gddr6_blk_count)
		goto out_unlock;
	for (b = b0; b <= b1; b++) {
		if (blk[b] != GDDR6_BLK_GDDR6)
			goto out_unlock;
	}
	verbatim_fb_quiesce_gpu_locked(vgpu);
	if (!gsp_phys_gddr6_zero_fb(vgpu->gddr6_slice_off,
				    vgpu->gddr6_slice_bytes, fb_off,
				    (u32)len)) {
		atomic64_inc(&verbatim_gddr6_zero_fast);
		handled = true;
	}
out_unlock:
	mutex_unlock(&verbatim_gddr6_lock);
	mutex_unlock(&verbatim_lock);
	return handled;
}

bool gsp_phys_verbatim_fb_has_bar1_pins(const struct nv_vgpu_device *vgpu)
{
	const u8 *blk;
	u32 cnt, b;

	if (!vgpu || !gsp_phys_gddr6_enabled())
		return false;
	blk = READ_ONCE(vgpu->gddr6_blk);
	cnt = READ_ONCE(vgpu->gddr6_blk_count);
	if (!blk || !cnt)
		return false;
	for (b = 0; b < cnt; b++) {
		if (READ_ONCE(blk[b]) == GDDR6_BLK_BAR1_PIN)
			return true;
	}
	return false;
}

void gsp_phys_verbatim_fb_unpin_bar1_before(struct nv_vgpu_device *vgpu,
					    u64 epoch)
{
	u32 b;

	if (!vgpu || !gsp_phys_gddr6_enabled())
		return;
	mutex_lock(&verbatim_gddr6_lock);
	if (vgpu->gddr6_blk && vgpu->gddr6_bar1_epoch) {
		for (b = 0; b < vgpu->gddr6_blk_count; b++) {
			if (vgpu->gddr6_blk[b] == GDDR6_BLK_BAR1_PIN &&
			    vgpu->gddr6_bar1_epoch[b] < epoch)
				WRITE_ONCE(vgpu->gddr6_blk[b],
					   GDDR6_BLK_SYSMEM);
		}
	}
	mutex_unlock(&verbatim_gddr6_lock);
}

static int verbatim_pt_cache_read_locked(struct gsp_verbatim_vas *vas,
					 u64 pa, void *buf, size_t len);

static int verbatim_guest_read_locked(struct nv_vgpu_device *vgpu,
				      struct gsp_verbatim_vas *locked_vas,
				      u64 pa, u32 ap, void *buf, size_t len,
				      bool pin_pt)
{
	if (locked_vas && vgpu && (vgpu->is_gb10b || vgpu->is_wddm_guest) &&
	    ap == GSP_VERBATIM_AP_SYS && pin_pt &&
	    !verbatim_pt_cache_read_locked(locked_vas, pa, buf, len))
		return 0;

	if (ap == GSP_VERBATIM_AP_FB) {
		u64 min_off = gsp_phys_gddr6_min_off();

		if (gsp_phys_gddr6_enabled() && pa + len > min_off) {
			u8 *blk = READ_ONCE(vgpu->gddr6_blk);
			u32 blk_count = READ_ONCE(vgpu->gddr6_blk_count);
			u32 b0 = (u32)(max_t(u64, pa, min_off) >> GSP_GDDR6_BLK_SHIFT);
			u32 b1 = (u32)((pa + len - 1ULL) >> GSP_GDDR6_BLK_SHIFT);
			u32 b;
			bool need = false;

			if (!blk || !blk_count) {
				need = pin_pt;
			} else if (b0 < blk_count) {
				if (b1 >= blk_count)
					b1 = blk_count - 1u;
				for (b = b0; b <= b1; b++) {
					u8 st = READ_ONCE(blk[b]);

					if (st == GDDR6_BLK_GDDR6 ||
					    (pin_pt && st != GDDR6_BLK_PT_PIN)) {
						need = true;
						break;
					}
				}
			}
			if (need)
				verbatim_fb_ensure_sysmem_locked(
					vgpu, pa, len,
					pin_pt ? GDDR6_BLK_PT_PIN :
						 GDDR6_BLK_SYSMEM,
					0, locked_vas);
		}
	}
	return gsp_sema_service_guest_read(vgpu, pa, ap, buf, len);
}

/*
 * ============================================================
 * Leaf-Locked Exemption & Page-Ownership Helpers (L6)
 * ============================================================
 */

static inline u32 verbatim_page_hash_key(struct nv_vgpu_device *vgpu,
					 u64 page_base, u32 ap)
{
	u64 k = (u64)(uintptr_t)vgpu ^ (page_base >> 12) ^ ((u64)ap << 40);

	return hash_64(k, GSP_VERBATIM_GPA_HASH_BITS);
}

static inline u64 verbatim_page_own_mask(const struct nv_vgpu_device *vgpu)
{
	return (vgpu && vgpu->is_gb10b) ? ~((2ULL << 20) - 1) : ~0xfffULL;
}

static void verbatim_page_own_add(struct nv_vgpu_device *vgpu,
				  u64 page_base, u32 ap)
{
	struct gsp_verbatim_page_node *cand, *cur;
	u32 bkt;
	unsigned long flags;

	if (!vgpu || !ap)
		return;
	page_base &= verbatim_page_own_mask(vgpu);
	bkt = verbatim_page_hash_key(vgpu, page_base, ap);

	/* Fast path: increment existing bucket entry without kzalloc/kfree. */
	spin_lock_irqsave(&verbatim_gpa_lock, flags);
	hlist_for_each_entry(cur, &verbatim_page_ht[bkt], node) {
		if (cur->vgpu == vgpu && cur->page_base == page_base &&
		    cur->ap == ap) {
			cur->refcnt++;
			spin_unlock_irqrestore(&verbatim_gpa_lock, flags);
			return;
		}
	}
	spin_unlock_irqrestore(&verbatim_gpa_lock, flags);

	cand = kzalloc(sizeof(*cand), GFP_KERNEL);
	spin_lock_irqsave(&verbatim_gpa_lock, flags);
	hlist_for_each_entry(cur, &verbatim_page_ht[bkt], node) {
		if (cur->vgpu == vgpu && cur->page_base == page_base &&
		    cur->ap == ap) {
			cur->refcnt++;
			spin_unlock_irqrestore(&verbatim_gpa_lock, flags);
			kfree(cand);
			return;
		}
	}
	if (cand) {
		cand->vgpu = vgpu;
		cand->page_base = page_base;
		cand->ap = ap;
		cand->refcnt = 1u;
		hlist_add_head(&cand->node, &verbatim_page_ht[bkt]);
	}
	spin_unlock_irqrestore(&verbatim_gpa_lock, flags);
}

static void verbatim_page_own_del(struct nv_vgpu_device *vgpu,
				  u64 page_base, u32 ap)
{
	struct gsp_verbatim_page_node *cur, *free_me = NULL;
	u32 bkt;
	unsigned long flags;

	if (!vgpu || !ap)
		return;
	page_base &= verbatim_page_own_mask(vgpu);
	bkt = verbatim_page_hash_key(vgpu, page_base, ap);

	spin_lock_irqsave(&verbatim_gpa_lock, flags);
	hlist_for_each_entry(cur, &verbatim_page_ht[bkt], node) {
		if (cur->vgpu == vgpu && cur->page_base == page_base &&
		    cur->ap == ap) {
			if (--cur->refcnt == 0) {
				hlist_del(&cur->node);
				free_me = cur;
			}
			break;
		}
	}
	spin_unlock_irqrestore(&verbatim_gpa_lock, flags);
	kfree(free_me);
}

static void verbatim_page_own_purge_vgpu(struct nv_vgpu_device *vgpu)
{
	struct gsp_verbatim_page_node *cur;
	struct hlist_node *tmp;
	unsigned long flags;
	u32 bkt, purged = 0;

	spin_lock_irqsave(&verbatim_gpa_lock, flags);
	hash_for_each_safe(verbatim_page_ht, bkt, tmp, cur, node) {
		if (!vgpu || cur->vgpu == vgpu) {
			hlist_del(&cur->node);
			kfree(cur);
			purged++;
		}
	}
	spin_unlock_irqrestore(&verbatim_gpa_lock, flags);
	if (purged)
		pr_warn("vgsp-verbatim: purged %u stray page-ownership entries on cleanup\n",
			purged);
}

static void verbatim_cand_exempt_set(u32 idx, struct nv_vgpu_device *vgpu,
				     u32 h_client, u32 h_channel)
{
	unsigned long flags;
	bool was_active;

	if (idx >= GSP_VERBATIM_MAX_CANDS)
		return;
	spin_lock_irqsave(&verbatim_exempt_lock, flags);
	was_active = verbatim_cand_exempt[idx].active;
	verbatim_cand_exempt[idx].vgpu = vgpu;
	verbatim_cand_exempt[idx].h_client = h_client;
	verbatim_cand_exempt[idx].h_channel = h_channel;
	verbatim_cand_exempt[idx].active = true;
	if (!was_active)
		atomic_inc(&verbatim_exempt_refs);
	spin_unlock_irqrestore(&verbatim_exempt_lock, flags);
}

static void verbatim_cand_exempt_clear(u32 idx)
{
	unsigned long flags;
	bool was_active;

	if (idx >= GSP_VERBATIM_MAX_CANDS)
		return;
	spin_lock_irqsave(&verbatim_exempt_lock, flags);
	was_active = verbatim_cand_exempt[idx].active;
	memset(&verbatim_cand_exempt[idx], 0,
	       sizeof(verbatim_cand_exempt[idx]));
	if (was_active)
		atomic_dec(&verbatim_exempt_refs);
	spin_unlock_irqrestore(&verbatim_exempt_lock, flags);
}

static void verbatim_exempt_promote(u32 cand_idx, u32 slot,
				    struct nv_vgpu_device *vgpu,
				    u32 h_client, u32 h_channel)
{
	unsigned long flags;
	bool lane_was_active, cand_was_active;

	if (slot >= GSP_VERBATIM_MAX_LANES)
		return;
	spin_lock_irqsave(&verbatim_exempt_lock, flags);
	lane_was_active = verbatim_exempt[slot].active;
	verbatim_exempt[slot].vgpu = vgpu;
	verbatim_exempt[slot].h_client = h_client;
	verbatim_exempt[slot].h_channel = h_channel;
	verbatim_exempt[slot].active = true;
	if (!lane_was_active) {
		atomic_inc(&verbatim_active_lanes);
		atomic_inc(&verbatim_exempt_refs);
	}
	if (cand_idx < GSP_VERBATIM_MAX_CANDS) {
		cand_was_active = verbatim_cand_exempt[cand_idx].active;
		memset(&verbatim_cand_exempt[cand_idx], 0,
		       sizeof(verbatim_cand_exempt[cand_idx]));
		if (cand_was_active)
			atomic_dec(&verbatim_exempt_refs);
	}
	spin_unlock_irqrestore(&verbatim_exempt_lock, flags);
}

static void verbatim_exempt_clear(u32 slot)
{
	unsigned long flags;
	bool was_active;

	if (slot >= GSP_VERBATIM_MAX_LANES)
		return;
	spin_lock_irqsave(&verbatim_exempt_lock, flags);
	was_active = verbatim_exempt[slot].active;
	memset(&verbatim_exempt[slot], 0, sizeof(verbatim_exempt[slot]));
	if (was_active) {
		atomic_dec(&verbatim_active_lanes);
		atomic_dec(&verbatim_exempt_refs);
	}
	spin_unlock_irqrestore(&verbatim_exempt_lock, flags);
}

bool gsp_phys_verbatim_active(void)
{
	return atomic_read(&verbatim_active_lanes) > 0;
}

bool gsp_phys_verbatim_has_inflight(struct nv_vgpu_device *vgpu)
{
	u32 i;

	if (!atomic_read(&verbatim_active_lanes))
		return false;

	for (i = 0; i < GSP_VERBATIM_MAX_LANES; i++) {
		const struct gsp_verbatim_lane *lane = &verbatim_lanes[i];

		if (READ_ONCE(lane->state) != VERBATIM_LANE_READY)
			continue;
		if (vgpu && READ_ONCE(lane->vgpu) != vgpu)
			continue;
		if (READ_ONCE(lane->inflight) ||
		    (READ_ONCE(lane->burst_active) &&
		     !READ_ONCE(lane->tail_deferred)))
			return true;
	}
	return false;
}

static bool verbatim_any_inflight_locked(struct nv_vgpu_device *vgpu)
{
	u32 i;

	for (i = 0; i < GSP_VERBATIM_MAX_LANES; i++) {
		const struct gsp_verbatim_lane *l = &verbatim_lanes[i];

		if (l->state != VERBATIM_LANE_READY)
			continue;
		if (vgpu && l->vgpu != vgpu)
			continue;
		if (l->inflight || (l->burst_active && !l->tail_deferred))
			return true;
	}
	return false;
}

bool gsp_phys_verbatim_busy_ms(struct nv_vgpu_device *vgpu, u32 window_ms)
{
	u64 now_ns = 0;
	u64 win_ns = (u64)window_ms * 1000000ULL;
	u32 i;

	if (!atomic_read(&verbatim_active_lanes))
		return false;

	for (i = 0; i < GSP_VERBATIM_MAX_LANES; i++) {
		const struct gsp_verbatim_lane *lane = &verbatim_lanes[i];
		u64 last_ns;

		if (READ_ONCE(lane->state) != VERBATIM_LANE_READY)
			continue;
		if (vgpu && READ_ONCE(lane->vgpu) != vgpu)
			continue;
		if (READ_ONCE(lane->inflight) ||
		    (READ_ONCE(lane->burst_active) &&
		     !READ_ONCE(lane->tail_deferred)))
			return true;
		last_ns = READ_ONCE(lane->last_activity_ns);
		if (!last_ns || !win_ns)
			continue;
		if (!now_ns)
			now_ns = ktime_get_ns();
		if (now_ns >= last_ns && (now_ns - last_ns) < win_ns)
			return true;
	}
	return false;
}

bool gsp_phys_verbatim_busy(struct nv_vgpu_device *vgpu)
{
	return gsp_phys_verbatim_busy_ms(vgpu, 100u);
}

bool gsp_phys_verbatim_chan_exempt(struct nv_vgpu_device *vgpu,
				   u32 h_client, u32 h_object)
{
	unsigned long flags;
	u32 i;
	bool hit = false;

	if (!atomic_read(&verbatim_exempt_refs) || !vgpu || !h_object)
		return false;

	spin_lock_irqsave(&verbatim_exempt_lock, flags);
	for (i = 0; i < GSP_VERBATIM_MAX_LANES; i++) {
		const struct gsp_verbatim_exempt_ent *e = &verbatim_exempt[i];

		if (!e->active || e->vgpu != vgpu || e->h_channel != h_object)
			continue;
		if (h_client && e->h_client != h_client)
			continue;
		hit = true;
		break;
	}
	for (i = 0; !hit && i < GSP_VERBATIM_MAX_CANDS; i++) {
		const struct gsp_verbatim_exempt_ent *e =
			&verbatim_cand_exempt[i];

		if (!e->active || e->vgpu != vgpu || e->h_channel != h_object)
			continue;
		if (h_client && e->h_client != h_client)
			continue;
		hit = true;
		break;
	}
	spin_unlock_irqrestore(&verbatim_exempt_lock, flags);
	return hit;
}

bool gsp_phys_verbatim_page_owned(struct nv_vgpu_device *vgpu, u64 pa, u32 ap)
{
	struct gsp_verbatim_page_node *cur;
	u64 page_base;
	u32 bkt;
	unsigned long flags;
	bool hit = false;

	if (!atomic_read(&verbatim_active_lanes) || !vgpu ||
	    (ap != GSP_VERBATIM_AP_SYS && ap != GSP_VERBATIM_AP_FB))
		return false;

	page_base = pa & verbatim_page_own_mask(vgpu);
	bkt = verbatim_page_hash_key(vgpu, page_base, ap);

	spin_lock_irqsave(&verbatim_gpa_lock, flags);
	hlist_for_each_entry(cur, &verbatim_page_ht[bkt], node) {
		if (cur->vgpu == vgpu && cur->page_base == page_base &&
		    cur->ap == ap) {
			hit = true;
			break;
		}
	}
	spin_unlock_irqrestore(&verbatim_gpa_lock, flags);
	return hit;
}

bool gsp_phys_verbatim_gpa_owned(struct nv_vgpu_device *vgpu, u64 gpa)
{
	return gsp_phys_verbatim_page_owned(vgpu, gpa, GSP_VERBATIM_AP_SYS);
}

static bool verbatim_page_own_range_any_ap(struct nv_vgpu_device *vgpu,
					   u64 iova, u64 end, u32 ap)
{
	unsigned long flags;
	u64 mask = verbatim_page_own_mask(vgpu);
	u64 step = (vgpu && vgpu->is_gb10b) ? (2ULL << 20) : PAGE_SIZE;
	u64 p;
	bool hit = false;

	if (!vgpu || end <= iova)
		return false;

	spin_lock_irqsave(&verbatim_gpa_lock, flags);
	for (p = iova & mask; p < end; p += step) {
		struct gsp_verbatim_page_node *cur;
		u32 bkt = verbatim_page_hash_key(vgpu, p, ap);

		hlist_for_each_entry(cur, &verbatim_page_ht[bkt], node) {
			if (cur->vgpu == vgpu && cur->page_base == p &&
			    cur->ap == ap) {
				hit = true;
				goto out_unlock;
			}
		}
		if (p + step < p)
			break;
	}
out_unlock:
	spin_unlock_irqrestore(&verbatim_gpa_lock, flags);
	return hit;
}

static DEFINE_MUTEX(verbatim_thread_lock);
static DECLARE_RWSEM(verbatim_vgpu_rwsem);
static struct task_struct *verbatim_kthread;
static DECLARE_WAIT_QUEUE_HEAD(verbatim_wq);
static atomic_t verbatim_kthread_stop = ATOMIC_INIT(0);
static atomic_t verbatim_kthread_live = ATOMIC_INIT(0);

static void verbatim_thread_ensure(void);
static void verbatim_thread_stop(void);

bool gsp_phys_verbatim_thread_running(void)
{
	return atomic_read(&verbatim_kthread_live) != 0;
}

void gsp_phys_verbatim_doorbell_note(struct nv_vgpu_device *vgpu, u32 token)
{
	if (!atomic_read(&verbatim_active_lanes))
		return;
	atomic64_inc(&verbatim_doorbell_pokes);
	if (atomic_read(&verbatim_kthread_live))
		wake_up_interruptible(&verbatim_wq);
}

void gsp_phys_verbatim_note_pte_dirty(void)
{
	/*
	 * Order guest PTE stores (e.g. UVM CE svc_write / svc_fill on
	 * gsp-sema-svc) strictly before publishing the new generation and
	 * dirty timestamp so the concurrent gsp-verbatim kthread cannot
	 * observe the bumped gen while reading stale pre-write guest bytes.
	 */
	WRITE_ONCE(verbatim_pte_dirty_ns, ktime_get_ns());
	/* Publish preceding stores before advancing shared index/flag */
	smp_wmb();
	atomic64_inc(&verbatim_pte_gen);
}

/*
 * ============================================================
 * Guest GMMU v2 Decode & Single-VA Walk (Authoritative per-VAS)
 * ============================================================
 */

static inline int verbatim_pde_ap(u64 e)
{
	u32 ap = (u32)((e >> 1) & 3u);

	if (ap == 1u)
		return (int)GSP_VERBATIM_AP_FB;
	if (ap == 2u || ap == 3u)
		return (int)GSP_VERBATIM_AP_SYS;
	return -ENODEV;
}

/*
 * VRAM physical offset 0x0 is a valid page (Windows WDDM VidMm places its
 * first VRAM page-table allocation at FB offset 0x0). Only SYSMEM PA 0 is
 * treated as NULL.
 */
static inline bool verbatim_pa_valid(u64 pa, int ap)
{
	return pa != 0ULL || ap == (int)GSP_VERBATIM_AP_FB;
}

static inline int verbatim_pte_ap(u64 e)
{
	u32 ap = (u32)((e >> 1) & 3u);

	if (ap == 0u)
		return (int)GSP_VERBATIM_AP_FB;
	if (ap == 2u || ap == 3u)
		return (int)GSP_VERBATIM_AP_SYS;
	return -ENODEV; /* PEER (1) */
}

static inline u64 verbatim_entry_addr_ex(u64 e, bool vidmem, bool is_v3)
{
	if (is_v3)
		return vidmem ? (e & 0x000000fffffff000ULL) :
				(e & 0x000ffffffffff000ULL);
	if (vidmem)
		return ((e >> 8) & 0x01ffffffULL) << 12;
	return ((e >> 8) & 0x3fffffffffffULL) << 12;
}

static inline u64 verbatim_entry_addr(u64 e, bool vidmem)
{
	return verbatim_entry_addr_ex(e, vidmem, false);
}

static inline u64 verbatim_dual_pde_big_addr_ex(u64 e, bool vidmem,
						bool is_v3)
{
	if (is_v3)
		return vidmem ? (e & 0x000000ffffffff00ULL) :
				(e & 0x000fffffffffff00ULL);
	if (vidmem)
		return ((e >> 4) & 0x1fffffffULL) << 8;
	return ((e >> 4) & 0x3ffffffffffffULL) << 8;
}

static inline u64 verbatim_dual_pde_big_addr(u64 e, bool vidmem)
{
	return verbatim_dual_pde_big_addr_ex(e, vidmem, false);
}

static inline bool verbatim_pte_is_sparse(u64 pte, bool is_v3)
{
	if (pte & 1ULL)
		return false;
	if (is_v3)
		/*
		 * Blackwell/Hopper GMMU v3 (gh100/dev_mmu.h):
		 *   PCF=1 (0x08) = SPARSE
		 *   PCF=3 (0x18) = NO_VALID_4KB_PAGE (must fall through to 64K/2M!)
		 * Testing bit 3 alone mistakes 0x18 for SPARSE and black-holes
		 * every 64 KiB big page in mixed 4K+64K windows.
		 */
		return ((pte >> 3) & 0x1fu) == 1u;
	return !!(pte & 0x8ULL);
}

static inline bool verbatim_pte_is_sked_reflected(u64 pte, bool is_v3)
{
	if (!(pte & 1ULL))
		return false;
	/*
	 * NV_MMU_PTE_KIND_SMSKED_MESSAGE (0x0f): SKED reflected work-creation
	 * doorbell PTE (UVM_MAP_DYNAMIC_PARALLELISM_REGION / CUDA graph
	 * forkJoinScheduler, conditionalScheduler, deviceGraphScheduler, CDP).
	 * Not backed by RAM/VRAM (PA == 0): hardware MMU routes SM atomic REDG
	 * writes directly to SKED to launch dependent QMDs.
	 *   - GMMU v3 (Hopper/Blackwell): KIND [11:8] == 0x0f (e.g. 0x0f0f)
	 *   - GMMU v2 (Turing/Ampere):    KIND [63:56] == 0x0f (e.g. 0x0f00000000000001)
	 */
	if (is_v3)
		return ((pte >> 8) & 0xfULL) == 0xfULL;
	return ((pte >> 56) & 0xffULL) == 0x0fULL;
}

static inline u64 verbatim_synth_4k_pte_ex(u64 big_pte, u32 sub_page_idx,
					   bool is_v3)
{
	u32 ap = (u32)((big_pte >> 1) & 3u);
	bool vid = (ap == 0u);
	u64 base, pa;

	if (verbatim_pte_is_sked_reflected(big_pte, is_v3))
		return big_pte;

	base = verbatim_entry_addr_ex(big_pte, vid, is_v3);
	pa = base + (u64)sub_page_idx * 4096ULL;

	if (is_v3)
		return (big_pte & 0x0000000000000fffULL) |
		       (pa & (vid ? 0x000000fffffff000ULL :
				    0x000ffffffffff000ULL));
	return (big_pte & 0xff0000000000007fULL) |
	       (((pa >> 12) & (vid ? 0x01ffffffULL : 0x3fffffffffffULL)) << 8);
}

static inline u64 verbatim_synth_4k_pte(u64 big_pte, u32 sub_page_idx)
{
	return verbatim_synth_4k_pte_ex(big_pte, sub_page_idx, false);
}

static atomic_t verbatim_gb10b_pinned_pages = ATOMIC_INIT(0);

static int verbatim_gb10b_pin_and_map(struct nv_vgpu_device *vgpu,
				      u64 guest_iova, dma_addr_t *dma_out,
				      struct page **pg_out)
{
	struct device *dma_dev = gsp_phys_hw_dma_dev();
	struct page *pg = NULL;
	dma_addr_t dma;
	u64 iova = guest_iova & PAGE_MASK;
	int n;

	if (!vgpu || !dma_dev || !iova)
		return -EINVAL;
	if (vgsp_is_host_client(vgpu)) {
		u64 hpa = 0;

		n = vgsp_host_iova_to_hpa(iova, &hpa, &pg);
		if (n || !pg)
			return n ? n : -EFAULT;
		dma = dma_map_page(dma_dev, pg, 0, PAGE_SIZE, DMA_BIDIRECTIONAL);
		if (dma_mapping_error(dma_dev, dma)) {
			put_page(pg);
			return -ENOMEM;
		}
		atomic_inc(&verbatim_gb10b_pinned_pages);
		*dma_out = dma;
		*pg_out = pg;
		return 0;
	}
	n = vfio_pin_pages(&vgpu->vfio_dev, (dma_addr_t)iova, 1,
			   IOMMU_READ | IOMMU_WRITE, &pg);
	if (n != 1 || !pg)
		return (n < 0) ? n : -EFAULT;
	dma = dma_map_page(dma_dev, pg, 0, PAGE_SIZE, DMA_BIDIRECTIONAL);
	if (dma_mapping_error(dma_dev, dma)) {
		vfio_unpin_pages(&vgpu->vfio_dev, (dma_addr_t)iova, 1);
		return -ENOMEM;
	}
	atomic_inc(&verbatim_gb10b_pinned_pages);
	*dma_out = dma;
	*pg_out = pg;
	return 0;
}

static void verbatim_gb10b_unmap_and_unpin(struct nv_vgpu_device *vgpu,
					   u64 guest_iova, dma_addr_t dma,
					   struct page *pg)
{
	struct device *dma_dev = gsp_phys_hw_dma_dev();

	if (dma_dev && dma)
		dma_unmap_page(dma_dev, dma, PAGE_SIZE, DMA_BIDIRECTIONAL);
	if (vgpu && vgsp_is_host_client(vgpu)) {
		if (pg) {
			put_page(pg);
			atomic_dec(&verbatim_gb10b_pinned_pages);
		}
	} else if (vgpu && guest_iova) {
		vfio_unpin_pages(&vgpu->vfio_dev,
				 (dma_addr_t)(guest_iova & PAGE_MASK), 1);
		atomic_dec(&verbatim_gb10b_pinned_pages);
	}
}

/*
 * Release a GB10B 2 MiB huge-leaf window's SMMUv3 sg_table and VFIO pins.
 * Caller MUST have already cleared the hardware PD0 slot + invalidated TLB
 * (or destroyed the host VAS).
 */
static struct page *verbatim_pt_cache_get_locked(struct gsp_verbatim_vas *vas,
						 u64 pa)
{
	u64 gpa_page = pa & PAGE_MASK;
	struct gsp_verbatim_pt_page *ent;
	struct page *pg = NULL;
	bool from_shmem = false;
	int n;

	if (!vas || !vas->vgpu || vgsp_is_host_client(vas->vgpu) ||
	    (!vas->vgpu->is_gb10b && !vas->vgpu->is_wddm_guest))
		return NULL;
	if (vas->vgpu->is_gb10b &&
	    (atomic_read(&vas->vgpu->vfio_closing) ||
	     atomic_read(&vas->vgpu->vfio_dev_open_count) <= 0))
		return NULL;
	if (vas->pt_cache_last_pg && vas->pt_cache_last_gpa == gpa_page)
		return vas->pt_cache_last_pg;

	hash_for_each_possible(vas->pt_cache_ht, ent, node,
			       gpa_page >> PAGE_SHIFT) {
		if (ent->gpa_page == gpa_page) {
			vas->pt_cache_last_gpa = gpa_page;
			vas->pt_cache_last_pg = ent->pg;
			return ent->pg;
		}
	}

	if (vas->vgpu->is_gb10b) {
		n = vfio_pin_pages(&vas->vgpu->vfio_dev, (dma_addr_t)gpa_page,
				   1, IOMMU_READ, &pg);
		if (n != 1 || !pg)
			return NULL;
	} else {
		u64 hpa = 0;

		/*
		 * Never call vfio_pin_pages() under verbatim_lock on Turing:
		 * BAR1 VMA fault handlers take verbatim_lock while holding
		 * mm->mmap_lock, so taking mm->mmap_lock inside vfio_pin_pages
		 * is an AB-BA deadlock. Pin directly via the shmem RAM file.
		 */
		if (gsp_phys_gpa_pin_vgpu_direct(vas->vgpu, gpa_page, &hpa,
						 &pg) ||
		    !pg)
			return NULL;
		from_shmem = true;
	}

	ent = kmalloc(sizeof(*ent), GFP_KERNEL);
	if (!ent) {
		if (from_shmem)
			put_page(pg);
		else
			vfio_unpin_pages(&vas->vgpu->vfio_dev,
					 (dma_addr_t)gpa_page, 1);
		return NULL;
	}
	ent->gpa_page = gpa_page;
	ent->pg = pg;
	ent->from_shmem = from_shmem;
	hash_add(vas->pt_cache_ht, &ent->node, gpa_page >> PAGE_SHIFT);
	vas->pt_cache_cnt++;
	if (!from_shmem) {
		atomic_inc(&verbatim_gb10b_pinned_pages);
		verbatim_page_own_add(vas->vgpu, gpa_page, GSP_VERBATIM_AP_PT);
	}
	vas->pt_cache_last_gpa = gpa_page;
	vas->pt_cache_last_pg = pg;
	return pg;
}

static int verbatim_pt_cache_read_locked(struct gsp_verbatim_vas *vas,
					 u64 pa, void *buf, size_t len)
{
	struct page *pg;
	void *kptr;

	if (!vas || !len || ((pa & ~PAGE_MASK) + len) > PAGE_SIZE)
		return -EINVAL;
	pg = verbatim_pt_cache_get_locked(vas, pa);
	if (!pg)
		return -ENOENT;
	kptr = kmap_local_page(pg);
	memcpy(buf, (const u8 *)kptr + (pa & ~PAGE_MASK), len);
	kunmap_local(kptr);
	return 0;
}

static int verbatim_pt_cache_cmp_locked(struct gsp_verbatim_vas *vas,
					u64 pa, const void *expected,
					size_t len)
{
	struct page *pg = NULL;
	void *kptr;
	int diff;

	if (!vas || !len || ((pa & ~PAGE_MASK) + len) > PAGE_SIZE)
		return -EINVAL;
	if (vas->vgpu && vgsp_is_host_client(vas->vgpu)) {
		u64 hpa = 0;

		if (vgsp_host_iova_to_hpa(pa, &hpa, &pg) || !pg)
			return -ENOENT;
		kptr = kmap_local_page(pg);
		diff = memcmp(expected, (const u8 *)kptr + (pa & ~PAGE_MASK),
			      len);
		kunmap_local(kptr);
		put_page(pg);
		return diff ? 1 : 0;
	}
	pg = verbatim_pt_cache_get_locked(vas, pa);
	if (!pg)
		return -ENOENT;
	kptr = kmap_local_page(pg);
	diff = memcmp(expected, (const u8 *)kptr + (pa & ~PAGE_MASK), len);
	kunmap_local(kptr);
	return diff ? 1 : 0;
}

static int verbatim_pt_fb_cmp_locked(struct gsp_verbatim_vas *vas,
				     u64 pa, const void *expected,
				     size_t len)
{
	struct nv_vgpu_device *vgpu;
	size_t fb_sz;
	u8 *base;

	if (!vas || !vas->vgpu || !len)
		return -EINVAL;
	vgpu = vas->vgpu;
	base = vgpu->bars[1].vaddr;
	fb_sz = nv_vgpu_fb_emul_size(vgpu);
	if (!base || pa + len > fb_sz)
		return -ENOENT;
	if (gsp_phys_gddr6_enabled()) {
		u64 min_off = gsp_phys_gddr6_min_off();

		if (pa + len > min_off) {
			u8 *blk = READ_ONCE(vgpu->gddr6_blk);
			u32 blk_cnt = READ_ONCE(vgpu->gddr6_blk_count);
			u32 b0 = (u32)(max_t(u64, pa, min_off) >> GSP_GDDR6_BLK_SHIFT);
			u32 b1 = (u32)((pa + len - 1ULL) >> GSP_GDDR6_BLK_SHIFT);
			u32 b;

			if (!blk || !blk_cnt || b1 >= blk_cnt)
				return -EAGAIN;
			for (b = b0; b <= b1; b++) {
				if (READ_ONCE(blk[b]) == GDDR6_BLK_GDDR6)
					return -EAGAIN;
			}
		}
	}
	return memcmp(expected, base + pa, len) ? 1 : 0;
}

static u32 verbatim_pt_cache_unmap_locked(struct gsp_verbatim_vas *vas,
					  u64 iova, u64 end)
{
	struct gsp_verbatim_pt_page *ent;
	struct hlist_node *tmp;
	u32 bkt, unpinned = 0;

	if (!vas || !vas->vgpu || !vas->pt_cache_cnt)
		return 0;

	/* Fast O(1) lookup for single-page unmaps (common virtio-iommu path). */
	if (end - iova <= PAGE_SIZE) {
		u64 gpa_page = iova & PAGE_MASK;

		hash_for_each_possible_safe(vas->pt_cache_ht, ent, tmp, node,
					    gpa_page >> PAGE_SHIFT) {
			if (ent->gpa_page != gpa_page)
				continue;
			if (vas->pt_cache_last_gpa == gpa_page) {
				vas->pt_cache_last_gpa = 0;
				vas->pt_cache_last_pg = NULL;
			}
			hash_del(&ent->node);
			vas->pt_cache_cnt--;
			if (ent->from_shmem) {
				put_page(ent->pg);
			} else {
				verbatim_page_own_del(vas->vgpu, gpa_page,
						      GSP_VERBATIM_AP_PT);
				vfio_unpin_pages(&vas->vgpu->vfio_dev,
						 (dma_addr_t)gpa_page, 1);
				atomic_dec(&verbatim_gb10b_pinned_pages);
			}
			kfree(ent);
			return 1u;
		}
		return 0u;
	}

	hash_for_each_safe(vas->pt_cache_ht, bkt, tmp, ent, node) {
		if (ent->gpa_page < iova || ent->gpa_page >= end)
			continue;
		if (vas->pt_cache_last_gpa == ent->gpa_page) {
			vas->pt_cache_last_gpa = 0;
			vas->pt_cache_last_pg = NULL;
		}
		hash_del(&ent->node);
		vas->pt_cache_cnt--;
		if (ent->from_shmem) {
			put_page(ent->pg);
		} else {
			verbatim_page_own_del(vas->vgpu, ent->gpa_page,
					      GSP_VERBATIM_AP_PT);
			vfio_unpin_pages(&vas->vgpu->vfio_dev,
					 (dma_addr_t)ent->gpa_page, 1);
			atomic_dec(&verbatim_gb10b_pinned_pages);
		}
		kfree(ent);
		unpinned++;
	}
	return unpinned;
}

static u32 verbatim_pt_cache_flush_locked(struct gsp_verbatim_vas *vas)
{
	return verbatim_pt_cache_unmap_locked(vas, 0, ~0ULL);
}

static u32 verbatim_gb10b_unmap_huge_sgt(struct nv_vgpu_device *vgpu,
					 struct gsp_verbatim_win *w)
{
	struct device *dma_dev = gsp_phys_hw_dma_dev();
	u32 s, unpinned = 0;

	if (!w->gb10b_huge)
		return 0;

	if (dma_dev && w->huge_sgt.sgl)
		dma_unmap_sgtable(dma_dev, &w->huge_sgt, DMA_BIDIRECTIONAL, 0);
	sg_free_table(&w->huge_sgt);
	memset(&w->huge_sgt, 0, sizeof(w->huge_sgt));

	for (s = 0; s < 512u; ) {
		u64 base_pa;
		u32 run = 1u;

		if (!w->pinned[s]) {
			s++;
			continue;
		}
		base_pa = w->pinned_pa[s] & PAGE_MASK;
		while (s + run < 512u && w->pinned[s + run] &&
		       (w->pinned_pa[s + run] & PAGE_MASK) ==
		       base_pa + ((u64)run << PAGE_SHIFT))
			run++;
		for (u32 k = 0; k < run; k++) {
			struct page *pg = w->pinned[s + k];

			if (w->pinned_ap[s + k])
				verbatim_page_own_del(vgpu, w->pinned_pa[s + k],
						      w->pinned_ap[s + k]);
			w->pinned[s + k] = NULL;
			w->pinned_dma[s + k] = 0;
			w->pinned_pa[s + k] = 0;
			w->pinned_ap[s + k] = 0;
			w->guest_pte[s + k] = 0;
			w->host_pte[s + k] = 0;
			if (vgpu && vgsp_is_host_client(vgpu) && pg)
				put_page(pg);
		}
		if (vgpu && vgsp_is_host_client(vgpu)) {
			atomic_sub((int)run, &verbatim_gb10b_pinned_pages);
		} else if (vgpu && base_pa) {
			vfio_unpin_pages(&vgpu->vfio_dev,
					 (dma_addr_t)base_pa, run);
			atomic_sub((int)run, &verbatim_gb10b_pinned_pages);
		}
		unpinned += run;
		s += run;
	}
	w->pinned_pa_min = 0;
	w->pinned_pa_max = 0;
	w->gb10b_huge = false;
	w->gb10b_batch_pinned = false;
	w->huge_dma = 0;
	w->huge_pte = 0;
	return unpinned;
}

static struct gsp_verbatim_pd0_snap *
verbatim_pd0_snap_find_locked(struct gsp_verbatim_vas *vas, u32 pd0_key)
{
	struct gsp_verbatim_pd0_snap *ps;

	hash_for_each_possible(vas->pd0_snap_ht, ps, node, pd0_key) {
		if (ps->pd0_key == pd0_key)
			return ps;
	}
	return NULL;
}

static void verbatim_pd0_snap_inval_locked(struct gsp_verbatim_vas *vas,
					   u32 pd0_key)
{
	struct gsp_verbatim_pd0_snap *ps =
		verbatim_pd0_snap_find_locked(vas, pd0_key);

	if (ps)
		ps->valid = false;
}

static void verbatim_pd0_snap_inval_all_locked(struct gsp_verbatim_vas *vas)
{
	struct gsp_verbatim_pd0_snap *ps;
	u32 bkt;

	hash_for_each(vas->pd0_snap_ht, bkt, ps, node)
		ps->valid = false;
}

static bool verbatim_pd0_snap_seen_locked(struct gsp_verbatim_vas *vas,
					  u32 pd0_key, u32 sync_gen)
{
	struct gsp_verbatim_pd0_snap *ps =
		verbatim_pd0_snap_find_locked(vas, pd0_key);

	return ps && ps->valid && ps->sync_gen == sync_gen;
}

static void verbatim_pd0_snap_free_all_locked(struct gsp_verbatim_vas *vas)
{
	struct gsp_verbatim_pd0_snap *ps;
	struct hlist_node *tmp;
	u32 bkt;

	hash_for_each_safe(vas->pd0_snap_ht, bkt, tmp, ps, node) {
		hash_del(&ps->node);
		kvfree(ps);
	}
}

/* Blackwell GMMU v3 2 MiB sparse dual-PDE big half (AP=INVALID, PCF=SPARSE_ATS_NOT_ALLOWED). */
#define GSP_VERBATIM_V3_SPARSE_PDE_BIG	0x18ULL

static u32 verbatim_gb10b_demote_huge_win_locked(struct gsp_verbatim_vas *vas,
						 struct gsp_verbatim_win *w,
						 bool use_sparse)
{
	if (!w->gb10b_huge)
		return 0;

	verbatim_pd0_snap_inval_locked(vas, w->pde_index >> 8);
	if (w->installed && vas->hw_vas.active && vas->hw_vas.h_vas) {
		struct gsp_phys_hw_pde2_op clr = {
			.pde_index = w->pde_index,
			.pt_dma = 0,
			.pt_va = NULL,
			.leaf_ptes = NULL,
			.huge_pte = use_sparse ? GSP_VERBATIM_V3_SPARSE_PDE_BIG :
						 0ULL,
			.done = false,
		};

		gsp_phys_hw_vas_commit_ptes(vas->hw_vas.h_vas, &clr, 1u, true);
	}
	w->installed = false;
	w->fast_shape = 0u;
	w->pte_hash = 0;
	return verbatim_gb10b_unmap_huge_sgt(vas->vgpu, w);
}

static inline u64 verbatim_gb10b_pte_low12(u64 guest_pte, bool is_huge)
{
	u32 mode = READ_ONCE(gsp_phys_verb_gb10b_pte_mode);
	u64 low = guest_pte & 0x0fffULL;

	if (mode == 0u)
		return 0x5ULL | (guest_pte & 0x0ff8ULL);
	if (mode == 3u && is_huge)
		return 0x7ULL | ((guest_pte & 0x0ff8ULL) & ~0x8ULL);
	if (mode == 2u && (low & 0x7ULL) == 0x7ULL)
		low &= ~0x8ULL;
	/* Ensure VALID + SYSMEM aperture (2=COH or 3=NON_COH). */
	if (((low >> 1) & 3u) < 2u)
		low = 0x5ULL | (guest_pte & 0x0ff8ULL);
	return low | 1ULL;
}

/*
 * Attempt to map a full 2 MiB GB10B window as ONE contiguous 2 MiB SMMUv3
 * sg_table + ONE Blackwell GMMU v3 2 MiB huge leaf PTE in PD0.big.
 * Returns 0 on success; negative errno falls back cleanly to 4 KiB PTEs.
 */
static int verbatim_gb10b_try_map_huge_win(struct gsp_verbatim_vas *vas,
					   struct gsp_verbatim_win *w,
					   const u64 eff_pte[512])
{
	struct device *dma_dev = gsp_phys_hw_dma_dev();
	struct nv_vgpu_device *vgpu = vas->vgpu;
	struct page **pages;
	u64 *gpas;
	u64 flags0, low12;
	struct scatterlist *sg;
	dma_addr_t base;
	u64 expect;
	u32 s, pinned = 0;
	int i, ret;

	if (!vgpu || !dma_dev || !READ_ONCE(gsp_phys_verb_gb10b_huge))
		return -EOPNOTSUPP;

	flags0 = eff_pte[0] & 0x0fffULL;
	if (verbatim_pte_is_sked_reflected(eff_pte[0], true))
		return -EINVAL;
	for (s = 0; s < 512u; s++) {
		u64 e = eff_pte[s];
		u32 gap = (u32)((e >> 1) & 3u);

		if (!(e & 1ULL) || gap < 2u || (e & 0x0fffULL) != flags0 ||
		    verbatim_pte_is_sked_reflected(e, true))
			return -EINVAL;
		if (!(e & 0x000ffffffffff000ULL))
			return -EINVAL;
	}

	pages = kmalloc_array(512u, sizeof(*pages), GFP_KERNEL);
	gpas = kmalloc_array(512u, sizeof(*gpas), GFP_KERNEL);
	if (!pages || !gpas) {
		kfree(pages);
		kfree(gpas);
		return -ENOMEM;
	}

	for (s = 0; s < 512u; s++)
		gpas[s] = eff_pte[s] & 0x000ffffffffff000ULL;

	if (vgsp_is_host_client(vgpu)) {
		for (s = 0; s < 512u; s++) {
			u64 hpa = 0;

			ret = vgsp_host_iova_to_hpa(gpas[s], &hpa, &pages[s]);
			if (ret || !pages[s]) {
				ret = ret ? ret : -EFAULT;
				goto err_unpin;
			}
			pinned++;
		}
	} else {
		/* Batch-pin contiguous guest IOVA runs via vfio_pin_pages. */
		for (s = 0; s < 512u; ) {
			u32 run = 1u;
			u32 done = 0;

			while (s + run < 512u &&
			       gpas[s + run] ==
			       gpas[s] + ((u64)run << PAGE_SHIFT))
				run++;
			while (done < run) {
				int n = vfio_pin_pages(&vgpu->vfio_dev,
						       (dma_addr_t)(gpas[s + done]),
						       run - done,
						       IOMMU_READ | IOMMU_WRITE,
						       &pages[s + done]);
				if (n <= 0) {
					ret = (n < 0) ? n : -EFAULT;
					goto err_unpin;
				}
				done += (u32)n;
				pinned += (u32)n;
			}
			s += run;
		}
	}

#ifdef CONFIG_VFIO_VGSP_EXP_KV_ISOLATION
	/* Check actual host PFNs, not the (possibly aliased) input IOVAs. */
	if (vgsp_exp_kv_isolation && !xa_empty(&kv_frames)) {
		for (s = 0; s < 512; s++) {
			if (xa_load(&kv_frames, page_to_pfn(pages[s]))) {
				ret = -EACCES;
				goto err_unpin;
			}
		}
	}
#endif
	ret = sg_alloc_table_from_pages(&w->huge_sgt, pages, 512u, 0,
					2u << 20, GFP_KERNEL);
	if (ret)
		goto err_unpin;

	ret = dma_map_sgtable(dma_dev, &w->huge_sgt, DMA_BIDIRECTIONAL, 0);
	if (ret) {
		sg_free_table(&w->huge_sgt);
		memset(&w->huge_sgt, 0, sizeof(w->huge_sgt));
		goto err_unpin;
	}

	base = sg_dma_address(w->huge_sgt.sgl);
	expect = (u64)base;
	ret = IS_ALIGNED((u64)base, 2u << 20) ? 0 : -EINVAL;
	if (!ret) {
		for_each_sgtable_dma_sg(&w->huge_sgt, sg, i) {
			if ((u64)sg_dma_address(sg) != expect) {
				ret = -EINVAL;
				break;
			}
			expect += sg_dma_len(sg);
		}
		if (!ret && expect != (u64)base + (2u << 20))
			ret = -EINVAL;
	}

	if (ret) {
		pr_info_once("vgsp-verbatim: GB10B 2 MiB huge-leaf skipped (flags=0x%03llx dma=0x%llx orig=%u nents=%u len=0x%llx); using 4 KiB PTEs\n",
			     (unsigned long long)flags0,
			     (unsigned long long)base, w->huge_sgt.orig_nents,
			     w->huge_sgt.nents,
			     (unsigned long long)(expect - (u64)base));
		dma_unmap_sgtable(dma_dev, &w->huge_sgt, DMA_BIDIRECTIONAL, 0);
		sg_free_table(&w->huge_sgt);
		memset(&w->huge_sgt, 0, sizeof(w->huge_sgt));
		goto err_unpin;
	}

	low12 = verbatim_gb10b_pte_low12(flags0, true);
	pr_info_once("vgsp-verbatim: GB10B 2 MiB huge-leaf ACTIVE (guest_low12=0x%03llx host_low12=0x%03llx dma=0x%llx orig=%u nents=%u -> 1 PD0.big PTE / 2 MiB)\n",
		     (unsigned long long)flags0, (unsigned long long)low12,
		     (unsigned long long)base, w->huge_sgt.orig_nents,
		     w->huge_sgt.nents);

	for (s = 0; s < 512u; s++) {
		u64 pa = gpas[s];

		w->pinned[s] = pages[s];
		w->pinned_dma[s] = 0; /* owned by huge_sgt */
		w->pinned_pa[s] = pa;
		w->pinned_ap[s] = (u8)GSP_VERBATIM_AP_SYS;
		if (!w->pinned_pa_max || pa < w->pinned_pa_min)
			w->pinned_pa_min = pa;
		if (pa + PAGE_SIZE > w->pinned_pa_max)
			w->pinned_pa_max = pa + PAGE_SIZE;
		verbatim_page_own_add(vgpu, pa, GSP_VERBATIM_AP_SYS);
		w->guest_pte[s] = eff_pte[s];
		w->host_pte[s] = cpu_to_le64(
			low12 |
			(((u64)base + ((u64)s << PAGE_SHIFT)) &
			 0x000ffffffffff000ULL));
	}
	atomic_add(512, &verbatim_gb10b_pinned_pages);
	w->gb10b_huge = true;
	w->huge_dma = base;
	w->huge_pte = low12 | ((u64)base & 0x000fffffffe00000ULL);
	kfree(pages);
	kfree(gpas);
	return 0;

err_unpin:
	if (vgsp_is_host_client(vgpu)) {
		for (s = 0; s < pinned; s++) {
			if (pages[s])
				put_page(pages[s]);
		}
	} else {
		for (s = 0; s < pinned; ) {
			u32 run = 1u;

			while (s + run < pinned &&
			       gpas[s + run] ==
			       gpas[s] + ((u64)run << PAGE_SHIFT))
				run++;
			vfio_unpin_pages(&vgpu->vfio_dev, (dma_addr_t)gpas[s],
					 run);
			s += run;
		}
	}
	kfree(pages);
	kfree(gpas);
	return ret;
}

static u64 verbatim_hash_ptes(const u64 ptes[512])
{
	u64 h = 14695981039346656037ULL;
	u32 i;

	for (i = 0; i < 512u; i++) {
		h ^= ptes[i];
		h *= 1099511628211ULL;
	}
	return h;
}

/*
 * Atomically split a live GB10B 2 MiB huge-leaf window into a 4 KiB host PT
 * without ever clearing PD0 to (0, 0) or unpinning surviving pages.
 *
 * When unmap_hi > unmap_lo (partial VFIO dma_unmap), slots whose guest IOVA
 * falls in [unmap_lo, unmap_hi) are replaced by Blackwell sparse 4 KiB PTEs
 * (0x8ULL) and unpinned strictly after PD0 replacement + TLB invalidate.
 * When unmap_hi == unmap_lo (in-flight sync_vas demotion), all 512 slots stay
 * valid and pinned so the 4 KiB update loop can reconcile deltas while
 * honoring defer_unmap.
 */
static int verbatim_gb10b_split_huge_win_locked(struct gsp_verbatim_vas *vas,
						struct gsp_verbatim_win *w,
						u64 unmap_lo, u64 unmap_hi,
						u32 *unpinned_out)
{
	static u32 split_log;
	struct device *dma_dev = gsp_phys_hw_dma_dev();
	struct nv_vgpu_device *vgpu = vas->vgpu;
	dma_addr_t *new_dma;
	__le64 *new_host_pte;
	u64 pa_min = 0, pa_max = 0;
	u32 s, mapped = 0, survive = 0, dropped = 0;
	int ret = 0;

	if (!w->gb10b_huge)
		return -EINVAL;
	if (!dma_dev)
		return -ENODEV;
	if (!w->pt.va && gsp_phys_hw_pt_alloc(&w->pt))
		return -ENOMEM;

	new_dma = kcalloc(512u, sizeof(*new_dma), GFP_KERNEL);
	new_host_pte = kcalloc(512u, sizeof(*new_host_pte), GFP_KERNEL);
	if (!new_dma || !new_host_pte) {
		kfree(new_dma);
		kfree(new_host_pte);
		return -ENOMEM;
	}

	for (s = 0; s < 512u; s++) {
		bool drop = (unmap_hi > unmap_lo) && w->pinned[s] &&
			    w->pinned_pa[s] >= unmap_lo &&
			    w->pinned_pa[s] < unmap_hi;

		if (w->pinned[s] && !drop) {
			dma_addr_t dma = dma_map_page(dma_dev, w->pinned[s], 0,
						      PAGE_SIZE,
						      DMA_BIDIRECTIONAL);

			if (dma_mapping_error(dma_dev, dma)) {
				ret = -ENOMEM;
				goto err_unmap_dma;
			}
			new_dma[s] = dma;
			new_host_pte[s] = cpu_to_le64(
				verbatim_gb10b_pte_low12(w->guest_pte[s], false) |
				((u64)dma & 0x000ffffffffff000ULL));
			survive++;
		} else {
			new_host_pte[s] = cpu_to_le64(0x8ULL);
		}
		mapped = s + 1u;
	}

	memcpy(w->pt.va, new_host_pte, sizeof(w->host_pte));
	dma_wmb();

	if (w->installed && vas->hw_vas.active && vas->hw_vas.h_vas) {
		struct gsp_phys_hw_pde2_op op = {
			.pde_index = w->pde_index,
			.pt_dma = w->pt.dma,
			.pt_va = w->pt.va,
			.leaf_ptes = NULL,
			.huge_pte = 0,
			.done = false,
		};

		ret = gsp_phys_hw_vas_commit_ptes(vas->hw_vas.h_vas, &op, 1u,
						  true);
		if (ret)
			goto err_unmap_dma;
	}

	if (w->huge_sgt.sgl)
		dma_unmap_sgtable(dma_dev, &w->huge_sgt, DMA_BIDIRECTIONAL, 0);
	sg_free_table(&w->huge_sgt);
	memset(&w->huge_sgt, 0, sizeof(w->huge_sgt));
	w->gb10b_huge = false;
	w->huge_dma = 0;
	w->huge_pte = 0;

	for (s = 0; s < 512u; s++) {
		bool drop = (unmap_hi > unmap_lo) && w->pinned[s] &&
			    w->pinned_pa[s] >= unmap_lo &&
			    w->pinned_pa[s] < unmap_hi;

		if (w->pinned[s] && !drop) {
			u64 pbase = w->pinned_pa[s] & PAGE_MASK;

			w->pinned_dma[s] = new_dma[s];
			w->host_pte[s] = new_host_pte[s];
			if (!pa_max || pbase < pa_min)
				pa_min = pbase;
			if (pbase + PAGE_SIZE > pa_max)
				pa_max = pbase + PAGE_SIZE;
		} else if (!w->pinned[s]) {
			w->host_pte[s] = cpu_to_le64(0x8ULL);
		}
	}

	if (unmap_hi > unmap_lo) {
		for (s = 0; s < 512u; ) {
			u64 base_pa;
			u32 run = 1u, k;

			if (!w->pinned[s] || w->pinned_pa[s] < unmap_lo ||
			    w->pinned_pa[s] >= unmap_hi) {
				s++;
				continue;
			}
			base_pa = w->pinned_pa[s] & PAGE_MASK;
			while (s + run < 512u && w->pinned[s + run] &&
			       w->pinned_pa[s + run] >= unmap_lo &&
			       w->pinned_pa[s + run] < unmap_hi &&
			       (w->pinned_pa[s + run] & PAGE_MASK) ==
			       base_pa + ((u64)run << PAGE_SHIFT))
				run++;
			for (k = 0; k < run; k++) {
				struct page *pg = w->pinned[s + k];

				if (w->pinned_ap[s + k])
					verbatim_page_own_del(
						vgpu, w->pinned_pa[s + k],
						w->pinned_ap[s + k]);
				w->pinned[s + k] = NULL;
				w->pinned_dma[s + k] = 0;
				w->pinned_pa[s + k] = 0;
				w->pinned_ap[s + k] = 0;
				w->guest_pte[s + k] = 0;
				w->host_pte[s + k] = cpu_to_le64(0x8ULL);
				if (vgpu && vgsp_is_host_client(vgpu) && pg)
					put_page(pg);
			}
			if (vgpu && vgsp_is_host_client(vgpu)) {
				atomic_sub((int)run,
					   &verbatim_gb10b_pinned_pages);
			} else if (vgpu && base_pa) {
				vfio_unpin_pages(&vgpu->vfio_dev,
						 (dma_addr_t)base_pa, run);
				atomic_sub((int)run,
					   &verbatim_gb10b_pinned_pages);
			}
			dropped += run;
			s += run;
		}
	}

	w->pinned_pa_min = pa_min;
	w->pinned_pa_max = pa_max;
	w->gb10b_batch_pinned = vgpu && !vgsp_is_host_client(vgpu) &&
				survive > 0u;
	verbatim_pd0_snap_inval_locked(vas, w->pde_index >> 8);
	w->fast_shape = 0u;
	w->pte_hash = verbatim_hash_ptes(w->guest_pte);
	if (unpinned_out)
		*unpinned_out = dropped;
	if (split_log < 16u) {
		split_log++;
		pr_info("vgsp-verbatim: GB10B split huge->4K va=0x%llx survive=%u dropped=%u\n",
			(u64)w->pde_index << 21, survive, dropped);
	}
	kfree(new_dma);
	kfree(new_host_pte);
	return 0;

err_unmap_dma:
	for (s = 0; s < mapped; s++) {
		if (new_host_pte[s] != cpu_to_le64(0x8ULL))
			dma_unmap_page(dma_dev, new_dma[s], PAGE_SIZE,
				       DMA_BIDIRECTIONAL);
	}
	kfree(new_dma);
	kfree(new_host_pte);
	return ret;
}

/*
 * Unmap 4 KiB SMMUv3 DMA mappings and release batch VFIO pins for a GB10B
 * window that was split out of a 2 MiB huge-leaf window.
 *
 * Linux iommufd tracks pinned intervals per iopt_area in access_itree and
 * requires each vfio_unpin_pages() call to match the exact pinned interval
 * boundaries. Coalescing contiguous guest IOVA runs preserves exact iopt_area
 * boundaries across partial dma_unmap, window vanish, and VAS teardown.
 */
static u32 verbatim_gb10b_unmap_4k_batch_pinned(struct nv_vgpu_device *vgpu,
						struct gsp_verbatim_win *w,
						u64 lo, u64 hi)
{
	struct device *dma_dev = gsp_phys_hw_dma_dev();
	bool full = (lo == 0 && hi == U64_MAX);
	u64 pa_min = 0, pa_max = 0;
	u32 s, unpinned = 0, remain = 0;

	for (s = 0; s < 512u; ) {
		u64 base_pa;
		u32 run = 1u, k;

		if (!w->pinned[s] ||
		    (!full && (w->pinned_pa[s] < lo || w->pinned_pa[s] >= hi))) {
			s++;
			continue;
		}
		base_pa = w->pinned_pa[s] & PAGE_MASK;
		while (s + run < 512u && w->pinned[s + run] &&
		       (full || (w->pinned_pa[s + run] >= lo &&
				 w->pinned_pa[s + run] < hi)) &&
		       (w->pinned_pa[s + run] & PAGE_MASK) ==
		       base_pa + ((u64)run << PAGE_SHIFT))
			run++;
		for (k = 0; k < run; k++) {
			struct page *pg = w->pinned[s + k];

			if (dma_dev && w->pinned_dma[s + k])
				dma_unmap_page(dma_dev, w->pinned_dma[s + k],
					       PAGE_SIZE, DMA_BIDIRECTIONAL);
			if (w->pinned_ap[s + k])
				verbatim_page_own_del(vgpu, w->pinned_pa[s + k],
						      w->pinned_ap[s + k]);
			w->pinned[s + k] = NULL;
			w->pinned_dma[s + k] = 0;
			w->pinned_pa[s + k] = 0;
			w->pinned_ap[s + k] = 0;
			w->guest_pte[s + k] = 0;
			w->host_pte[s + k] = full ? 0 : cpu_to_le64(0x8ULL);
			if (vgpu && vgsp_is_host_client(vgpu) && pg)
				put_page(pg);
		}
		if (vgpu && vgsp_is_host_client(vgpu)) {
			atomic_sub((int)run, &verbatim_gb10b_pinned_pages);
		} else if (vgpu && base_pa) {
			vfio_unpin_pages(&vgpu->vfio_dev,
					 (dma_addr_t)base_pa, run);
			atomic_sub((int)run, &verbatim_gb10b_pinned_pages);
		}
		unpinned += run;
		s += run;
	}

	if (full) {
		for (s = 0; s < 512u; s++) {
			w->guest_pte[s] = 0;
			w->host_pte[s] = 0;
		}
		w->pinned_pa_min = 0;
		w->pinned_pa_max = 0;
		w->gb10b_batch_pinned = false;
		return unpinned;
	}

	for (s = 0; s < 512u; s++) {
		if (!w->pinned[s])
			continue;
		remain++;
		if (!pa_max || w->pinned_pa[s] < pa_min)
			pa_min = w->pinned_pa[s];
		if (w->pinned_pa[s] + PAGE_SIZE > pa_max)
			pa_max = w->pinned_pa[s] + PAGE_SIZE;
	}
	w->pinned_pa_min = pa_min;
	w->pinned_pa_max = pa_max;
	if (!remain)
		w->gb10b_batch_pinned = false;
	return unpinned;
}

/*
 * Convert a split GB10B window from batch VFIO pins to per-page (4 KiB) VFIO
 * pins strictly OUTSIDE dma_unmap callbacks before sync_vas mutates individual
 * 4 KiB slots. Adds each 1-page pin before removing the original batch runs so
 * no page ever loses its pin while mapped in the GPU page table.
 */
static int verbatim_gb10b_convert_batch_pins_to_4k_locked(
	struct gsp_verbatim_vas *vas, struct gsp_verbatim_win *w)
{
	struct nv_vgpu_device *vgpu = vas->vgpu;
	u32 s, k;

	if (!w->gb10b_batch_pinned)
		return 0;
	if (!vgpu || vgsp_is_host_client(vgpu)) {
		w->gb10b_batch_pinned = false;
		return 0;
	}
	if (atomic_read(&vgpu->vfio_closing) ||
	    atomic_read(&vgpu->vfio_dev_open_count) <= 0)
		return -ENODEV;

	for (s = 0; s < 512u; s++) {
		struct page *pg = NULL;
		u64 pa;
		int n;

		if (!w->pinned[s])
			continue;
		pa = w->pinned_pa[s] & PAGE_MASK;
		n = vfio_pin_pages(&vgpu->vfio_dev, (dma_addr_t)pa, 1,
				   IOMMU_READ | IOMMU_WRITE, &pg);
		if (n != 1 || !pg) {
			for (k = 0; k < s; k++) {
				if (!w->pinned[k])
					continue;
				vfio_unpin_pages(
					&vgpu->vfio_dev,
					(dma_addr_t)(w->pinned_pa[k] &
						     PAGE_MASK),
					1);
			}
			return (n < 0) ? n : -EFAULT;
		}
	}

	for (s = 0; s < 512u; ) {
		u64 base_pa;
		u32 run = 1u;

		if (!w->pinned[s]) {
			s++;
			continue;
		}
		base_pa = w->pinned_pa[s] & PAGE_MASK;
		while (s + run < 512u && w->pinned[s + run] &&
		       (w->pinned_pa[s + run] & PAGE_MASK) ==
		       base_pa + ((u64)run << PAGE_SHIFT))
			run++;
		vfio_unpin_pages(&vgpu->vfio_dev, (dma_addr_t)base_pa, run);
		s += run;
	}

	w->gb10b_batch_pinned = false;
	return 0;
}

static bool verbatim_gb10b_prepare_huge_change_locked(struct gsp_verbatim_vas *vas,
						      struct gsp_verbatim_win *w,
						      bool defer_unmap)
{
	if (!defer_unmap) {
		verbatim_gb10b_demote_huge_win_locked(vas, w, false);
		return true;
	}
	if (!verbatim_gb10b_split_huge_win_locked(vas, w, 0, 0, NULL))
		return true;
	WRITE_ONCE(vas->unmap_deferred, true);
	w->fast_shape = 0u;
	return false;
}

static int verbatim_guest_walk_va(struct nv_vgpu_device *vgpu,
				  u64 pdb_pa, u32 pdb_entries, bool pdb_vidmem,
				  u64 va, u64 *pa_out, u32 *ap_out)
{
	const bool is_gb10b = vgpu && vgsp_arch_is_blackwell(vgpu->arch);
	u64 table = pdb_pa;
	u32 tap = pdb_vidmem ? GSP_VERBATIM_AP_FB : GSP_VERBATIM_AP_SYS;
	u32 root_bits, level, nlevels;
	u64 dual[2];
	u64 big, small;
	int sap, bap, leaf_ap;

	if (!vgpu || (!pdb_pa && !pdb_vidmem) || !pdb_entries)
		return -ENOENT;
	if (is_gb10b) {
		nlevels = 4u;
		root_bits = 1u;
	} else {
		nlevels = 3u;
		root_bits = ilog2(pdb_entries);
		if (root_bits < 1u || root_bits > 12u)
			return -ENOENT;
	}

	for (level = 0; level < nlevels; level++) {
		u64 e = 0;
		u32 bits, shift, idx;
		int eap;

		if (is_gb10b) {
			static const u8 v3_shifts[4] = { 56, 47, 38, 29 };

			shift = v3_shifts[level];
			bits = (level == 0u) ? 1u : 9u;
			idx = (u32)((va >> shift) & ((1u << bits) - 1u));
			if (level == 0u && idx >= pdb_entries)
				return -ENOENT;
		} else {
			if (level == 0u) {
				bits = root_bits;
				shift = 49u - root_bits;
			} else {
				bits = 9u;
				shift = 29u + 9u * (2u - level);
			}
			idx = (u32)((va >> shift) & ((1u << bits) - 1u));
		}
		if (verbatim_guest_read_locked(vgpu, NULL,
					       table + (u64)idx * 8ULL,
					       tap, &e, sizeof(e), true))
			return -ENOENT;
		if (e & 1ULL)
			return -ENOENT;
		eap = verbatim_pde_ap(e);
		if (eap < 0)
			return -ENOENT;
		tap = (u32)eap;
		table = verbatim_entry_addr_ex(e, tap == GSP_VERBATIM_AP_FB,
					       is_gb10b);
		if (!verbatim_pa_valid(table, (int)tap))
			return -ENOENT;
	}

	/* PD0: 16-byte dual entry (big at +0, small at +8). */
	if (verbatim_guest_read_locked(vgpu, NULL,
				       table + (u64)((va >> 21) & 0xffu) * 16ULL,
				       tap, dual, sizeof(dual), true))
		return -ENOENT;
	big = dual[0];
	small = dual[1];

	/* 4 KiB small leaf table takes precedence. */
	sap = verbatim_pde_ap(small);
	if (!(small & 1ULL) && sap >= 0) {
		u64 pt = verbatim_entry_addr_ex(small,
						sap == (int)GSP_VERBATIM_AP_FB,
						is_gb10b);
		u64 pte = 0;

		if (verbatim_pa_valid(pt, sap) &&
		    !verbatim_guest_read_locked(vgpu, NULL,
				pt + (u64)((va >> 12) & 0x1ffu) * 8ULL,
				(u32)sap, &pte, sizeof(pte), true) &&
		    (pte & 1ULL)) {
			leaf_ap = verbatim_pte_ap(pte);
			if (leaf_ap >= 0) {
				*pa_out = verbatim_entry_addr_ex(pte,
						leaf_ap == (int)GSP_VERBATIM_AP_FB,
						is_gb10b) +
					  (va & 0xfffULL);
				*ap_out = (u32)leaf_ap;
				return 0;
			}
		}
	}

	/* 2 MiB huge leaf directly in big half. */
	if (big & 1ULL) {
		leaf_ap = verbatim_pte_ap(big);
		if (leaf_ap >= 0) {
			*pa_out = verbatim_entry_addr_ex(big,
					leaf_ap == (int)GSP_VERBATIM_AP_FB,
					is_gb10b) +
				  (va & 0x1fffffULL);
			*ap_out = (u32)leaf_ap;
			return 0;
		}
	}

	/* 64 KiB big leaf table. */
	bap = verbatim_pde_ap(big);
	if (!(big & 1ULL) && bap >= 0) {
		u64 pt = verbatim_dual_pde_big_addr_ex(big,
						       bap == (int)GSP_VERBATIM_AP_FB,
						       is_gb10b);
		u64 pte = 0;

		if (verbatim_pa_valid(pt, bap) &&
		    !verbatim_guest_read_locked(vgpu, NULL,
				pt + (u64)((va >> 16) & 0x1fu) * 8ULL,
				(u32)bap, &pte, sizeof(pte), true) &&
		    (pte & 1ULL)) {
			leaf_ap = verbatim_pte_ap(pte);
			if (leaf_ap >= 0) {
				*pa_out = verbatim_entry_addr_ex(pte,
						leaf_ap == (int)GSP_VERBATIM_AP_FB,
						is_gb10b) +
					  (va & 0xffffULL);
				*ap_out = (u32)leaf_ap;
				return 0;
			}
		}
	}

	return -ENOENT;
}

/*
 * ============================================================
 * Deferred Unpin Vector (Phase 3 post-0x80180c page release)
 * ============================================================
 */

static void verbatim_unpin_flush(struct nv_vgpu_device *vgpu,
				 struct gsp_verbatim_unpin_vec *vec)
{
	u32 i;

	for (i = 0; i < vec->n; i++) {
		if (vec->items[i].ap)
			verbatim_page_own_del(vgpu, vec->items[i].page_base,
					      vec->items[i].ap);
		if (vgpu && vgpu->is_gb10b) {
			verbatim_gb10b_unmap_and_unpin(vgpu,
						       vec->items[i].page_base,
						       vec->items[i].dma,
						       vec->items[i].pg);
		} else if (vec->items[i].pg) {
			put_page(vec->items[i].pg);
		}
	}
	vec->n = 0;
}

static void verbatim_unpin_free(struct gsp_verbatim_unpin_vec *vec)
{
	kvfree(vec->items);
	vec->items = NULL;
	vec->n = 0;
	vec->cap = 0;
}

static void verbatim_unpin_push(struct gsp_verbatim_vas *vas,
				struct gsp_verbatim_unpin_vec *vec,
				struct page *pg, dma_addr_t dma,
				u64 page_base, u8 ap)
{
	if (!pg)
		return;
	if (vec->n >= vec->cap) {
		u32 new_cap = vec->cap ? vec->cap * 2u : 512u;
		struct gsp_verbatim_unpin_ent *nitems;

		nitems = kvmalloc_array(new_cap, sizeof(*nitems), GFP_KERNEL);
		if (nitems) {
			if (vec->items && vec->n)
				memcpy(nitems, vec->items,
				       (size_t)vec->n * sizeof(*nitems));
			kvfree(vec->items);
			vec->items = nitems;
			vec->cap = new_cap;
		} else {
			/*
			 * Under extreme allocation pressure, invalidate host TLB
			 * now so accumulated pages can be safely released and
			 * their buffer reused.
			 */
			if (vas->hw_vas.active && vas->hw_vas.h_vas)
				gsp_phys_hw_tlb_invalidate(vas->hw_vas.h_vas);
			verbatim_unpin_flush(vas->vgpu, vec);
			if (vec->cap == 0) {
				if (ap)
					verbatim_page_own_del(vas->vgpu,
							      page_base, ap);
				if (vas->vgpu && vas->vgpu->is_gb10b)
					verbatim_gb10b_unmap_and_unpin(vas->vgpu,
								       page_base,
								       dma, pg);
				else
					put_page(pg);
				return;
			}
		}
	}
	vec->items[vec->n].pg = pg;
	vec->items[vec->n].dma = dma;
	vec->items[vec->n].page_base = page_base;
	vec->items[vec->n].ap = ap;
	vec->n++;
}

/*
 * ============================================================
 * VAS Mirror Lifecycle & Full GMMU v2 -> 4K Host Sync
 * ============================================================
 */

static void verbatim_scratch_free(struct gsp_verbatim_vas *vas)
{
	if (!vas || !vas->scratch)
		return;
	kvfree(vas->scratch->new_ops);
	kvfree(vas->scratch->new_wins);
	kvfree(vas->scratch);
	vas->scratch = NULL;
}

static int verbatim_scratch_alloc(struct gsp_verbatim_vas *vas)
{
	struct gsp_verbatim_sync_scratch *sc;
	u32 cap = (vas->vgpu && vas->vgpu->is_gb10b) ?
		  GSP_VERBATIM_WIN_MAX_GB10B : GSP_VERBATIM_WIN_MAX;

	sc = kvzalloc(sizeof(*sc), GFP_KERNEL);
	if (!sc)
		return -ENOMEM;
	sc->new_ops = kvcalloc(cap, sizeof(*sc->new_ops), GFP_KERNEL);
	sc->new_wins = kvcalloc(cap, sizeof(*sc->new_wins), GFP_KERNEL);
	if (!sc->new_ops || !sc->new_wins) {
		kvfree(sc->new_ops);
		kvfree(sc->new_wins);
		kvfree(sc);
		return -ENOMEM;
	}
	sc->ops_cap = cap;
	vas->scratch = sc;
	return 0;
}

static void verbatim_vas_release(struct kref *kref)
{
	struct gsp_verbatim_vas *vas =
		container_of(kref, struct gsp_verbatim_vas, ref);

	verbatim_scratch_free(vas);
	kvfree(vas);
	atomic_dec(&verbatim_state_refs);
}

static struct gsp_verbatim_win *
verbatim_vas_find_win(struct gsp_verbatim_vas *vas, u32 pde_index)
{
	struct gsp_verbatim_win *w;

	hash_for_each_possible(vas->win_ht, w, node, pde_index) {
		if (w->pde_index == pde_index)
			return w;
	}
	return NULL;
}

#ifdef CONFIG_VFIO_VGSP_EXP_KV_ISOLATION
/* Private implementation: needs the live lane, VAS and mirror types above. */
#include "vgsp_kv_verbatim.h"
#endif

#ifdef CONFIG_VFIO_VGSP_EXP_HOST_VIDEO
static void verbatim_host_vas_note_gddr6(u64 pa, u32 *bmin, u32 *bmax)
{
	u32 b = (u32)(pa >> GSP_GDDR6_BLK_SHIFT);

	if (b < *bmin)
		*bmin = b;
	if (b > *bmax)
		*bmax = b;
}

static void verbatim_host_vas_demote_unshared_gddr6(struct nv_vgpu_device *vgpu,
						    u32 bmin, u32 bmax)
{
	u64 fb_sz;
	u8 *blk;
	u32 b, b_end, run_start = 0, run_cnt = 0;

	if (!vgpu || bmin > bmax || !vgpu->bars[1].vaddr ||
	    !READ_ONCE(vgpu->gddr6_slice_valid))
		return;

	fb_sz = nv_vgpu_fb_emul_size(vgpu);
	mutex_lock(&verbatim_gddr6_lock);
	blk = vgpu->gddr6_blk;
	if (!blk || !vgpu->gddr6_blk_count || !vgpu->gddr6_slice_valid) {
		mutex_unlock(&verbatim_gddr6_lock);
		return;
	}

	b_end = min_t(u32, bmax, vgpu->gddr6_blk_count - 1u);
	for (b = bmin; b <= b_end + 1u; b++) {
		bool demote = false;

		if (b <= b_end && blk[b] == GDDR6_BLK_GDDR6) {
			u64 roff = (u64)b << GSP_GDDR6_BLK_SHIFT;

			if (roff + GSP_GDDR6_BLK_SIZE <= fb_sz &&
			    !verbatim_page_own_range_any_ap(
				    vgpu, roff, roff + GSP_GDDR6_BLK_SIZE,
				    GSP_VERBATIM_AP_FB))
				demote = true;
		}
		if (demote) {
			if (!run_cnt)
				run_start = b;
			run_cnt++;
		} else if (run_cnt) {
			u64 roff = (u64)run_start << GSP_GDDR6_BLK_SHIFT;
			u32 rlen = run_cnt << GSP_GDDR6_BLK_SHIFT;
			u32 k;

			(void)gsp_phys_gddr6_copy_from_fb(
				vgpu->gddr6_slice_off,
				vgpu->gddr6_slice_bytes, roff,
				(u8 *)vgpu->bars[1].vaddr + roff, rlen);
			for (k = 0; k < run_cnt; k++)
				WRITE_ONCE(blk[run_start + k],
					   GDDR6_BLK_SYSMEM);
			atomic_sub((int)run_cnt, &vgpu->gddr6_active_blks);
			atomic64_add(run_cnt, &verbatim_gddr6_demotes);
			run_cnt = 0;
		}
	}
	/* Publish SYSMEM state before dropping lock. */
	smp_wmb();
	atomic64_inc(&vgpu->gddr6_state_gen);
	mutex_unlock(&verbatim_gddr6_lock);
}
#endif

/*
 * Tear down heavy host VAS state and unpin every mirrored SYS/VID page.
 * Caller MUST hold vas->mirror_lock and MUST have already destroyed every
 * host lane bound to this VAS (so no GPU engine can touch mirrored pages).
 */
static void verbatim_vas_mirror_teardown_locked(struct gsp_verbatim_vas *vas)
{
	struct gsp_verbatim_win *w;
	struct hlist_node *tmp;
	u32 bkt, s;
	u32 unpinned = 0, wins = 0;
#ifdef CONFIG_VFIO_VGSP_EXP_HOST_VIDEO
	u32 gddr6_bmin = U32_MAX, gddr6_bmax = 0;
	bool track_host_gddr6 = vas->vgpu && vas->vgpu->is_host_client &&
				!vas->vgpu->is_gb10b &&
				gsp_phys_gddr6_enabled();
#endif

	if (vas->hw_vas.active) {
		u32 vslot = vas->hw_vas.vas_slot;

#ifdef CONFIG_VFIO_VGSP_EXP_KV_ISOLATION
		kv_pre_destroy_locked(vas);
#endif
		gsp_phys_hw_vas_destroy(&vas->hw_vas);
		if (vslot < GSP_VERBATIM_MAX_VAS)
			clear_bit(vslot, verbatim_vas_slots);
	}

	hash_for_each_safe(vas->win_ht, bkt, tmp, w, node) {
		hash_del(&w->node);
		if (w->gb10b_huge) {
			unpinned += verbatim_gb10b_unmap_huge_sgt(vas->vgpu, w);
		} else if (w->gb10b_batch_pinned) {
			unpinned += verbatim_gb10b_unmap_4k_batch_pinned(
					vas->vgpu, w, 0, U64_MAX);
		} else {
			for (s = 0; s < 512u; s++) {
				if (w->pinned[s]) {
					if (w->pinned_ap[s])
						verbatim_page_own_del(vas->vgpu,
								      w->pinned_pa[s],
								      w->pinned_ap[s]);
					if (vas->vgpu && vas->vgpu->is_gb10b)
						verbatim_gb10b_unmap_and_unpin(vas->vgpu,
									       w->pinned_pa[s],
									       w->pinned_dma[s],
									       w->pinned[s]);
					else
						put_page(w->pinned[s]);
					w->pinned[s] = NULL;
					w->pinned_dma[s] = 0;
					w->pinned_pa[s] = 0;
					w->pinned_ap[s] = 0;
					unpinned++;
				} else if (w->pinned_ap[s] == GSP_VERBATIM_AP_GDDR6) {
#ifdef CONFIG_VFIO_VGSP_EXP_HOST_VIDEO
					if (track_host_gddr6)
						verbatim_host_vas_note_gddr6(
							w->pinned_pa[s],
							&gddr6_bmin,
							&gddr6_bmax);
#endif
					verbatim_page_own_del(vas->vgpu,
							      w->pinned_pa[s],
							      GSP_VERBATIM_AP_FB);
					w->pinned_pa[s] = 0;
					w->pinned_ap[s] = 0;
				}
			}
		}
		gsp_phys_hw_pt_free(&w->pt);
		kvfree(w);
		wins++;
	}
#ifdef CONFIG_VFIO_VGSP_EXP_KV_ISOLATION
	kv_detach_locked(vas);
#endif
#ifdef CONFIG_VFIO_VGSP_EXP_HOST_VIDEO
	/*
	 * Demote unshared host-client GDDR6 blocks back to SYSMEM on VAS
	 * teardown so freed VRAM recycled by subsequent host clients into
	 * BAR1-mapped USERD/GPFIFO/pushbuffers never collides with stale
	 * GDDR6_BLK_GDDR6 state while live sibling VASes (e.g. Xorg scanout)
	 * remain untouched in physical GDDR6.
	 */
	if (track_host_gddr6)
		verbatim_host_vas_demote_unshared_gddr6(vas->vgpu, gddr6_bmin,
							gddr6_bmax);
#endif
	vas->nwins = 0;
	vas->live_wins = 0;
	vas->has_z_kind = false;
	vas->promote_pending = false;
	verbatim_pd0_snap_free_all_locked(vas);
	unpinned += verbatim_pt_cache_flush_locked(vas);
	verbatim_scratch_free(vas);

	if (wins || unpinned)
		pr_info("vgsp-verbatim: VAS mirror torn down hc=0x%x hVas=0x%x (wins=%u unpinned_pages=%u)\n",
			vas->h_client, vas->h_vaspace, wins, unpinned);
}

static u32 verbatim_sanitize_kind(u32 kind)
{
	/*
	 * Preserve all uncompressed Turing GMMU v2 PTE kinds (dev_mmu.h) and
	 * map compressed kinds 0x08..0x0e to their exact uncompressed hardware
	 * equivalents (host PMA GDDR6 does not attach a CBC backing store, so
	 * host PTEs always emit comptagline=0 with the matching uncompressed
	 * surface kind so Turing 3D-Z/PROP kind checks succeed).
	 */
	switch (kind) {
	case 0x00u: /* PITCH */
	case 0x01u: /* Z16 */
	case 0x02u: /* S8 */
	case 0x03u: /* S8Z24 */
	case 0x04u: /* ZF32_X24S8 */
	case 0x05u: /* Z24S8 */
	case 0x06u: /* GENERIC_MEMORY */
	case 0x0fu: /* SMSKED_MESSAGE */
		return kind;
	case 0x08u: /* GENERIC_MEMORY_COMPRESSIBLE */
	case 0x09u: /* GENERIC_MEMORY_COMPRESSIBLE_DISABLE_PLC */
		return 0x06u;
	case 0x0au: /* S8_COMPRESSIBLE_DISABLE_PLC */
		return 0x02u;
	case 0x0bu: /* Z16_COMPRESSIBLE_DISABLE_PLC */
		return 0x01u;
	case 0x0cu: /* S8Z24_COMPRESSIBLE_DISABLE_PLC */
		return 0x03u;
	case 0x0du: /* ZF32_X24S8_COMPRESSIBLE_DISABLE_PLC */
		return 0x04u;
	case 0x0eu: /* Z24S8_COMPRESSIBLE_DISABLE_PLC */
		return 0x05u;
	default:
		pr_warn_once("vgsp-verbatim: clamping unexpected guest PTE kind=0x%02x to 0x06 (GENERIC_MEMORY)\n",
			     kind);
		return 0x06u;
	}
}

/*
 * Sync guest GMMU v2 page tables into host 128 TiB VAS mirror.
 * Caller MUST hold vas->mirror_lock (and MUST NOT hold gsp_phys_rm_lock).
 *
 * Phase 1 (outside gsp_phys_rm_lock): walk guest tables in page-sized chunks,
 *   hash-skip unchanged 2 MiB windows, pin new/changed SYS & VID pages,
 *   collect new windows and deferred unpins.
 * Phase 2 (single gsp_phys_rm_lock): DMA_UPDATE_PDE_2 + post-PDE_2 leaf copy
 *   + DMA_INVALIDATE_TLB (0x80180c).
 * Phase 3 (strictly AFTER 0x80180c returns): put_page() on deferred unpins.
 */
static inline void verbatim_lane_set_inflight(struct gsp_verbatim_lane *lane,
					      bool v)
{
	if (lane->inflight == v)
		return;
	WRITE_ONCE(lane->inflight, v);
	if (lane->vas) {
		if (v) {
			atomic_inc(&lane->vas->inflight_lanes);
		} else if (atomic_dec_and_test(&lane->vas->inflight_lanes) &&
			   READ_ONCE(lane->vas->unmap_deferred)) {
			/*
			 * Last in-flight lane on this VAS just retired while
			 * unmaps were deferred; force the next sync pass to
			 * reclaim vanished/cleared PTEs promptly.
			 */
			lane->vas->last_sync_ns = 0;
		}
	}
}

static int gsp_phys_verbatim_sync_vas_locked(struct gsp_verbatim_vas *vas,
					     bool force_tlb_inval,
					     bool allow_promote)
{
	const bool is_gb10b = vas->vgpu && vas->vgpu->is_gb10b;
	const bool is_v3 = vas->vgpu && vgsp_arch_is_blackwell(vas->vgpu->arch);
	struct gsp_verbatim_sync_scratch *sc = vas->scratch;
	struct gsp_verbatim_unpin_vec unpins = { };
	u32 n_new_ops = 0;
	bool need_tlb_inval = force_tlb_inval;
	bool defer_unmap = (atomic_read(&vas->inflight_lanes) > 0);
	bool read_incomplete = false;
	u64 sync_start_ns = ktime_get_ns();
	u64 pte_gen_start = (u64)atomic64_read(&verbatim_pte_gen);
	bool pte_smart_settled = false;
	u64 pte_low = (READ_ONCE(gsp_phys_verbatim_pte_mode) == 2u) ?
		      0x5ULL : 0xdULL;
	u32 root_entries, root_ap, i3;
	u32 pinned_now = 0, pin_errs = 0, dirty_wins = 0, vanished = 0;

	if (is_gb10b && READ_ONCE(gsp_phys_verb_pte_smart) &&
	    !force_tlb_inval && vas->last_sync_ns &&
	    vas->synced_pte_gen == pte_gen_start) {
		u64 dirty_ns = READ_ONCE(verbatim_pte_dirty_ns);
		u64 settle_ns = (u64)READ_ONCE(gsp_phys_verb_pte_settle_ms) *
				1000000ULL;

		if (!dirty_ns ||
		    vas->last_sync_start_ns >= dirty_ns + settle_ns)
			pte_smart_settled = true;
	}
	u32 win_cap = is_gb10b ? GSP_VERBATIM_WIN_MAX_GB10B :
		      (READ_ONCE(gsp_phys_verb_full_mirror) ?
		       GSP_VERBATIM_FULL_MIRROR_WIN_MAX : GSP_VERBATIM_WIN_MAX);
	u32 first_added_pde = 0;
	u64 first_added_va = 0;
	u64 added_va[4] = { };
	u32 win_seen = 0;
	int ret = 0;

	if (!vas->hw_vas.active || !vas->guest_pdb_pa || !sc)
		return -EAGAIN;
	/* Pair with producer write barrier before reading shared payload */
	smp_rmb();
	/*
	 * Flush any pending host BAR2 page-table writes into bars[1].vaddr
	 * before walking the host client's GMMU hierarchy, closing the race
	 * where a newly allocated host Xorg/GL surface is kicked before
	 * UFLUSH/MMU_INVALIDATE mirrors its PTEs.
	 */
	if (vgsp_is_host_client(vas->vgpu))
		vgsp_host_sync_bar2_to_fb(vas->vgpu);
	if (!is_gb10b && allow_promote && vas->promote_pending) {
		struct gsp_verbatim_win *pw;
		u32 pbkt;

		vas->promote_pending = false;
		hash_for_each(vas->win_ht, pbkt, pw, node) {
			if (!pw->promote_pending)
				continue;
			pw->promote_pending = false;
			verbatim_fb_prepromote_win_locked(vas, pw->guest_pte,
							  true);
		}
	}
	if (!is_gb10b)
		verbatim_fb_reconcile_one_vas_locked(vas);
	if (win_cap > sc->ops_cap)
		win_cap = sc->ops_cap;

	vas->sync_gen++;
	if (!vas->sync_gen)
		vas->sync_gen = 1u;

	root_entries = min_t(u32, vas->guest_pdb_entries,
			     READ_ONCE(gsp_phys_verb_full_mirror) ?
			     (u32)ARRAY_SIZE(sc->pd3) : 64u);
	if (!root_entries)
		return -EINVAL;
	root_ap = vas->guest_pdb_vidmem ? GSP_VERBATIM_AP_FB :
					  GSP_VERBATIM_AP_SYS;

	if (is_v3) {
		u32 pd4_entries = min_t(u32, vas->guest_pdb_entries,
					(u32)ARRAY_SIZE(sc->pd4));
		u64 e4, pd3_pa;
		int ap3;

		if (!pd4_entries)
			return -EINVAL;
		if (verbatim_guest_read_locked(vas->vgpu, vas, vas->guest_pdb_pa,
					       root_ap, sc->pd4,
					       (size_t)pd4_entries * 8, true))
			return -ENOENT;
		e4 = sc->pd4[0];
		vas->last_root_e[0] = e4;
		if (!e4 || (e4 & 1ULL))
			return 0;
		ap3 = verbatim_pde_ap(e4);
		if (ap3 < 0)
			return 0;
		pd3_pa = verbatim_entry_addr_ex(e4, ap3 == GSP_VERBATIM_AP_FB, true);
		if (!pd3_pa ||
		    verbatim_guest_read_locked(vas->vgpu, vas, pd3_pa, (u32)ap3,
					       sc->pd3, sizeof(sc->pd3), true))
			return -ENOENT;
		root_entries = (u32)ARRAY_SIZE(sc->pd3);
		{
			u32 r;

			for (r = 1; r < ARRAY_SIZE(vas->last_root_e); r++)
				vas->last_root_e[r] = sc->pd3[r - 1];
		}
	} else {
		if (verbatim_guest_read_locked(vas->vgpu, vas, vas->guest_pdb_pa,
					       root_ap, sc->pd3,
					       (size_t)root_entries * 8, true))
			return -ENOENT;
		{
			u32 r;

			for (r = 0; r < ARRAY_SIZE(vas->last_root_e); r++)
				vas->last_root_e[r] = (r < root_entries) ?
						      sc->pd3[r] : 0;
		}
	}

	/* ---- Phase 1: Walk guest PDB & stage diffs ---- */
	for (i3 = 0; i3 < root_entries; i3++) {
		const u64 host_va_limit = is_v3 ? 0x0002000000000000ULL :
						  GSP_VERBATIM_HOST_VA_LIMIT;
		u64 e3 = sc->pd3[i3];
		int ap2;
		u64 pd2_pa;
		u32 i2;

		/* Ceiling check: each PD3 slot covers 128 TiB (2^47). */
		if (((u64)i3 << 47) >= host_va_limit)
			break;
		if (e3 & 1ULL)
			continue;
		ap2 = verbatim_pde_ap(e3);
		if (ap2 < 0)
			continue;
		pd2_pa = verbatim_entry_addr_ex(e3, ap2 == (int)GSP_VERBATIM_AP_FB,
						is_v3);
		if (!verbatim_pa_valid(pd2_pa, ap2))
			continue;
		if (verbatim_guest_read_locked(vas->vgpu, vas,
				pd2_pa, (u32)ap2, sc->pd2, sizeof(sc->pd2),
				true)) {
			pr_warn_ratelimited("vgsp-verbatim: sync_vas PD2 read fail hc=0x%x hVas=0x%x pa=0x%llx ap=%d e3=0x%llx\n",
					    vas->h_client, vas->h_vaspace,
					    pd2_pa, ap2, e3);
			read_incomplete = true;
			continue;
		}

		for (i2 = 0; i2 < 512u; i2++) {
			u64 e2 = sc->pd2[i2];
			int ap1;
			u64 pd1_pa;
			u32 i1;

			if (e2 & 1ULL)
				continue;
			ap1 = verbatim_pde_ap(e2);
			if (ap1 < 0)
				continue;
			pd1_pa = verbatim_entry_addr_ex(e2,
					ap1 == (int)GSP_VERBATIM_AP_FB,
					is_v3);
			if (!verbatim_pa_valid(pd1_pa, ap1))
				continue;
			if (verbatim_guest_read_locked(vas->vgpu,
					vas, pd1_pa, (u32)ap1, sc->pd1,
					sizeof(sc->pd1), true)) {
				pr_warn_ratelimited("vgsp-verbatim: sync_vas PD1 read fail hc=0x%x hVas=0x%x pa=0x%llx ap=%d e2=0x%llx\n",
						    vas->h_client, vas->h_vaspace,
						    pd1_pa, ap1, e2);
				read_incomplete = true;
				continue;
			}

			for (i1 = 0; i1 < 512u; i1++) {
				u64 e1 = sc->pd1[i1];
				int ap0;
				u64 pd0_pa;
				u32 i0;
				u32 pd0_key = ((u32)i3 << 18) |
					      ((u32)i2 << 9) | i1;
				struct gsp_verbatim_pd0_snap *ps = NULL;
				bool pd0_can_snap = false;
				bool pd0_all_huge = false;
				u32 pd0_fast_wins = 0;

				if (!e1)
					continue;
				if (e1 & 1ULL) {
					pr_warn_once("vgsp-verbatim: skipping 512M PD1 leaf PTE hc=0x%x va=0x%llx e1=0x%016llx\n",
						     vas->h_client,
						     ((u64)i3 << 47) |
						     ((u64)i2 << 38) |
						     ((u64)i1 << 29), e1);
					continue;
				}
				ap0 = verbatim_pde_ap(e1);
				if (ap0 < 0)
					continue;
				pd0_pa = verbatim_entry_addr_ex(e1,
						ap0 == (int)GSP_VERBATIM_AP_FB,
						is_v3);
				if (!verbatim_pa_valid(pd0_pa, ap0))
					continue;
				if (is_gb10b && ap0 == (int)GSP_VERBATIM_AP_SYS) {
					pd0_can_snap = true;
					pd0_all_huge = true;
					ps = verbatim_pd0_snap_find_locked(
						vas, pd0_key);
					if (ps && ps->valid &&
					    (ps->all_huge_2m || pte_smart_settled) &&
					    ps->pd0_pa == pd0_pa &&
					    verbatim_pt_cache_cmp_locked(
						vas, pd0_pa, ps->snap,
						sizeof(ps->snap)) == 0) {
						ps->sync_gen = vas->sync_gen;
						win_seen += ps->win_count;
						continue;
					}
					if (ps)
						ps->valid = false;
				}
				if (verbatim_guest_read_locked(
						vas->vgpu, vas, pd0_pa,
						(u32)ap0, sc->pd0,
						sizeof(sc->pd0), true)) {
					pr_warn_ratelimited("vgsp-verbatim: sync_vas PD0 read fail hc=0x%x hVas=0x%x pa=0x%llx ap=%d e1=0x%llx\n",
							    vas->h_client,
							    vas->h_vaspace,
							    pd0_pa, ap0, e1);
					read_incomplete = true;
					continue;
				}

				for (i0 = 0; i0 < 256u; i0++) {
					u32 pde_index = ((u32)i3 << 26) |
							((u32)i2 << 17) |
							((u32)i1 << 8) | i0;
					u64 big = sc->pd0[i0 * 2u];
					u64 small = sc->pd0[i0 * 2u + 1u];
					int sap, bap;
					bool any_valid = false;
					struct gsp_verbatim_win *w;
					u32 s;
					bool win_dirty = false;
					bool win_deferred = false;
					bool win_pin_err = false;

					/* Hard skip host-private VA holes ([4,4.5) GiB and [1008,1009.5625) GiB). */
					if ((pde_index >= GSP_VERBATIM_RSVD_PDE_LO &&
					     pde_index <= GSP_VERBATIM_RSVD_PDE_HI) ||
					    (pde_index >= GSP_VERBATIM_RSVD_EXT_PDE_LO &&
					     pde_index <= GSP_VERBATIM_RSVD_EXT_PDE_HI)) {
						pd0_can_snap = false;
						if (vas->vgpu && vas->vgpu->is_wddm_guest &&
						    (big || small))
							pr_warn_ratelimited("vgsp-verbatim: WDDM guest PDE in host reserved hole pde=%u va=0x%llx big=0x%llx small=0x%llx\n",
									    pde_index,
									    (u64)pde_index << 21,
									    big, small);
						continue;
					}
					if (((u64)pde_index << 21) >=
					    host_va_limit) {
						pd0_can_snap = false;
						continue;
					}
					if (!big && !small)
						continue;

					{
						bool small_empty = !(small & 1ULL) &&
							(small & 0xfULL) != 0x8ULL &&
							verbatim_pde_ap(small) < 0;
						bool big_empty = !(big & 1ULL) &&
							(big & 0xfULL) != 0x8ULL &&
							verbatim_pde_ap(big) < 0;

					w = verbatim_vas_find_win(vas, pde_index);
					if (w && w->installed && small_empty) {
						/* Fast-path 1: unchanged 2 MiB huge leaf (1 compare). */
						if ((big & 1ULL) &&
						    w->fast_shape == 2u &&
						    w->fast_big == big) {
							if (!w->live) {
								w->live = true;
								vas->live_wins++;
							}
							w->gen = vas->sync_gen;
							win_seen++;
							pd0_fast_wins++;
							continue;
						}
						pd0_all_huge = false;
						/* Fast-path 2: unchanged 64 KiB leaf table (256 B compare). */
						if (!(big & 1ULL) &&
						    w->fast_shape == 3u &&
						    w->fast_big == big) {
							bap = verbatim_pde_ap(big);
							if (bap >= 0) {
								u64 tpa = verbatim_dual_pde_big_addr_ex(
									big,
									bap == (int)GSP_VERBATIM_AP_FB,
									is_v3);

								if (verbatim_pa_valid(tpa, bap)) {
									int cmp = -1;

									if ((is_gb10b || (vas->vgpu && vas->vgpu->is_wddm_guest)) &&
									    bap == (int)GSP_VERBATIM_AP_SYS)
										cmp = verbatim_pt_cache_cmp_locked(
											vas, tpa,
											w->fast_pt64k,
											sizeof(w->fast_pt64k));
									else if (bap == (int)GSP_VERBATIM_AP_FB)
										cmp = verbatim_pt_fb_cmp_locked(
											vas, tpa,
											w->fast_pt64k,
											sizeof(w->fast_pt64k));

									if (cmp == 0 ||
									    (cmp < 0 &&
									     !verbatim_guest_read_locked(
										vas->vgpu, vas, tpa,
										(u32)bap,
										sc->pt64k,
										sizeof(sc->pt64k),
										true) &&
									     memcmp(w->fast_pt64k,
										    sc->pt64k,
										    sizeof(sc->pt64k)) == 0)) {
										if (!w->live) {
											w->live = true;
											vas->live_wins++;
										}
										w->gen = vas->sync_gen;
										win_seen++;
										pd0_fast_wins++;
										continue;
									}
								}
							}
						}
					} else if (w && w->installed &&
						   big_empty &&
						   !(small & 1ULL) &&
						   w->fast_shape == 4u &&
						   w->fast_big == small) {
						pd0_all_huge = false;
						/* Fast-path 3: unchanged 4 KiB leaf table (4 KiB direct compare). */
						sap = verbatim_pde_ap(small);
						if (sap >= 0) {
							u64 tpa = verbatim_entry_addr_ex(
								small,
								sap == (int)GSP_VERBATIM_AP_FB,
								is_v3);
							int cmp = -1;

							if (tpa && (is_gb10b || (vas->vgpu && vas->vgpu->is_wddm_guest)) &&
							    sap == (int)GSP_VERBATIM_AP_SYS)
								cmp = verbatim_pt_cache_cmp_locked(
									vas, tpa,
									w->guest_pte,
									sizeof(w->guest_pte));
							else if (tpa && sap == (int)GSP_VERBATIM_AP_FB)
								cmp = verbatim_pt_fb_cmp_locked(
									vas, tpa,
									w->guest_pte,
									sizeof(w->guest_pte));

							if (cmp == 0) {
								if (!w->live) {
									w->live = true;
									vas->live_wins++;
								}
								w->gen = vas->sync_gen;
								win_seen++;
								pd0_fast_wins++;
								continue;
							}
						}
					}

					pd0_can_snap = false;
					pd0_all_huge = false;
					memset(sc->eff_pte, 0,
					       sizeof(sc->eff_pte));

					/* Shape A: 4 KiB small leaf table. */
					sap = verbatim_pde_ap(small);
					if (!(small & 1ULL) && sap >= 0) {
						u64 tpa = verbatim_entry_addr_ex(
							small,
							sap == (int)GSP_VERBATIM_AP_FB,
							is_v3);

						if (verbatim_pa_valid(tpa, sap) &&
						    !verbatim_guest_read_locked(
							vas->vgpu, vas, tpa,
							(u32)sap, sc->pt4k,
							sizeof(sc->pt4k),
							true)) {
							for (s = 0; s < 512u; s++) {
								if (sc->pt4k[s] & 1ULL) {
									sc->eff_pte[s] = sc->pt4k[s];
									any_valid = true;
								} else if (verbatim_pte_is_sparse(sc->pt4k[s], is_v3)) {
									/* Sparse PTE (VALID=0, VOL/PCF_SPARSE=1). */
									sc->eff_pte[s] = 0x8ULL;
									any_valid = true;
								}
							}
						}
					}

					/* Shape B: 2 MiB huge leaf in big half. */
					if (big & 1ULL) {
						for (s = 0; s < 512u; s++) {
							if (!sc->eff_pte[s]) {
								sc->eff_pte[s] =
									verbatim_synth_4k_pte_ex(big, s, is_v3);
								any_valid = true;
							}
						}
					} else if ((big & 0xfULL) == 0x8ULL ||
						   (small & 0xfULL) == 0x8ULL) {
						/* 2 MiB sparse PDE (VALID=0, AP=INVALID, VOL_BIG or VOL_SMALL=1). */
						for (s = 0; s < 512u; s++) {
							if (!sc->eff_pte[s]) {
								sc->eff_pte[s] = 0x8ULL;
								any_valid = true;
							}
						}
					} else {
						/* Shape C: 64 KiB big leaf table. */
						bap = verbatim_pde_ap(big);
						if (bap >= 0) {
							u64 tpa = verbatim_dual_pde_big_addr_ex(
								big,
								bap == (int)GSP_VERBATIM_AP_FB,
								is_v3);

							if (verbatim_pa_valid(tpa, bap) &&
							    !verbatim_guest_read_locked(
								vas->vgpu, vas, tpa,
								(u32)bap,
								sc->pt64k,
								sizeof(sc->pt64k),
								true)) {
								u32 k, j;

								for (k = 0; k < 32u; k++) {
									u64 bp = sc->pt64k[k];

									if (bp & 1ULL) {
										for (j = 0; j < 16u; j++) {
											s = k * 16u + j;
											if (!sc->eff_pte[s]) {
												sc->eff_pte[s] =
													verbatim_synth_4k_pte_ex(bp, j, is_v3);
												any_valid = true;
											}
										}
									} else if (verbatim_pte_is_sparse(bp, is_v3)) {
										/* Sparse 64 KiB PTE (VALID=0, VOL/PCF_SPARSE=1). */
										for (j = 0; j < 16u; j++) {
											s = k * 16u + j;
											if (!sc->eff_pte[s]) {
												sc->eff_pte[s] = 0x8ULL;
												any_valid = true;
											}
										}
									}
								}
							}
						}
					}

					if (!any_valid) {
						if (vas->vgpu &&
						    vas->vgpu->is_wddm_guest &&
						    ((big & ~0x20ULL) || small)) {
							static u32 wddm_pde_skip_log;

							if (wddm_pde_skip_log < 16u) {
								wddm_pde_skip_log++;
								pr_info("vgsp-verbatim: WDDM-PDE-SKIP hc=0x%x hVas=0x%x pde=%u va=0x%llx big=0x%llx small=0x%llx\n",
									vas->h_client,
									vas->h_vaspace,
									pde_index,
									(u64)pde_index << 21,
									big, small);
							}
						}
						continue;
					}

					if (w) {
						if (!w->live) {
							w->live = true;
							vas->live_wins++;
						}
						w->gen = vas->sync_gen;
						win_seen++;
						if (w->installed &&
						    memcmp(w->guest_pte,
							   sc->eff_pte,
							   sizeof(sc->eff_pte)) == 0) {
							if (small_empty && (big & 1ULL)) {
								w->fast_shape = 2u;
								w->fast_big = big;
							} else if (small_empty && !(big & 1ULL) &&
								   verbatim_pde_ap(big) >= 0) {
								w->fast_shape = 3u;
								w->fast_big = big;
								memcpy(w->fast_pt64k, sc->pt64k,
								       sizeof(sc->pt64k));
							} else if (big_empty &&
								   small && !(small & 1ULL) &&
								   sap >= 0 &&
								   memcmp(sc->pt4k, w->guest_pte,
									  sizeof(sc->pt4k)) == 0) {
								w->fast_shape = 4u;
								w->fast_big = small;
							} else {
								w->fast_shape = 0u;
							}
							continue;
						}
					} else {
						if (vas->nwins >= win_cap) {
							pr_warn_once("vgsp-verbatim: VAS hc=0x%x hVas=0x%x hit window cap %u\n",
								     vas->h_client,
								     vas->h_vaspace,
								     win_cap);
							continue;
						}
						w = kvzalloc(sizeof(*w), GFP_KERNEL);
						if (!w)
							continue;
						if (!is_gb10b &&
						    gsp_phys_hw_pt_alloc(&w->pt)) {
							kvfree(w);
							continue;
						}
						w->pde_index = pde_index;
						w->gen = vas->sync_gen;
						w->live = true;
						hash_add(vas->win_ht, &w->node,
							 pde_index);
						vas->nwins++;
						vas->live_wins++;
						win_seen++;
					}

#ifdef CONFIG_VFIO_VGSP_EXP_KV_ISOLATION
					if (vas->kv)
						kv_changed_locked(vas, w, sc->eff_pte);
#endif
					/*
					 * GB10B 2 MiB huge-leaf path: if an existing huge
					 * window changed while lanes are inflight, split it
					 * atomically into a live 4 KiB PT so live pages stay
					 * mapped and the 4 KiB loop honors defer_unmap without
					 * ever clearing PD0 mid-walk. Otherwise demote and
					 * re-map as one 2 MiB SMMUv3 sg_table when eligible.
					 */
					if (is_gb10b && w->gb10b_huge &&
					    !verbatim_gb10b_prepare_huge_change_locked(
						    vas, w, defer_unmap))
						continue;
					if (is_gb10b && !w->installed &&
					    !w->gb10b_batch_pinned) {
						int hrc = verbatim_gb10b_try_map_huge_win(
								vas, w, sc->eff_pte);

						if (!hrc) {
							pinned_now += 512u;
							w->pte_hash = verbatim_hash_ptes(w->guest_pte);
							if (small_empty && (big & 1ULL)) {
								w->fast_shape = 2u;
								w->fast_big = big;
							} else if (small_empty && !(big & 1ULL) &&
								   verbatim_pde_ap(big) >= 0) {
								w->fast_shape = 3u;
								w->fast_big = big;
								memcpy(w->fast_pt64k, sc->pt64k,
								       sizeof(sc->pt64k));
							} else if (big_empty && small && !(small & 1ULL) &&
								   sap >= 0 &&
								   memcmp(sc->pt4k, w->guest_pte,
									  sizeof(sc->pt4k)) == 0) {
								w->fast_shape = 4u;
								w->fast_big = small;
							} else {
								w->fast_shape = 0u;
							}
							if (n_new_ops < win_cap) {
								if (n_new_ops < ARRAY_SIZE(added_va))
									added_va[n_new_ops] = (u64)w->pde_index << 21;
								if (!n_new_ops) {
									first_added_pde = w->pde_index;
									first_added_va = (u64)w->pde_index << 21;
								}
								sc->new_ops[n_new_ops].pde_index = w->pde_index;
								sc->new_ops[n_new_ops].pt_dma = 0;
								sc->new_ops[n_new_ops].pt_va = NULL;
								sc->new_ops[n_new_ops].leaf_ptes = NULL;
								sc->new_ops[n_new_ops].huge_pte = w->huge_pte;
								sc->new_ops[n_new_ops].done = false;
								sc->new_wins[n_new_ops] = w;
								n_new_ops++;
							}
							continue;
						}
						/*
						 * On GB10B, a single contiguous 2 MiB huge leaf
						 * (PD0.big VALID=1) whose IOVA is not VFIO-mapped
						 * yet (e.g. stale PTE after guest dma_unmap) fails
						 * batch-pin with -ENOENT. Fail fast in 1 probe
						 * instead of looping 512x calling vfio_pin_pages,
						 * keeping fast_shape=0 so any future remap binds
						 * immediately on the next sync.
						 */
						if (hrc == -ENOENT && small_empty &&
						    (big & 1ULL) && !w->pinned_pa_max) {
							pin_errs++;
							w->fast_shape = 0u;
							continue;
						}
					}

					/* Lazy 4 KiB PT allocation on GB10B when huge-leaf is ineligible. */
					if (!w->pt.va && gsp_phys_hw_pt_alloc(&w->pt))
						continue;

					/*
					 * Batch-promote eligible guest VIDMEM blocks in
					 * this 2 MiB window to real physical host GDDR6
					 * before installing leaf PTEs (Turing only; GB10B
					 * is 0FB coherent unified memory).
					 */
					if (!is_gb10b)
						verbatim_fb_prepromote_win_locked(
							vas, sc->eff_pte,
							allow_promote);

					if (is_gb10b && w->gb10b_batch_pinned &&
					    verbatim_gb10b_convert_batch_pins_to_4k_locked(
						    vas, w))
						continue;

					for (s = 0; s < 512u; s++) {
						u64 e = sc->eff_pte[s];
						u32 gap, kind;
						u64 g_pa, hpa = 0;
						dma_addr_t dev_dma = 0;
						struct page *pg = NULL;
						bool slot_live = w->pinned[s] ||
							(w->pinned_ap[s] ==
							 GSP_VERBATIM_AP_GDDR6);
						int prc;

						if (e == w->guest_pte[s])
							continue;

						if (!e) {
							/*
							 * Never shoot down a live host PTE while
							 * a sibling GR/CE lane on this VAS is
							 * still executing on the physical GPU:
							 * keep the old mapping pinned until all
							 * lanes on this VAS retire.
							 */
							if (defer_unmap && slot_live) {
								WRITE_ONCE(vas->unmap_deferred, true);
								win_deferred = true;
								continue;
							}
							if (w->pinned[s]) {
								verbatim_unpin_push(vas,
									&unpins,
									w->pinned[s],
									w->pinned_dma[s],
									w->pinned_pa[s],
									w->pinned_ap[s]);
								w->pinned[s] = NULL;
								w->pinned_dma[s] = 0;
								w->pinned_pa[s] = 0;
								w->pinned_ap[s] = 0;
							} else if (w->pinned_ap[s] == GSP_VERBATIM_AP_GDDR6) {
								verbatim_page_own_del(vas->vgpu,
									w->pinned_pa[s],
									GSP_VERBATIM_AP_FB);
								w->pinned_pa[s] = 0;
								w->pinned_ap[s] = 0;
							}
							w->guest_pte[s] = 0;
							w->host_pte[s] = 0;
							win_dirty = true;
							continue;
						}

						if (!(e & 1ULL) && (e & 0x8ULL)) {
							/*
							 * Sparse PTE (VALID=0, VOL/PCF_SPARSE=1):
							 * reads return 0, writes drop silently with
							 * no MMU fault. Used by Vulkan sparse/null
							 * descriptors (e.g. DXVK/Half-Life 2).
							 */
							if (defer_unmap && slot_live) {
								WRITE_ONCE(vas->unmap_deferred, true);
								win_deferred = true;
								continue;
							}
							if (w->pinned[s]) {
								verbatim_unpin_push(vas,
									&unpins,
									w->pinned[s],
									w->pinned_dma[s],
									w->pinned_pa[s],
									w->pinned_ap[s]);
								w->pinned[s] = NULL;
								w->pinned_dma[s] = 0;
								w->pinned_pa[s] = 0;
								w->pinned_ap[s] = 0;
							} else if (w->pinned_ap[s] == GSP_VERBATIM_AP_GDDR6) {
								verbatim_page_own_del(vas->vgpu,
									w->pinned_pa[s],
									GSP_VERBATIM_AP_FB);
								w->pinned_pa[s] = 0;
								w->pinned_ap[s] = 0;
							}
							w->guest_pte[s] = e;
							w->host_pte[s] = cpu_to_le64(0x8ULL);
							win_dirty = true;
							continue;
						}

						if (verbatim_pte_is_sked_reflected(e, is_v3)) {
							/*
							 * SKED reflected work-creation doorbell PTE
							 * (NV_MMU_PTE_KIND_SMSKED_MESSAGE = 0x0f;
							 * UVM_MAP_DYNAMIC_PARALLELISM_REGION / CUDA
							 * graph forkJoinScheduler / conditionalScheduler
							 * / CDP). Not backed by RAM/VRAM (PA == 0):
							 * install the exact architectural reflected PTE
							 * so SM REDG writes route straight to SKED.
							 */
							if (defer_unmap && slot_live) {
								WRITE_ONCE(vas->unmap_deferred, true);
								win_deferred = true;
								continue;
							}
							if (w->pinned[s]) {
								verbatim_unpin_push(vas,
									&unpins,
									w->pinned[s],
									w->pinned_dma[s],
									w->pinned_pa[s],
									w->pinned_ap[s]);
								w->pinned[s] = NULL;
								w->pinned_dma[s] = 0;
								w->pinned_pa[s] = 0;
								w->pinned_ap[s] = 0;
							} else if (w->pinned_ap[s] == GSP_VERBATIM_AP_GDDR6) {
								verbatim_page_own_del(vas->vgpu,
									w->pinned_pa[s],
									GSP_VERBATIM_AP_FB);
								w->pinned_pa[s] = 0;
								w->pinned_ap[s] = 0;
							}
							if (is_v3)
								w->host_pte[s] = cpu_to_le64(
									0x0f07ULL | (e & 0x00f8ULL));
							else
								w->host_pte[s] = cpu_to_le64(
									0x0f00000000000001ULL);
							w->guest_pte[s] = e;
							win_dirty = true;
							pr_info_once("vgsp-verbatim: mirrored SKED reflected PTE va=0x%llx guest=0x%016llx host=0x%016llx\n",
								     ((u64)pde_index << 21) + ((u64)s << 12),
								     (unsigned long long)e,
								     (unsigned long long)le64_to_cpu(w->host_pte[s]));
							continue;
						}

						gap = (u32)((e >> 1) & 3u);
						if (gap == 1u) {
							pr_warn_once("vgsp-verbatim: skipping PEER guest PTE at pde=%u slot=%u\n",
								     pde_index, s);
							if (defer_unmap && slot_live) {
								WRITE_ONCE(vas->unmap_deferred, true);
								win_deferred = true;
								continue;
							}
							if (w->pinned[s]) {
								verbatim_unpin_push(vas,
									&unpins,
									w->pinned[s],
									w->pinned_dma[s],
									w->pinned_pa[s],
									w->pinned_ap[s]);
								w->pinned[s] = NULL;
								w->pinned_dma[s] = 0;
								w->pinned_pa[s] = 0;
								w->pinned_ap[s] = 0;
							} else if (w->pinned_ap[s] == GSP_VERBATIM_AP_GDDR6) {
								verbatim_page_own_del(vas->vgpu,
									w->pinned_pa[s],
									GSP_VERBATIM_AP_FB);
								w->pinned_pa[s] = 0;
								w->pinned_ap[s] = 0;
							}
							w->guest_pte[s] = e;
							w->host_pte[s] = 0;
							win_dirty = true;
							continue;
						}

						if (is_gb10b) {
							if (gap == 0u) {
								g_pa = verbatim_entry_addr_ex(e, true, true);
								prc = -ENODEV;
							} else {
								g_pa = verbatim_entry_addr_ex(e, false, true);
								if (!g_pa) {
									/*
									 * Guest dummy/zero-PA sentinel PTE (e.g.
									 * e=0x0f on arm64 where RAM starts at 1 GiB):
									 * map as Blackwell sparse PTE (PCF_SPARSE=1)
									 * so reads return 0 without faulting or
									 * retrying pin_err on every submit.
									 */
									if (w->pinned[s]) {
										verbatim_unpin_push(vas,
											&unpins,
											w->pinned[s],
											w->pinned_dma[s],
											w->pinned_pa[s],
											w->pinned_ap[s]);
										w->pinned[s] = NULL;
										w->pinned_dma[s] = 0;
										w->pinned_pa[s] = 0;
										w->pinned_ap[s] = 0;
									}
									w->host_pte[s] = cpu_to_le64(0x8ULL);
									w->guest_pte[s] = e;
									win_dirty = true;
									continue;
								}
								prc = verbatim_gb10b_pin_and_map(
									vas->vgpu, g_pa,
									&dev_dma, &pg);
#ifdef CONFIG_VFIO_VGSP_EXP_KV_ISOLATION
								if (!prc && vgsp_exp_kv_isolation &&
								    xa_load(&kv_frames, page_to_pfn(pg))) {
									verbatim_gb10b_unmap_and_unpin(
										vas->vgpu, g_pa, dev_dma, pg);
									pg = NULL;
									prc = -EACCES;
								}
#endif
							}
						} else if (gap == 0u) {
							u64 host_fb_pa = 0;
							u8 *gblk = READ_ONCE(vas->vgpu->gddr6_blk);
							u32 gblk_cnt = READ_ONCE(vas->vgpu->gddr6_blk_count);
							u32 blk;

							g_pa = verbatim_entry_addr_ex(e, true, is_v3);
							blk = (u32)(g_pa >> GSP_GDDR6_BLK_SHIFT);
							if (g_pa >= gsp_phys_gddr6_min_off() &&
							    gblk && blk < gblk_cnt &&
							    READ_ONCE(vas->vgpu->gddr6_slice_valid) &&
							    READ_ONCE(gblk[blk]) == GDDR6_BLK_GDDR6 &&
							    !gsp_phys_gddr6_fb_pa(
								vas->vgpu->gddr6_slice_off,
								vas->vgpu->gddr6_slice_bytes,
								g_pa, &host_fb_pa)) {
								if (w->pinned[s]) {
									verbatim_unpin_push(vas,
										&unpins,
										w->pinned[s],
										w->pinned_dma[s],
										w->pinned_pa[s],
										w->pinned_ap[s]);
									w->pinned[s] = NULL;
									w->pinned_dma[s] = 0;
									w->pinned_pa[s] = 0;
									w->pinned_ap[s] = 0;
								} else if (w->pinned_ap[s] == GSP_VERBATIM_AP_GDDR6) {
									verbatim_page_own_del(vas->vgpu,
										w->pinned_pa[s],
										GSP_VERBATIM_AP_FB);
									w->pinned_pa[s] = 0;
									w->pinned_ap[s] = 0;
								}
								if (is_v3) {
									w->host_pte[s] = cpu_to_le64(
										0x1ULL |
										(e & 0x0f28ULL) |
										(host_fb_pa &
										 0x000000fffffff000ULL));
								} else {
									kind = verbatim_sanitize_kind(
										(u32)((e >> 56) & 0xffu));
									if (kind >= 0x01u && kind <= 0x05u)
										vas->has_z_kind = true;
									/*
									 * Turing/Ampere GMMU v2 VIDMEM leaf PTE:
									 * VALID=1, AP=0 (VIDMEM), preserve
									 * guest VOL(bit3)/PRIV(bit5)/RO(bit6).
									 */
									w->host_pte[s] = cpu_to_le64(
										0x1ULL |
										(e & 0x68ULL) |
										((host_fb_pa >> 12) << 8) |
										((u64)kind << 56));
								}
								w->guest_pte[s] = e;
								w->pinned[s] = NULL;
								w->pinned_dma[s] = 0;
								w->pinned_pa[s] = g_pa;
								w->pinned_ap[s] = (u8)GSP_VERBATIM_AP_GDDR6;
								verbatim_page_own_add(vas->vgpu,
									g_pa, GSP_VERBATIM_AP_FB);
								pinned_now++;
								win_dirty = true;
								continue;
							}
							prc = gsp_sema_fb_shadow_page_vgpu(
									vas->vgpu,
									g_pa,
									&hpa,
									&pg);
						} else {
							g_pa = verbatim_entry_addr_ex(e, false, is_v3);
							prc = gsp_phys_gpa_to_hpa_pin_vgpu(
									vas->vgpu,
									g_pa,
									&hpa,
									&pg);
						}
						if (prc || !pg) {
							pin_errs++;
							win_pin_err = true;
							pr_warn_ratelimited("vgsp-verbatim: pin_err hc=0x%x va=0x%llx gap=%u g_pa=0x%llx e=0x%016llx prc=%d\n",
									    vas->h_client,
									    ((u64)pde_index << 21) + ((u64)s << 12),
									    gap, g_pa, e, prc);
							if (defer_unmap && slot_live) {
								WRITE_ONCE(vas->unmap_deferred, true);
								win_deferred = true;
								continue;
							}
							if (w->pinned[s]) {
								verbatim_unpin_push(vas,
									&unpins,
									w->pinned[s],
									w->pinned_dma[s],
									w->pinned_pa[s],
									w->pinned_ap[s]);
								w->pinned[s] = NULL;
								w->pinned_dma[s] = 0;
								w->pinned_pa[s] = 0;
								w->pinned_ap[s] = 0;
							} else if (w->pinned_ap[s] == GSP_VERBATIM_AP_GDDR6) {
								verbatim_page_own_del(vas->vgpu,
									w->pinned_pa[s],
									GSP_VERBATIM_AP_FB);
								w->pinned_pa[s] = 0;
								w->pinned_ap[s] = 0;
							}
							w->guest_pte[s] = 0;
							w->host_pte[s] = 0;
							win_dirty = true;
							continue;
						}

						/*
						 * Pin succeeded: defer-unpin the old page
						 * strictly after Phase-2 TLB invalidate, and
						 * publish the replacement host PTE cleanly
						 * without ever writing a transient 0 into
						 * the live hardware PT.
						 */
						if (w->pinned[s]) {
							verbatim_unpin_push(vas,
								&unpins,
								w->pinned[s],
								w->pinned_dma[s],
								w->pinned_pa[s],
								w->pinned_ap[s]);
							w->pinned[s] = NULL;
							w->pinned_dma[s] = 0;
							w->pinned_pa[s] = 0;
							w->pinned_ap[s] = 0;
						} else if (w->pinned_ap[s] == GSP_VERBATIM_AP_GDDR6) {
							verbatim_page_own_del(vas->vgpu,
								w->pinned_pa[s],
								GSP_VERBATIM_AP_FB);
							w->pinned_pa[s] = 0;
							w->pinned_ap[s] = 0;
						}

						if (is_gb10b) {
							/*
							 * Blackwell GB10B 0FB GMMU v3 4K SYSMEM leaf PTE:
							 * preserve guest aperture, PCF [7:3], KIND [11:8],
							 * and ARM SMMUv3 IOVA [51:12].
							 */
							w->host_pte[s] = cpu_to_le64(
								verbatim_gb10b_pte_low12(e, false) |
								((u64)dev_dma &
								 0x000ffffffffff000ULL));
						} else if (is_v3) {
							/* Blackwell GB202 discrete PCIe VER3 SYSMEM leaf PTE */
							w->host_pte[s] = cpu_to_le64(
								verbatim_gb10b_pte_low12(e, false) |
								(hpa & 0x000ffffffffff000ULL));
						} else {
							kind = verbatim_sanitize_kind(
								(u32)((e >> 56) & 0xffu));
							if (kind >= 0x01u && kind <= 0x05u)
								vas->has_z_kind = true;
							w->host_pte[s] = cpu_to_le64(
								pte_low |
								(e & 0x60ULL) |
								((hpa >> 12) << 8) |
								((u64)kind << 56));
						}
						w->guest_pte[s] = e;
						w->pinned[s] = pg;
						w->pinned_dma[s] = dev_dma;
						w->pinned_pa[s] = g_pa;
						w->pinned_ap[s] = (gap == 0u) ?
							(u8)GSP_VERBATIM_AP_FB :
							(u8)GSP_VERBATIM_AP_SYS;
						if (!is_gb10b && !allow_promote &&
						    gap == 0u &&
						    gsp_phys_gddr6_enabled() &&
						    g_pa >= gsp_phys_gddr6_min_off() &&
						    !(vas->vgpu->is_wddm_guest &&
						      vas->h_vaspace == 0xff000870u)) {
							w->promote_pending = true;
							WRITE_ONCE(vas->promote_pending,
								   true);
						}
						if (w->pinned_ap[s] == GSP_VERBATIM_AP_SYS) {
							u64 pbase = g_pa & PAGE_MASK;

							if (!w->pinned_pa_max) {
								w->pinned_pa_min = pbase;
								w->pinned_pa_max = pbase + PAGE_SIZE;
							} else {
								if (pbase < w->pinned_pa_min)
									w->pinned_pa_min = pbase;
								if (pbase + PAGE_SIZE > w->pinned_pa_max)
									w->pinned_pa_max = pbase + PAGE_SIZE;
							}
						}
						verbatim_page_own_add(vas->vgpu,
							g_pa, w->pinned_ap[s]);
						pinned_now++;
						win_dirty = true;
					}

					w->pte_hash = verbatim_hash_ptes(w->guest_pte);
					if (win_deferred || win_pin_err) {
						/*
						 * At least one slot unmap was deferred or failed
						 * to pin (e.g. racing a guest dma_unmap/remap
						 * reusing the same IOVA); never snapshot sc->pt64k
						 * or arm fast_shape until every slot is cleanly
						 * mirrored.
						 */
						w->fast_shape = 0u;
					} else if (small_empty && (big & 1ULL)) {
						w->fast_shape = 2u;
						w->fast_big = big;
					} else if (small_empty && !(big & 1ULL) &&
						   verbatim_pde_ap(big) >= 0) {
						w->fast_shape = 3u;
						w->fast_big = big;
						memcpy(w->fast_pt64k, sc->pt64k,
						       sizeof(sc->pt64k));
					} else if (big_empty && small && !(small & 1ULL) &&
						   sap >= 0 &&
						   memcmp(sc->pt4k, w->guest_pte,
							  sizeof(sc->pt4k)) == 0) {
						w->fast_shape = 4u;
						w->fast_big = small;
					} else {
						w->fast_shape = 0u;
					}

					if (!w->installed) {
						bool any_host = !win_pin_err;

						if (!any_host) {
							for (s = 0; s < 512u; s++) {
								if (w->host_pte[s]) {
									any_host = true;
									break;
								}
							}
						}
						if (any_host && n_new_ops < win_cap) {
							if (n_new_ops <
							    ARRAY_SIZE(added_va))
								added_va[n_new_ops] =
									(u64)w->pde_index
									<< 21;
							if (!n_new_ops) {
								first_added_pde =
									w->pde_index;
								first_added_va =
									(u64)w->pde_index
									<< 21;
							}
							sc->new_ops[n_new_ops].pde_index = w->pde_index;
							sc->new_ops[n_new_ops].pt_dma = w->pt.dma;
							sc->new_ops[n_new_ops].pt_va = w->pt.va;
							sc->new_ops[n_new_ops].leaf_ptes = w->host_pte;
							sc->new_ops[n_new_ops].huge_pte = 0;
							sc->new_ops[n_new_ops].done = false;
							sc->new_wins[n_new_ops] = w;
							n_new_ops++;
						}
					} else if (win_dirty) {
						memcpy(w->pt.va, w->host_pte,
						       sizeof(w->host_pte));
						need_tlb_inval = true;
						dirty_wins++;
					}
					}
				}
				if (pd0_can_snap && pd0_fast_wins > 0) {
					if (!ps) {
						ps = kvzalloc(sizeof(*ps),
							      GFP_KERNEL);
						if (ps) {
							ps->pd0_key = pd0_key;
							hash_add(vas->pd0_snap_ht,
								 &ps->node,
								 pd0_key);
						}
					}
					if (ps) {
						ps->pd0_pa = pd0_pa;
						ps->win_count = pd0_fast_wins;
						ps->sync_gen = vas->sync_gen;
						ps->all_huge_2m = pd0_all_huge;
						memcpy(ps->snap, sc->pd0,
						       sizeof(ps->snap));
						ps->valid = true;
					}
				}
			}
		}
	}

	/*
	 * Handle vanished 2 MiB windows (entire guest subtree unmapped),
	 * ONLY when no lane on this VAS is in-flight and no guest-table read
	 * failed transiently during this pass.
	 */
	if (defer_unmap || read_incomplete) {
		if (read_incomplete || win_seen < vas->live_wins)
			WRITE_ONCE(vas->unmap_deferred, true);
	} else if (win_seen < vas->live_wins) {
		struct gsp_verbatim_win *w;
		u32 bkt, s;

		WRITE_ONCE(vas->unmap_deferred, false);
		hash_for_each(vas->win_ht, bkt, w, node) {
			bool had_any = false;

			if (!w->live || w->gen == vas->sync_gen ||
			    verbatim_pd0_snap_seen_locked(vas,
							  w->pde_index >> 8,
							  vas->sync_gen))
				continue;
#ifdef CONFIG_VFIO_VGSP_EXP_KV_ISOLATION
			if (vas->kv)
				kv_changed_locked(vas, w, NULL);
#endif
			w->live = false;
			if (vas->live_wins)
				vas->live_wins--;
			verbatim_pd0_snap_inval_locked(vas, w->pde_index >> 8);
			if (w->gb10b_huge) {
				verbatim_gb10b_demote_huge_win_locked(vas, w,
								      false);
				vanished++;
				continue;
			}
			if (w->gb10b_batch_pinned) {
				if (w->installed && w->pt.va) {
					memset(w->pt.va, 0, PAGE_SIZE);
					dma_wmb();
				}
				if (vas->hw_vas.active && vas->hw_vas.h_vas)
					gsp_phys_hw_tlb_invalidate(
						vas->hw_vas.h_vas);
				verbatim_gb10b_unmap_4k_batch_pinned(
					vas->vgpu, w, 0, U64_MAX);
				w->fast_shape = 0u;
				w->pte_hash = 0;
				vanished++;
				continue;
			}
			if (w->installed && w->pt.va) {
				memset(w->pt.va, 0, PAGE_SIZE);
				dma_wmb();
			}
			for (s = 0; s < 512u; s++) {
				if (w->pinned[s]) {
					verbatim_unpin_push(vas, &unpins,
							    w->pinned[s],
							    w->pinned_dma[s],
							    w->pinned_pa[s],
							    w->pinned_ap[s]);
					w->pinned[s] = NULL;
					w->pinned_dma[s] = 0;
					w->pinned_pa[s] = 0;
					w->pinned_ap[s] = 0;
					had_any = true;
				} else if (w->pinned_ap[s] == GSP_VERBATIM_AP_GDDR6) {
					verbatim_page_own_del(vas->vgpu,
							      w->pinned_pa[s],
							      GSP_VERBATIM_AP_FB);
					w->pinned_pa[s] = 0;
					w->pinned_ap[s] = 0;
					had_any = true;
				}
				if (w->guest_pte[s] || w->host_pte[s]) {
					w->guest_pte[s] = 0;
					w->host_pte[s] = 0;
					had_any = true;
				}
			}
			if (had_any) {
				w->fast_shape = 0u;
				w->pte_hash = 0;
				need_tlb_inval = true;
				vanished++;
			}
		}
	} else {
		WRITE_ONCE(vas->unmap_deferred, false);
	}

	/* ---- Phase 2: Commit new windows & invalidate host TLB ---- */
	if (n_new_ops > 0 && defer_unmap)
		need_tlb_inval = true;
	if (n_new_ops > 0 || need_tlb_inval) {
		u32 i;

		ret = gsp_phys_hw_vas_commit_ptes(vas->hw_vas.h_vas,
						  sc->new_ops, n_new_ops,
						  need_tlb_inval);
		for (i = 0; i < n_new_ops; i++) {
			if (sc->new_ops[i].done)
				sc->new_wins[i]->installed = true;
		}
	}

	/* ---- Phase 3: Deferred unpin strictly AFTER 0x80180c returns ---- */
	if (unpins.n) {
		if (ret && vas->hw_vas.active)
			gsp_phys_hw_tlb_invalidate(vas->hw_vas.h_vas);
		verbatim_unpin_flush(vas->vgpu, &unpins);
	}
	verbatim_unpin_free(&unpins);

	/*
	 * If Phase 1 promoted any SYSMEM blocks in this VAS to GDDR6, reconcile
	 * unchanged e == w->guest_pte[s] slots in already-installed windows now.
	 */
	if (!ret && !is_gb10b)
		verbatim_fb_reconcile_one_vas_locked(vas);

	vas->sync_count++;
	if (!ret) {
		vas->last_sync_start_ns = sync_start_ns;
		vas->last_sync_ns = ktime_get_ns();
		vas->synced_pte_gen = pte_gen_start;
	}
	vas->last_root_entries = root_entries;
	vas->last_added = n_new_ops;
	vas->last_seen = win_seen;
	vas->last_added_first_pde = first_added_pde;
	vas->last_added_first_va = first_added_va;
	memcpy(vas->last_added_va, added_va, sizeof(added_va));
	if ((n_new_ops || dirty_wins || vanished || pin_errs ||
	     READ_ONCE(gsp_phys_verbatim_debug) >= 1u) &&
	    vas->dbg_log < GSP_VERBATIM_DBG1_CAP) {
		vas->dbg_log++;
		pr_info("vgsp-verbatim: sync_vas hc=0x%x hVas=0x%x hostVas=0x%x nwins=%u new=%u dirty=%u vanished=%u pinned=%u pin_errs=%u inval=%u ret=%d\n",
			vas->h_client, vas->h_vaspace, vas->hw_vas.h_vas,
			vas->nwins, n_new_ops, dirty_wins, vanished,
			pinned_now, pin_errs, need_tlb_inval, ret);
	}

	return ret;
}

/*
 * Full-VAS mirror pass: the PDB walk above always stages every populated
 * 2 MiB window; the gsp_phys_verb_full_mirror knob selects the bounded
 * 256-window cap and this wrapper records how many windows were added and
 * the first added window's base VA so a live cycle can prove coverage of a
 * newly referenced CE operand window.  Caller holds vas->mirror_lock.
 */
/*
 * The guest can rebuild its page directory under the same VAS handle without
 * publishing a fresh VAS note.  Re-base to the newest parked directory that
 * still maps this lane's ring VA, otherwise the full mirror keeps walking a
 * stale root and never sees newly mapped CE operands.  Service-thread only.
 */
static void verbatim_vas_rebase_if_stale(struct gsp_verbatim_lane *lane)
{
	struct gsp_verbatim_vas *vas = lane->vas;
	u64 pdb = 0;
	u32 entries = 0;
	bool vidmem = false;

	if (!vas || !lane->guest_gpfifo_va ||
	    !READ_ONCE(gsp_phys_verb_full_mirror))
		return;
	if (!gsp_sema_service_vaspace_pdb_for_va(lane->vgpu, vas->h_vaspace,
						 lane->guest_gpfifo_va,
						 &pdb, &entries, &vidmem))
		return;
	if (!pdb || (pdb == vas->guest_pdb_pa &&
		     entries == vas->guest_pdb_entries))
		return;
	if (vas->rebase_log < 16u) {
		vas->rebase_log++;
		pr_info("vgsp-verbatim: PDB-REBASE hc=0x%x hVas=0x%x old=0x%llx/%u new=0x%llx/%u (%s)\n",
			vas->h_client, vas->h_vaspace, vas->guest_pdb_pa,
			vas->guest_pdb_entries, pdb, entries,
			vidmem ? "VID" : "SYS");
	}
#ifdef CONFIG_VFIO_VGSP_EXP_KV_ISOLATION
	if (vas->kv)
		WRITE_ONCE(vas->kv->invalid, true);
#endif
	vas->guest_pdb_pa = pdb;
	vas->guest_pdb_entries = entries;
	vas->guest_pdb_vidmem = vidmem;
	vas->last_sync_ns = 0;
}

static int verbatim_full_mirror_locked(struct gsp_verbatim_vas *vas,
				       const char *why,
				       struct gsp_verbatim_lane *lane)
{
	bool is_ce = lane && lane->is_ce;
	u32 slot = lane ? lane->slot : 0u;
	int ret;

	vas->last_added = 0;
	vas->last_added_first_pde = 0;
	vas->last_added_first_va = 0;
	memset(vas->last_added_va, 0, sizeof(vas->last_added_va));
	ret = gsp_phys_verbatim_sync_vas_locked(vas, false, true);
	if (!ret && READ_ONCE(gsp_phys_verb_full_mirror) &&
	    READ_ONCE(gsp_phys_verbatim_debug) >= 1u) {
		u32 *cap = is_ce ? &lane->ce_sync_log : &vas->fm_log;

		if (*cap < GSP_VERBATIM_DBG1_CAP) {
			(*cap)++;
			pr_info("vgsp-verbatim: FULL-MIRROR %s%s slot=%u hc=0x%x hVas=0x%x hostVas=0x%x nwins=%u added=%u seen=%u root_entries=%u root=%016llx,%016llx,%016llx,%016llx first_pde=%u first_va=0x%llx added_v=0x%llx,0x%llx,0x%llx,0x%llx\n",
				is_ce ? "CE " : "", why, slot, vas->h_client,
				vas->h_vaspace, vas->hw_vas.h_vas, vas->nwins,
				vas->last_added, vas->last_seen,
				vas->last_root_entries, vas->last_root_e[0],
				vas->last_root_e[1], vas->last_root_e[2],
				vas->last_root_e[3],
				vas->last_added_first_pde,
				vas->last_added_first_va,
				vas->last_added_va[0], vas->last_added_va[1],
				vas->last_added_va[2], vas->last_added_va[3]);
		}
	}
	return ret;
}

/*
 * ============================================================
 * VAS & Candidate Registry Helpers (under L1 verbatim_lock)
 * ============================================================
 */

static struct gsp_verbatim_vas *
verbatim_vas_find_direct_locked(struct nv_vgpu_device *vgpu, u32 h_client,
				u32 h_vaspace)
{
	struct gsp_verbatim_vas *vas;

	list_for_each_entry(vas, &verbatim_vas_list, list) {
		if (vas->dead || vas->vgpu != vgpu ||
		    vas->h_vaspace != h_vaspace)
			continue;
		if (h_client && vas->h_client != h_client)
			continue;
		return vas;
	}
	return NULL;
}

static struct gsp_verbatim_vas *
verbatim_vas_find_by_pdb_locked(struct nv_vgpu_device *vgpu, u64 pdb_pa,
				bool vidmem)
{
	struct gsp_verbatim_vas *vas;

	if (!pdb_pa)
		return NULL;
	list_for_each_entry(vas, &verbatim_vas_list, list) {
		if (vas->dead || vas->vgpu != vgpu)
			continue;
		if (vas->guest_pdb_pa == pdb_pa &&
		    vas->guest_pdb_vidmem == vidmem)
			return vas;
	}
	return NULL;
}

static struct gsp_verbatim_vas *
verbatim_vas_find_locked(struct nv_vgpu_device *vgpu, u32 h_client,
			 u32 h_vaspace)
{
	struct gsp_verbatim_vas *vas;
	u32 cur_c = h_client, cur_v = h_vaspace;
	u32 hop, i;

	vas = verbatim_vas_find_direct_locked(vgpu, h_client, h_vaspace);
	if (vas || !vgpu || !vgpu->is_wddm_guest || !h_vaspace)
		return vas;

	/* Follow WDDM DEV(0x80) hClientShare aliases to the shared owner VAS. */
	for (hop = 0; hop < 4u; hop++) {
		bool moved = false;

		for (i = 0; i < GSP_VERBATIM_MAX_VAS_ALIASES; i++) {
			const struct gsp_verbatim_vas_alias_ent *a =
				&verbatim_vas_aliases[i];

			if (a->vgpu != vgpu || a->dst_obj != cur_v)
				continue;
			if (cur_c && a->dst_client && a->dst_client != cur_c)
				continue;
			cur_c = a->src_client;
			cur_v = a->src_obj;
			moved = true;
			break;
		}
		if (!moved)
			break;
		vas = verbatim_vas_find_direct_locked(vgpu, cur_c, cur_v);
		if (!vas && cur_c)
			vas = verbatim_vas_find_direct_locked(vgpu, 0, cur_v);
		if (vas)
			return vas;
	}
	return NULL;
}

static u32 verbatim_active_vgpu_count_locked(struct nv_vgpu_device *include_vgpu)
{
	struct nv_vgpu_device *seen[32];
	struct gsp_verbatim_vas *vas;
	u32 n = 0, i, j;

	if (include_vgpu)
		seen[n++] = include_vgpu;

	for (i = 0; i < GSP_VERBATIM_MAX_LANES; i++) {
		struct nv_vgpu_device *v = verbatim_lanes[i].vgpu;
		bool dup = false;

		if (verbatim_lanes[i].state == VERBATIM_LANE_FREE || !v)
			continue;
		for (j = 0; j < n; j++) {
			if (seen[j] == v) {
				dup = true;
				break;
			}
		}
		if (!dup && n < ARRAY_SIZE(seen))
			seen[n++] = v;
	}
	list_for_each_entry(vas, &verbatim_vas_list, list) {
		struct nv_vgpu_device *v = vas->vgpu;
		bool dup = false;

		if (vas->dead || !v)
			continue;
		for (j = 0; j < n; j++) {
			if (seen[j] == v) {
				dup = true;
				break;
			}
		}
		if (!dup && n < ARRAY_SIZE(seen))
			seen[n++] = v;
	}
	return n;
}

static u32 verbatim_vgpu_hw_lanes_locked(struct nv_vgpu_device *vgpu, bool is_ce)
{
	u32 i, cnt = 0;

	for (i = 0; i < GSP_VERBATIM_MAX_LANES; i++) {
		const struct gsp_verbatim_lane *l = &verbatim_lanes[i];

		if (l->state == VERBATIM_LANE_FREE || l->vgpu != vgpu ||
		    l->is_ce != is_ce ||
		    l->hw_slot == GSP_VERBATIM_HW_SLOT_NONE)
			continue;
		cnt++;
	}
	return cnt;
}

static u32 verbatim_vgpu_vas_count_locked(struct nv_vgpu_device *vgpu)
{
	struct gsp_verbatim_vas *vas;
	u32 cnt = 0;

	list_for_each_entry(vas, &verbatim_vas_list, list) {
		if (!vas->dead && vas->vgpu == vgpu)
			cnt++;
	}
	return cnt;
}

static struct gsp_verbatim_vas *
verbatim_vas_upsert_locked(struct nv_vgpu_device *vgpu, u32 h_client,
			   u32 h_vaspace, u64 pdb_pa, u32 num_entries,
			   bool vidmem)
{
	struct gsp_verbatim_vas *vas;

	vas = verbatim_vas_find_direct_locked(vgpu, h_client, h_vaspace);
	if (vas) {
#ifdef CONFIG_VFIO_VGSP_EXP_KV_ISOLATION
		if (vas->kv && (pdb_pa != vas->guest_pdb_pa ||
				num_entries != vas->guest_pdb_entries ||
				vidmem != vas->guest_pdb_vidmem))
			WRITE_ONCE(vas->kv->invalid, true);
#endif
		vas->guest_pdb_pa = pdb_pa;
		vas->guest_pdb_entries = num_entries;
		vas->guest_pdb_vidmem = vidmem;
		vas->last_sync_ns = 0;
		return vas;
	}
	if (verbatim_vas_count >= GSP_VERBATIM_MAX_VAS) {
		pr_warn_once("vgsp-verbatim: tracked guest VAS table full (%u)\n",
			     GSP_VERBATIM_MAX_VAS);
		return NULL;
	}
	if (READ_ONCE(gsp_phys_verbatim_tenant_quota)) {
		u32 nv = verbatim_active_vgpu_count_locked(vgpu);

		if (nv > 1u) {
			u32 quota = max_t(u32, 4u, GSP_VERBATIM_MAX_VAS / nv);

			if (verbatim_vgpu_vas_count_locked(vgpu) >= quota) {
				pr_warn_ratelimited("vgsp-verbatim: tenant VAS quota reached (%u/%u across %u vGPUs) for hc=0x%x hVas=0x%x\n",
						    quota, GSP_VERBATIM_MAX_VAS,
						    nv, h_client, h_vaspace);
				return NULL;
			}
		}
	}
	/*
	 * struct gsp_verbatim_vas embeds win_ht/pt_cache_ht/pd0_snap_ht
	 * (~168 KiB -> order-6 under kmalloc). Use kvzalloc() so host
	 * memory fragmentation never fails VAS creation with -ENOMEM.
	 */
	vas = kvzalloc(sizeof(*vas), GFP_KERNEL);
	if (!vas)
		return NULL;
	kref_init(&vas->ref);
	mutex_init(&vas->mirror_lock);
	hash_init(vas->win_ht);
	hash_init(vas->pt_cache_ht);
	hash_init(vas->pd0_snap_ht);
	vas->vgpu = vgpu;
	vas->h_client = h_client;
	vas->h_vaspace = h_vaspace;
	vas->guest_pdb_pa = pdb_pa;
	vas->guest_pdb_entries = num_entries;
	vas->guest_pdb_vidmem = vidmem;
	list_add_tail(&vas->list, &verbatim_vas_list);
	verbatim_vas_count++;
	atomic_inc(&verbatim_state_refs);
	return vas;
}

static struct gsp_verbatim_cand *
verbatim_cand_find_locked(struct nv_vgpu_device *vgpu, u32 h_client,
			  u32 h_channel)
{
	u32 i;

	for (i = 0; i < GSP_VERBATIM_MAX_CANDS; i++) {
		struct gsp_verbatim_cand *c = &verbatim_cands[i];

		if (!c->used || c->vgpu != vgpu || c->h_channel != h_channel)
			continue;
		if (h_client && c->h_client != h_client)
			continue;
		return c;
	}
	return NULL;
}

static struct gsp_verbatim_lane *
verbatim_lane_find_locked(struct nv_vgpu_device *vgpu, u32 h_client,
			  u32 h_channel)
{
	u32 i;

	for (i = 0; i < GSP_VERBATIM_MAX_LANES; i++) {
		struct gsp_verbatim_lane *l = &verbatim_lanes[i];

		if (l->state == VERBATIM_LANE_FREE || l->vgpu != vgpu ||
		    l->h_channel != h_channel)
			continue;
		if (h_client && l->h_client != h_client)
			continue;
		return l;
	}
	return NULL;
}

static void verbatim_lane_unpin_userd_locked(struct gsp_verbatim_lane *lane)
{
	struct nv_vgpu_device *vgpu = lane->vgpu;

	if (!lane->userd_pin_page)
		return;
	if (vgpu) {
		verbatim_page_own_del(vgpu, lane->userd_pin_gpa,
				      GSP_VERBATIM_AP_LANE);
		vfio_unpin_pages(&vgpu->vfio_dev,
				 (dma_addr_t)lane->userd_pin_gpa, 1);
		atomic_dec(&verbatim_gb10b_pinned_pages);
	}
	lane->userd_pin_page = NULL;
	lane->userd_pin_gpa = 0;
}

static void verbatim_lane_unpin_ring_locked(struct gsp_verbatim_lane *lane)
{
	struct nv_vgpu_device *vgpu = lane->vgpu;
	u32 i;

	if (!lane->ring_pin_n)
		return;
	for (i = 0; i < lane->ring_pin_n && i < GSP_VERBATIM_RING_PIN_MAX; i++) {
		if (!lane->ring_pin_pages[i])
			continue;
		if (vgpu) {
			verbatim_page_own_del(vgpu, lane->ring_pin_gpas[i],
					      GSP_VERBATIM_AP_LANE);
			vfio_unpin_pages(&vgpu->vfio_dev,
					 (dma_addr_t)lane->ring_pin_gpas[i], 1);
			atomic_dec(&verbatim_gb10b_pinned_pages);
		}
		lane->ring_pin_pages[i] = NULL;
		lane->ring_pin_gpas[i] = 0;
	}
	lane->ring_pin_n = 0;
}

static u32 verbatim_lane_unpin_range_locked(struct gsp_verbatim_lane *lane,
					    u64 iova, u64 end)
{
	u32 unpinned = 0;
	u32 i;

	if (lane->userd_pin_page &&
	    lane->userd_pin_gpa >= iova && lane->userd_pin_gpa < end) {
		verbatim_lane_unpin_userd_locked(lane);
		unpinned++;
	}
	for (i = 0; i < lane->ring_pin_n && i < GSP_VERBATIM_RING_PIN_MAX; i++) {
		if (lane->ring_pin_pages[i] &&
		    lane->ring_pin_gpas[i] >= iova &&
		    lane->ring_pin_gpas[i] < end) {
			/* Drop whole ring pin set so next read re-walks cleanly. */
			unpinned += lane->ring_pin_n;
			verbatim_lane_unpin_ring_locked(lane);
			break;
		}
	}
	return unpinned;
}

static int verbatim_lane_userd_read32(struct gsp_verbatim_lane *lane,
				      u64 base_pa, u32 as, u32 off, u32 *val)
{
	struct nv_vgpu_device *vgpu = lane->vgpu;

	if (vgpu && !vgsp_is_host_client(vgpu) && vgpu->is_gb10b &&
	    as == GSP_VERBATIM_AP_SYS &&
	    atomic_read(&vgpu->vfio_dev_open_count) > 0) {
		u64 addr = base_pa + off;
		u64 pg_gpa = addr & ~0xfffULL;
		u32 pg_off = (u32)(addr & 0xfffu);

		if (pg_gpa && pg_off + 4u <= PAGE_SIZE) {
			if (lane->userd_pin_page &&
			    lane->userd_pin_gpa != pg_gpa)
				verbatim_lane_unpin_userd_locked(lane);
			if (!lane->userd_pin_page) {
				struct page *pg = NULL;
				int n = vfio_pin_pages(&vgpu->vfio_dev,
						       (dma_addr_t)pg_gpa, 1,
						       IOMMU_READ | IOMMU_WRITE,
						       &pg);
				if (n == 1 && pg) {
					lane->userd_pin_page = pg;
					lane->userd_pin_gpa = pg_gpa;
					verbatim_page_own_add(vgpu, pg_gpa,
							      GSP_VERBATIM_AP_LANE);
					atomic_inc(&verbatim_gb10b_pinned_pages);
				}
			}
			if (lane->userd_pin_page) {
				void *k = kmap_local_page(lane->userd_pin_page);

				*val = le32_to_cpu(READ_ONCE(
					*(const __le32 *)((const u8 *)k + pg_off)));
				kunmap_local(k);
				return 0;
			}
		}
	}
	return gsp_sema_service_guest_read(vgpu, base_pa + off, as,
					   val, sizeof(*val));
}

static int verbatim_lane_userd_write32(struct gsp_verbatim_lane *lane,
				       u64 base_pa, u32 as, u32 off, u32 val)
{
	struct nv_vgpu_device *vgpu = lane->vgpu;

	if (vgpu && vgpu->is_gb10b && as == GSP_VERBATIM_AP_SYS &&
	    lane->userd_pin_page) {
		u64 addr = base_pa + off;
		u64 pg_gpa = addr & ~0xfffULL;
		u32 pg_off = (u32)(addr & 0xfffu);

		if (pg_gpa == lane->userd_pin_gpa && pg_off + 4u <= PAGE_SIZE) {
			void *k = kmap_local_page(lane->userd_pin_page);

			WRITE_ONCE(*(__le32 *)((u8 *)k + pg_off),
				   cpu_to_le32(val));
			kunmap_local(k);
			return 0;
		}
	}
	return gsp_sema_service_guest_write(vgpu, base_pa + off, as,
					    &val, sizeof(val));
}

static void verbatim_lane_teardown_locked(struct gsp_verbatim_lane *lane)
{
	struct gsp_verbatim_vas *vas;
	u32 slot = lane->slot;

	if (lane->state == VERBATIM_LANE_FREE)
		return;
#ifdef CONFIG_VFIO_VGSP_EXP_KV_ISOLATION
	kv_lane_lost(lane);
#endif

	/*
	 * If this GR0 lane owns a shared host TSG/ContextShare, tear down any
	 * sibling lanes that joined it FIRST so h_tsg is freed strictly after
	 * all child channels.
	 */
	if (!lane->is_ce && !lane->hw.shared_tsg && lane->hw.h_tsg) {
		u32 oi;
		u32 owner_tsg = lane->hw.h_tsg;

		for (oi = 0; oi < GSP_VERBATIM_MAX_GR_LANES; oi++) {
			struct gsp_verbatim_lane *o = &verbatim_lanes[oi];

			if (o == lane || o->state == VERBATIM_LANE_FREE ||
			    o->is_ce || !o->hw.shared_tsg ||
			    o->hw.h_tsg != owner_tsg)
				continue;
			verbatim_lane_teardown_locked(o);
		}
	}

	verbatim_lane_set_inflight(lane, false);
	WRITE_ONCE(lane->burst_active, false);
	lane->ce_cov_pending = false;

	pr_info("vgsp-verbatim: tearing down %s lane slot=%u eng=%u hc=0x%x hChan=0x%x state=%d batches=%llu entries=%llu\n",
		lane->is_ce ? "CE" : "GR", slot,
		lane->is_ce ? lane->ce_engine_type : lane->raw_engine_type,
		lane->h_client, lane->h_channel, lane->state,
		lane->batches_submitted, lane->entries_submitted);

	/*
	 * Keep verbatim_exempt[slot] armed throughout synchronous host RM
	 * teardown (TSG PREEMPT + GSP_RM_FREE + VAS unpin, which may sleep)
	 * and never flip ch->verbatim_gl back to false on a dying channel:
	 * FREE already removed the service channel, and holding the
	 * exemption guarantees the legacy software pump/rebuild path cannot
	 * grab a single entry during teardown.
	 */
	if (lane->hw_slot != GSP_VERBATIM_HW_SLOT_NONE) {
		if (lane->is_ce) {
			gsp_phys_hw_ce_lane_destroy(&lane->hw);
			if (lane->hw_slot < GSP_VERBATIM_HW_CE_MAX)
				clear_bit(lane->hw_slot, verbatim_ce_hw_slots);
		} else {
			gsp_phys_hw_lane_destroy(&lane->hw);
			if (lane->hw_slot < GSP_VERBATIM_HW_GR_MAX)
				clear_bit(lane->hw_slot, verbatim_gr_hw_slots);
		}
		lane->hw_slot = GSP_VERBATIM_HW_SLOT_NONE;
	}

	vas = lane->vas;
	lane->vas = NULL;
	if (vas) {
		mutex_lock(&vas->mirror_lock);
		if (lane->va_slot != GSP_VERBATIM_HW_SLOT_NONE) {
			if (lane->is_ce && lane->va_slot < GSP_VERBATIM_CE_VA_SLOTS)
				clear_bit(lane->va_slot, vas->ce_va_slots);
			else if (!lane->is_ce &&
				 lane->va_slot < GSP_VERBATIM_GR_VA_SLOTS)
				clear_bit(lane->va_slot, vas->gr_va_slots);
			lane->va_slot = GSP_VERBATIM_HW_SLOT_NONE;
		}
		if (vas->lane_refs > 0)
			vas->lane_refs--;
		if (vas->lane_refs == 0)
			verbatim_vas_mirror_teardown_locked(vas);
		mutex_unlock(&vas->mirror_lock);
		kref_put(&vas->ref, verbatim_vas_release);
	}

	verbatim_exempt_clear(slot);

	WRITE_ONCE(lane->guest_userd_latched, false);
	verbatim_lane_unpin_userd_locked(lane);
	verbatim_lane_unpin_ring_locked(lane);
	kvfree(lane->ring_shadow);
	kvfree(lane->batch_buf);
	memset(lane, 0, sizeof(*lane));
	lane->slot = slot;
	atomic_dec(&verbatim_state_refs);
}

/*
 * ============================================================
 * Guest RM Hooks (called on gsp_emu_%u thread, zero locks held)
 * ============================================================
 */

void gsp_phys_verbatim_vas_note(struct nv_vgpu_device *vgpu, u32 h_client,
				u32 h_vaspace, u64 pdb_pa, u32 num_entries,
				bool vidmem)
{
	struct gsp_verbatim_vas *vas;
	u32 i;

	if (!READ_ONCE(gsp_phys_verbatim_gl) || !vgpu || !h_vaspace ||
	    !pdb_pa || !num_entries)
		return;

	atomic64_inc(&verbatim_pte_gen);

	mutex_lock(&verbatim_lock);
	vas = verbatim_vas_upsert_locked(vgpu, h_client, h_vaspace, pdb_pa,
					 num_entries, vidmem);
	/*
	 * Propagate SET_PAGE_DIRECTORY / COPY_SERVER_PDES across DUP_OBJECT
	 * VAS aliases in both directions (e.g. UVM 0xcaf0004c <-> CUDA user
	 * 0x5c000007). On Windows WDDM, aliased channel clients resolve
	 * dynamically to the single owner VAS via verbatim_vas_find_locked(),
	 * avoiding N duplicate host hw_vas mirrors for the same guest PDB.
	 */
	if (!vgpu->is_wddm_guest) {
		for (i = 0; i < GSP_VERBATIM_MAX_VAS_ALIASES; i++) {
			const struct gsp_verbatim_vas_alias_ent *a =
				&verbatim_vas_aliases[i];

			if (a->vgpu != vgpu)
				continue;
			if (a->dst_obj == h_vaspace &&
			    (!h_client || !a->dst_client ||
			     a->dst_client == h_client))
				verbatim_vas_upsert_locked(vgpu, a->src_client,
							   a->src_obj, pdb_pa,
							   num_entries, vidmem);
			else if (a->src_obj == h_vaspace &&
				 (!h_client || !a->src_client ||
				  a->src_client == h_client))
				verbatim_vas_upsert_locked(vgpu, a->dst_client,
							   a->dst_obj, pdb_pa,
							   num_entries, vidmem);
		}
	}
	mutex_unlock(&verbatim_lock);

	if (vas && READ_ONCE(gsp_phys_verbatim_debug) >= 1u)
		pr_info("vgsp-verbatim: VAS note hc=0x%x hVas=0x%x pdb=0x%llx entries=%u %s\n",
			h_client, h_vaspace, pdb_pa, num_entries,
			vidmem ? "VID" : "SYS");
}

void gsp_phys_verbatim_vas_unset(struct nv_vgpu_device *vgpu, u32 h_client,
				 u32 h_vaspace)
{
	struct gsp_verbatim_vas *vas;

	if (!vgpu || !h_vaspace || !atomic_read(&verbatim_state_refs))
		return;

	mutex_lock(&verbatim_lock);
	vas = verbatim_vas_find_direct_locked(vgpu, h_client, h_vaspace);
	if (!vas && h_client)
		vas = verbatim_vas_find_direct_locked(vgpu, 0, h_vaspace);
	if (vas) {
		u32 i;

		for (i = 0; i < GSP_VERBATIM_MAX_LANES; i++) {
			if (verbatim_lanes[i].state != VERBATIM_LANE_FREE &&
			    verbatim_lanes[i].vas == vas)
				verbatim_lane_teardown_locked(&verbatim_lanes[i]);
		}
		vas->guest_pdb_pa = 0;
		vas->guest_pdb_entries = 0;
		vas->last_sync_ns = 0;
		mutex_lock(&vas->mirror_lock);
		verbatim_vas_mirror_teardown_locked(vas);
		mutex_unlock(&vas->mirror_lock);
	}
	mutex_unlock(&verbatim_lock);
}

static bool
verbatim_vas_alias_in_use_locked(const struct gsp_verbatim_vas_alias_ent *a)
{
	struct gsp_verbatim_vas *vas;
	u32 i;

	if (!a->vgpu)
		return false;
	for (i = 0; i < GSP_VERBATIM_MAX_LANES; i++) {
		const struct gsp_verbatim_lane *l = &verbatim_lanes[i];

		if (l->state == VERBATIM_LANE_FREE || l->vgpu != a->vgpu)
			continue;
		if ((a->dst_client && l->h_client == a->dst_client) ||
		    (a->dst_obj && l->h_vaspace == a->dst_obj))
			return true;
	}
	for (i = 0; i < GSP_VERBATIM_MAX_CANDS; i++) {
		const struct gsp_verbatim_cand *c = &verbatim_cands[i];

		if (!c->used || c->vgpu != a->vgpu)
			continue;
		if ((a->dst_client && c->h_client == a->dst_client) ||
		    (a->dst_obj && c->h_vaspace == a->dst_obj))
			return true;
	}
	list_for_each_entry(vas, &verbatim_vas_list, list) {
		if (vas->dead || vas->vgpu != a->vgpu)
			continue;
		if ((a->dst_client && vas->h_client == a->dst_client) ||
		    (a->dst_obj && vas->h_vaspace == a->dst_obj))
			return true;
	}
	return false;
}

/*
 * Allocate a slot in verbatim_vas_aliases[]: always prefer an empty slot,
 * then a stale entry no longer referenced by any live lane, candidate, or
 * VAS, before falling back to ring-cursor eviction. Blindly advancing the
 * cursor overwrote still-live WDDM aliases of long-lived processes after 512
 * allocations (~30 min soak), causing lazy CE lanes to miss their own VAS.
 */
static struct gsp_verbatim_vas_alias_ent *
verbatim_vas_alias_alloc_slot_locked(void)
{
	struct gsp_verbatim_vas_alias_ent *a;
	u32 i;

	for (i = 0; i < GSP_VERBATIM_MAX_VAS_ALIASES; i++) {
		if (!verbatim_vas_aliases[i].vgpu)
			return &verbatim_vas_aliases[i];
	}
	for (i = 0; i < GSP_VERBATIM_MAX_VAS_ALIASES; i++) {
		a = &verbatim_vas_aliases[i];
		if (!verbatim_vas_alias_in_use_locked(a))
			return a;
	}
	a = &verbatim_vas_aliases[verbatim_vas_alias_cursor %
				  GSP_VERBATIM_MAX_VAS_ALIASES];
	verbatim_vas_alias_cursor++;
	pr_warn_ratelimited("vgsp-verbatim: VAS alias table full (%u live); evicting (0x%x,0x%x)\n",
			    GSP_VERBATIM_MAX_VAS_ALIASES,
			    a->dst_client, a->dst_obj);
	return a;
}

static struct gsp_verbatim_vas *
verbatim_vas_find_client_or_unscoped_locked(struct nv_vgpu_device *vgpu,
					    u32 h_client, u32 h_vaspace)
{
	struct gsp_verbatim_vas *vas;

	vas = verbatim_vas_find_direct_locked(vgpu, h_client, h_vaspace);
	if (vas || !h_client)
		return vas;
	/*
	 * Only fall back to entries registered without a client handle
	 * (vas->h_client == 0). Never match a different non-zero client's
	 * VAS sharing a constant Linux handle (e.g. 0xfade0003).
	 */
	list_for_each_entry(vas, &verbatim_vas_list, list) {
		if (vas->dead || vas->vgpu != vgpu ||
		    vas->h_vaspace != h_vaspace)
			continue;
		if (vas->h_client == 0)
			return vas;
	}
	return NULL;
}

void gsp_phys_verbatim_vas_alias(struct nv_vgpu_device *vgpu,
				 u32 h_dst_client, u32 h_dst_obj,
				 u32 h_src_client, u32 h_src_obj)
{
	struct gsp_verbatim_vas *src, *dst;
	u32 i;
	bool found = false;

	if (!READ_ONCE(gsp_phys_verbatim_gl) || !vgpu || !h_dst_obj ||
	    !h_src_obj)
		return;

	mutex_lock(&verbatim_lock);
	if (vgpu->is_wddm_guest) {
		src = verbatim_vas_find_locked(vgpu, h_src_client, h_src_obj);
		if (!src && h_src_client)
			src = verbatim_vas_find_locked(vgpu, 0, h_src_obj);
		if ((!src || !src->guest_pdb_pa) && h_src_obj != 0xff000870u) {
			struct gsp_verbatim_vas *kmd =
				verbatim_vas_find_direct_locked(vgpu, 0,
								0xff000870u);
			if (kmd && kmd->guest_pdb_pa) {
				h_src_client = 0;
				h_src_obj = 0xff000870u;
				src = kmd;
			}
		}
		for (i = 0; i < GSP_VERBATIM_MAX_VAS_ALIASES; i++) {
			struct gsp_verbatim_vas_alias_ent *a =
				&verbatim_vas_aliases[i];

			if (a->vgpu == vgpu && a->dst_client == h_dst_client &&
			    a->dst_obj == h_dst_obj) {
				a->src_client = h_src_client;
				a->src_obj = h_src_obj;
				found = true;
				break;
			}
		}
		if (!found) {
			struct gsp_verbatim_vas_alias_ent *a =
				verbatim_vas_alias_alloc_slot_locked();

			a->vgpu = vgpu;
			a->dst_client = h_dst_client;
			a->dst_obj = h_dst_obj;
			a->src_client = h_src_client;
			a->src_obj = h_src_obj;
		}
		if (src && src->guest_pdb_pa &&
		    READ_ONCE(gsp_phys_verbatim_debug) >= 1u)
			pr_info("vgsp-verbatim: WDDM VAS alias (0x%x,0x%x) -> (0x%x,0x%x) shared pdb=0x%llx\n",
				h_dst_client, h_dst_obj, src->h_client,
				src->h_vaspace, src->guest_pdb_pa);
		mutex_unlock(&verbatim_lock);
		return;
	}

	for (i = 0; i < GSP_VERBATIM_MAX_VAS_ALIASES; i++) {
		struct gsp_verbatim_vas_alias_ent *a = &verbatim_vas_aliases[i];

		if (a->vgpu == vgpu && a->dst_client == h_dst_client &&
		    a->dst_obj == h_dst_obj && a->src_client == h_src_client &&
		    a->src_obj == h_src_obj) {
			found = true;
			break;
		}
	}
	if (!found) {
		struct gsp_verbatim_vas_alias_ent *a =
			verbatim_vas_alias_alloc_slot_locked();

		a->vgpu = vgpu;
		a->dst_client = h_dst_client;
		a->dst_obj = h_dst_obj;
		a->src_client = h_src_client;
		a->src_obj = h_src_obj;
	}

	src = verbatim_vas_find_client_or_unscoped_locked(vgpu, h_src_client,
							  h_src_obj);
	dst = verbatim_vas_find_client_or_unscoped_locked(vgpu, h_dst_client,
							  h_dst_obj);

	if (src && src->guest_pdb_pa) {
		verbatim_vas_upsert_locked(vgpu, h_dst_client, h_dst_obj,
					   src->guest_pdb_pa,
					   src->guest_pdb_entries,
					   src->guest_pdb_vidmem);
		if (READ_ONCE(gsp_phys_verbatim_debug) >= 1u)
			pr_info("vgsp-verbatim: VAS alias (0x%x,0x%x) <- (0x%x,0x%x) pdb=0x%llx\n",
				h_dst_client, h_dst_obj, h_src_client,
				h_src_obj, src->guest_pdb_pa);
	} else if (dst && dst->guest_pdb_pa) {
		verbatim_vas_upsert_locked(vgpu, h_src_client, h_src_obj,
					   dst->guest_pdb_pa,
					   dst->guest_pdb_entries,
					   dst->guest_pdb_vidmem);
	}
	mutex_unlock(&verbatim_lock);
}

static bool verbatim_vas_has_gr_lane_locked(struct nv_vgpu_device *vgpu,
					    u32 h_client, u32 h_vaspace)
{
	u32 i;

	if (!vgpu || !h_vaspace)
		return false;
	for (i = 0; i < GSP_VERBATIM_MAX_GR_LANES; i++) {
		const struct gsp_verbatim_lane *l = &verbatim_lanes[i];

		if (l->state == VERBATIM_LANE_FREE || l->is_ce ||
		    l->vgpu != vgpu || l->h_vaspace != h_vaspace)
			continue;
		if (h_client && l->h_client != h_client)
			continue;
		return true;
	}
	return false;
}

static bool verbatim_promote_ce_cand_locked(struct gsp_verbatim_cand *cand)
{
	struct gsp_verbatim_lane *lane = NULL;
	u32 i, ce_eng;

	if (!cand || !cand->used || !cand->is_ce || !cand->ce_ready)
		return false;

	ce_eng = cand->ce_engine_type ? cand->ce_engine_type :
					cand->raw_engine_type;
	if (ce_eng < 9u ||
	    ce_eng > (cand->vgpu && vgsp_arch_is_blackwell(cand->vgpu->arch) ? 18u : 13u))
		return false;

	for (i = GSP_VERBATIM_MAX_GR_LANES; i < GSP_VERBATIM_MAX_LANES; i++) {
		if (verbatim_lanes[i].state == VERBATIM_LANE_FREE) {
			lane = &verbatim_lanes[i];
			break;
		}
	}
	if (!lane) {
		pr_warn("vgsp-verbatim: max CE lanes (%u) reached; skipping CE promotion for hc=0x%x hChan=0x%x eng=%u\n",
			GSP_VERBATIM_MAX_CE_LANES, cand->h_client,
			cand->h_channel, ce_eng);
		return false;
	}

	lane->batch_buf = kvcalloc(GSP_VERBATIM_BATCH_MAX,
				   sizeof(*lane->batch_buf), GFP_KERNEL);
	if (!lane->batch_buf)
		return false;

	lane->slot = i;
	lane->hw_slot = GSP_VERBATIM_HW_SLOT_NONE;
	lane->va_slot = GSP_VERBATIM_HW_SLOT_NONE;
	lane->is_ce = true;
	lane->lazy_on_kick = !!(cand->vgpu && cand->vgpu->is_wddm_guest);
	lane->vgpu = cand->vgpu;
	lane->h_client = cand->h_client;
	lane->h_channel = cand->h_channel;
	lane->h_tsg = cand->h_tsg;
	lane->h_ctxshare = cand->h_ctxshare;
	lane->h_vaspace = cand->h_vaspace;
	lane->raw_engine_type = cand->raw_engine_type;
	lane->internal_flags = cand->internal_flags;
	lane->process_id = cand->process_id;
	lane->guest_cid = cand->guest_cid;
	lane->ch_class = cand->ch_class;
	/*
	 * Mirror every child class the guest allocated on this CE channel
	 * (normally only 0xc5b5) plus the CE class itself. The lane build's
	 * gsp_phys_verb_ce_objs knob decides whether the extras are allocated.
	 */
	lane->child_mask = cand->child_mask | GSP_PHYS_HW_CHILD_CE;
	lane->ce_engine_type = ce_eng;
	lane->guest_gpfifo_va = cand->gpfifo_va;
	lane->guest_gpfifo_entries = cand->gpfifo_entries;
	lane->guest_userd_wire_pa = cand->userd_wire_pa;
	lane->guest_userd_wire_as = cand->userd_wire_as;
	lane->state = VERBATIM_LANE_PROMOTED;
	atomic_inc(&verbatim_state_refs);

	verbatim_exempt_promote((u32)(cand - verbatim_cands), lane->slot,
				lane->vgpu, lane->h_client, lane->h_channel);

	memset(cand, 0, sizeof(*cand));
	atomic_dec(&verbatim_state_refs);

	gsp_sema_service_channel_mark_verbatim(lane->vgpu, lane->h_client,
					       lane->h_channel, true);

	pr_info("vgsp-verbatim: PROMOTED CE slot=%u ce_slot=%u eng=%u hc=0x%x hChan=0x%x hVas=0x%x pid=%u gpfifo=0x%llx/%u (shared VAS lazy HW build queued)\n",
		lane->slot, lane->hw_slot, lane->ce_engine_type,
		lane->h_client, lane->h_channel, lane->h_vaspace,
		lane->process_id, lane->guest_gpfifo_va,
		lane->guest_gpfifo_entries);
	return true;
}

static bool verbatim_promote_gr_cand_locked(struct gsp_verbatim_cand *cand,
					    u32 h_gr3d, const char *trigger)
{
	struct gsp_verbatim_lane *lane = NULL;
	struct nv_vgpu_device *vgpu;
	u32 max_lanes, i;

	if (!cand || !cand->used || cand->is_ce)
		return false;

	vgpu = cand->vgpu;
	max_lanes = clamp_t(u32, READ_ONCE(gsp_phys_verbatim_max_lanes),
			    1u, GSP_VERBATIM_MAX_GR_LANES);
	for (i = 0; i < max_lanes; i++) {
		if (verbatim_lanes[i].state == VERBATIM_LANE_FREE) {
			lane = &verbatim_lanes[i];
			break;
		}
	}
	if (!lane) {
		pr_warn("vgsp-verbatim: max_lanes=%u reached; skipping promotion for hc=0x%x hChan=0x%x pid=%u\n",
			max_lanes, cand->h_client, cand->h_channel,
			cand->process_id);
		return false;
	}

	lane->batch_buf = kvcalloc(GSP_VERBATIM_BATCH_MAX,
				   sizeof(*lane->batch_buf), GFP_KERNEL);
	if (!lane->batch_buf)
		return false;

	lane->slot = i;
	lane->hw_slot = GSP_VERBATIM_HW_SLOT_NONE;
	lane->va_slot = GSP_VERBATIM_HW_SLOT_NONE;
	lane->is_ce = false;
	lane->lazy_on_kick = !!(vgpu && vgpu->is_wddm_guest);
	lane->vgpu = vgpu;
	lane->h_client = cand->h_client;
	lane->h_channel = cand->h_channel;
	lane->h_gr3d = h_gr3d;
	lane->h_tsg = cand->h_tsg;
	lane->h_ctxshare = cand->h_ctxshare;
	lane->h_vaspace = cand->h_vaspace;
	lane->raw_engine_type = cand->raw_engine_type;
	lane->internal_flags = cand->internal_flags;
	lane->process_id = cand->process_id;
	lane->guest_cid = cand->guest_cid;
	lane->ch_class = cand->ch_class;
	/* Always enable standard GL/Vulkan runlist-0 classes alongside 0xc597/0xc5c0. */
	lane->child_mask = cand->child_mask | GSP_PHYS_HW_CHILD_GR3D |
			   GSP_PHYS_HW_CHILD_COMPUTE |
			   GSP_PHYS_HW_CHILD_2D | GSP_PHYS_HW_CHILD_I2M |
			   GSP_PHYS_HW_CHILD_CE;
	lane->ce_engine_type = (cand->ce_engine_type == 9u ||
				cand->ce_engine_type == 10u) ?
			       cand->ce_engine_type : 9u;
	lane->guest_gpfifo_va = cand->gpfifo_va;
	lane->guest_gpfifo_entries = cand->gpfifo_entries;
	lane->guest_userd_wire_pa = cand->userd_wire_pa;
	lane->guest_userd_wire_as = cand->userd_wire_as;
	lane->promote_pokes = atomic64_read(&verbatim_doorbell_pokes);
	lane->state = VERBATIM_LANE_PROMOTED;
	atomic_inc(&verbatim_state_refs);

	/*
	 * Atomically transfer Level 6 exemption from candidate -> active lane
	 * and mark/purge any queued legacy rebuild items under Level 5.
	 */
	verbatim_exempt_promote((u32)(cand - verbatim_cands), lane->slot, vgpu,
				lane->h_client, lane->h_channel);

	/* Retire candidate slot now that it owns a hardware lane slot. */
	memset(cand, 0, sizeof(*cand));
	atomic_dec(&verbatim_state_refs);

	gsp_sema_service_channel_mark_verbatim(vgpu, lane->h_client,
					       lane->h_channel, true);

	pr_info("vgsp-verbatim: PROMOTED slot=%u hc=0x%x hChan=0x%x hGr3d=0x%x hTsg=0x%x hCtx=0x%x hVas=0x%x pid=%u child_mask=0x%x ce_eng=%u gpfifo=0x%llx/%u (%s)\n",
		lane->slot, lane->h_client, lane->h_channel, lane->h_gr3d,
		lane->h_tsg, lane->h_ctxshare, lane->h_vaspace,
		lane->process_id, lane->child_mask, lane->ce_engine_type,
		lane->guest_gpfifo_va, lane->guest_gpfifo_entries,
		trigger ? trigger : "lazy HW build queued");

	/*
	 * Handle reverse allocation order: if the client allocated async-CE
	 * channels (and/or their 0xc5b5 children) on this same VAS before
	 * allocating 0xc597 on GR0, promote/exempt them immediately.
	 */
	if (READ_ONCE(gsp_phys_verbatim_ce) && lane->h_vaspace) {
		u32 ci;

		for (ci = 0; ci < GSP_VERBATIM_MAX_CANDS; ci++) {
			struct gsp_verbatim_cand *cc = &verbatim_cands[ci];

			if (!cc->used || !cc->is_ce || cc->vgpu != vgpu ||
			    cc->h_client != lane->h_client ||
			    cc->h_vaspace != lane->h_vaspace)
				continue;
			if (!cc->ce_ready &&
			    READ_ONCE(gsp_phys_verbatim_gl) == 2u &&
			    !cc->h_tsg && !cc->h_ctxshare)
				cc->ce_ready = true;
			if (cc->ce_ready) {
				verbatim_promote_ce_cand_locked(cc);
			} else {
				verbatim_cand_exempt_set(ci, cc->vgpu,
							 cc->h_client,
							 cc->h_channel);
				gsp_sema_service_channel_mark_verbatim(
					cc->vgpu, cc->h_client,
					cc->h_channel, true);
			}
		}
	}
	return true;
}

void gsp_phys_verbatim_on_chan_alloc(const struct sema_channel_desc *desc)
{
	uint mode = READ_ONCE(gsp_phys_verbatim_gl);
	uint ce_mode = READ_ONCE(gsp_phys_verbatim_ce);
	uint pid_filter = READ_ONCE(gsp_phys_verbatim_pid);
	struct gsp_verbatim_cand *c = NULL;
	bool is_gr_cand, is_ce_cand, direct_promoted = false;
	u32 i;

	if (!mode || !desc || !desc->vgpu || !desc->h_object)
		return;

	/* Deterministic M0/M1 GR0 & user async-CE candidate gate. */
	if (!verbatim_is_ch_class(desc->ch_class))
		return;
	if (!desc->gpfifo_va || desc->gpfifo_entries < 4u)
		return;
	/*
	 * On Linux, exclude kernel-privileged RM channels (internal_flags==2).
	 * On Windows WDDM, nvlddmkm.sys allocates all DWM/D3D11/DXGI/OpenGL/
	 * CUDA/paging channels from kernel mode, so admit them here (with
	 * lazy_on_kick=true so idle WDDM channels consume zero HW slots).
	 */
	if (!desc->vgpu->is_wddm_guest && (desc->internal_flags & 0x3u) == 2u)
		return;
	if (desc->internal_flags & 0x80u) /* exclude UVM_OWNED */
		return;
	if (pid_filter && desc->process_id != pid_filter)
		return;
	/*
	 * CUDA user compute channel pool lives in [0x200000000, 0x300000000)
	 * with UVM_OWNED=0. When gsp_phys_verbatim_cuda == 0, leave both GR0
	 * and CE pool channels on the legacy V7 compute / software-CE lanes;
	 * when enabled (default 1), admit them to verbatim with lazy HW-slot
	 * allocation on first kick so idle pool channels cost zero HW slots.
	 */
	if (!READ_ONCE(gsp_phys_verbatim_cuda) &&
	    desc->gpfifo_va >= GSP_VERBATIM_CUDA_POOL_VA_LO &&
	    desc->gpfifo_va < GSP_VERBATIM_CUDA_POOL_VA_HI)
		return;

	is_gr_cand = (desc->raw_engine_type == 1u) &&
		     (mode != 1u || (desc->h_tsg && desc->h_ctxshare));
	/*
	 * Windows WDDM VidMm paging CE channels (KMD VAS 0xff000870) emit
	 * privileged NVC5B5_LAUNCH_DMA with SRC/DST_TYPE_PHYSICAL=1 to update
	 * VRAM page tables and transfer allocations. Hardware AUTH=USER CE
	 * lanes reject physical-mode DMA, so keep KMD paging CE on
	 * gsp_sema_service's physical CE executor, while promoting all
	 * user-process D3D11/D3D12/Vulkan CE transfer queues (non-KMD VAS,
	 * COPY0..COPY4 eng=9..13, 16384+ entry GPFIFO — notably D3D11's
	 * eng=10 COPY1 initial-data block-linear/3D texture upload queue and
	 * eng=12 COPY3 async-CE queue) onto real physical CE lanes.
	 */
	is_ce_cand = (ce_mode != 0u) &&
		     desc->h_vaspace != 0u &&
		     ((!desc->vgpu->is_wddm_guest &&
		       desc->raw_engine_type >= 9u &&
		       desc->raw_engine_type <=
			       (vgsp_arch_is_blackwell(desc->vgpu->arch) ? 18u : 13u)) ||
		      (desc->vgpu->is_wddm_guest &&
		       desc->h_vaspace != 0xff000870u &&
		       ((desc->raw_engine_type >= 10u &&
			 desc->raw_engine_type <= 13u &&
			 desc->gpfifo_entries >= 32768u) ||
			(desc->raw_engine_type >= 12u &&
			 desc->raw_engine_type <= 13u &&
			 desc->gpfifo_entries >= 16384u))));
	if (!is_gr_cand && !is_ce_cand)
		return;

	mutex_lock(&verbatim_lock);
	if (verbatim_lane_find_locked(desc->vgpu, desc->h_client,
				      desc->h_object)) {
		mutex_unlock(&verbatim_lock);
		return;
	}
	c = verbatim_cand_find_locked(desc->vgpu, desc->h_client,
				      desc->h_object);
	if (!c) {
		for (i = 0; i < GSP_VERBATIM_MAX_CANDS; i++) {
			if (!verbatim_cands[i].used) {
				c = &verbatim_cands[i];
				atomic_inc(&verbatim_state_refs);
				break;
			}
		}
	}
	if (c) {
		u32 cand_idx = (u32)(c - verbatim_cands);

		memset(c, 0, sizeof(*c));
		c->used = true;
		c->is_ce = is_ce_cand;
		c->ce_ready = false;
		c->vgpu = desc->vgpu;
		c->h_client = desc->h_client;
		c->h_channel = desc->h_object;
		c->h_tsg = desc->h_tsg;
		c->h_ctxshare = desc->h_ctxshare;
		c->h_vaspace = desc->h_vaspace;
		c->raw_engine_type = desc->raw_engine_type;
		c->internal_flags = desc->internal_flags;
		c->process_id = desc->process_id;
		c->guest_cid = desc->cid;
		c->ch_class = desc->ch_class;
		c->ce_engine_type = is_ce_cand ? desc->raw_engine_type : 9u;
		c->gpfifo_va = desc->gpfifo_va;
		c->gpfifo_entries = desc->gpfifo_entries;
		c->userd_wire_pa = desc->userd_pa;
		c->userd_wire_as = desc->userd_as ? desc->userd_as :
						    GSP_VERBATIM_AP_SYS;
		/*
		 * Arm candidate exemption immediately at ALLOC(0xc46f) for GR0
		 * candidates, and for async-CE candidates whose VAS already
		 * owns a promoted verbatim GR0 lane.
		 */
		{
			bool vas_has_gr = is_ce_cand &&
					  verbatim_vas_has_gr_lane_locked(
						desc->vgpu, desc->h_client,
						desc->h_vaspace);

			if (is_gr_cand || vas_has_gr)
				verbatim_cand_exempt_set(cand_idx, desc->vgpu,
							 desc->h_client,
							 desc->h_object);

			/*
			 * Mode 2 (Device-parented GR0/CE, e.g. Xorg DDX GR0
			 * 0x1000013 and Reverse PRIME CE 0x1000039): Xorg runs
			 * its DMA NOP init test AFTER ALLOC(0xc46f/0xc56f) and
			 * BEFORE ALLOC(0xc597/0xc5b5). Promote directly here so
			 * the DMA NOP test executes on the physical GPU from
			 * guest_get = 0 instead of deadlocking while exempt
			 * from gsp_sema_service.
			 */
			if (mode == 2u && is_gr_cand &&
			    !desc->h_tsg && !desc->h_ctxshare &&
			    desc->raw_engine_type == 1u) {
				direct_promoted =
					verbatim_promote_gr_cand_locked(
						c, 0,
						"mode2 chan-alloc direct promote; lazy HW build queued");
			} else if (is_ce_cand &&
				   (desc->vgpu->is_wddm_guest ||
				    (mode == 2u && !desc->h_tsg &&
				     !desc->h_ctxshare && vas_has_gr))) {
				c->ce_ready = true;
				direct_promoted =
					verbatim_promote_ce_cand_locked(c);
			}
		}
	}
	mutex_unlock(&verbatim_lock);

	if (direct_promoted)
		verbatim_thread_ensure();

	if (c && !direct_promoted && READ_ONCE(gsp_phys_verbatim_debug) >= 1u)
		pr_info("vgsp-verbatim: tracked %s cand hc=0x%x hChan=0x%x eng=%u hTsg=0x%x hCtx=0x%x hVas=0x%x pid=%u iflags=0x%x gpfifo=0x%llx/%u wire_userd=0x%llx/as=%u\n",
			is_ce_cand ? "CE" : "GR0",
			desc->h_client, desc->h_object, desc->raw_engine_type,
			desc->h_tsg, desc->h_ctxshare, desc->h_vaspace,
			desc->process_id, desc->internal_flags,
			desc->gpfifo_va, desc->gpfifo_entries,
			desc->userd_pa, desc->userd_as);
}

static u32 verbatim_child_bit(u32 class_id)
{
	switch (class_id) {
	case GSP_VERBATIM_CLASS_2D:
		return GSP_PHYS_HW_CHILD_2D;
	case GSP_VERBATIM_CLASS_CE:
	case GSP_VERBATIM_CLASS_CE_BW_A:
	case GSP_VERBATIM_CLASS_CE_BW_B:
		return GSP_PHYS_HW_CHILD_CE;
	case GSP_VERBATIM_CLASS_I2M:
	case GSP_VERBATIM_CLASS_I2M_BW:
		return GSP_PHYS_HW_CHILD_I2M;
	case GSP_VERBATIM_CLASS_GR3D:
	case GSP_VERBATIM_CLASS_GR3D_BW:
		return GSP_PHYS_HW_CHILD_GR3D;
	case GSP_VERBATIM_CLASS_COMPUTE:
	case GSP_VERBATIM_CLASS_COMPUTE_BW:
		return GSP_PHYS_HW_CHILD_COMPUTE;
	default:
		return 0;
	}
}

bool gsp_phys_verbatim_on_child_alloc(struct nv_vgpu_device *vgpu,
				      u32 h_client, u32 h_parent,
				      u32 h_object, u32 class_id,
				      const void *params, u32 params_size)
{
	uint mode = READ_ONCE(gsp_phys_verbatim_gl);
	u32 bit = verbatim_child_bit(class_id);
	u32 ce_eng = 0;
	u32 max_ce_eng = (vgpu && vgsp_arch_is_blackwell(vgpu->arch)) ? 18u : 13u;
	struct gsp_verbatim_lane *lane;
	struct gsp_verbatim_cand *cand;
	bool promoted = false;

	if (!mode || !vgpu || !h_parent || !bit)
		return false;

	if (verbatim_is_ce_class(class_id) && params && params_size >= 8u)
		ce_eng = get_unaligned_le32((const u8 *)params + 4);

	mutex_lock(&verbatim_lock);

	/* Already promoted lane? Record late child classes and GR3D handle. */
	lane = verbatim_lane_find_locked(vgpu, h_client, h_parent);
	if (lane) {
		lane->child_mask |= bit;
		if (verbatim_is_gr3d_class(class_id) && h_object)
			lane->h_gr3d = h_object;
		if (lane->is_ce && ce_eng >= 9u && ce_eng <= max_ce_eng)
			lane->ce_engine_type = ce_eng;
		else if (!lane->is_ce && (ce_eng == 9u || ce_eng == 10u))
			lane->ce_engine_type = ce_eng;
		promoted = true;
		goto out_unlock;
	}

	cand = verbatim_cand_find_locked(vgpu, h_client, h_parent);
	if (!cand)
		goto out_unlock;

	cand->child_mask |= bit;
	if (cand->is_ce && ce_eng >= 9u && ce_eng <= max_ce_eng)
		cand->ce_engine_type = ce_eng;
	else if (!cand->is_ce && (ce_eng == 9u || ce_eng == 10u))
		cand->ce_engine_type = ce_eng;

	/* Async user-CE candidate: promote on child CE once VAS has GR0. */
	if (cand->is_ce) {
		if (verbatim_is_ce_class(class_id) &&
		    READ_ONCE(gsp_phys_verbatim_ce)) {
			if (ce_eng >= 9u && ce_eng <= max_ce_eng)
				cand->ce_engine_type = ce_eng;
			cand->ce_ready = true;
			if (vgpu->is_wddm_guest ||
			    verbatim_vas_has_gr_lane_locked(vgpu, h_client,
							    cand->h_vaspace))
				promoted = verbatim_promote_ce_cand_locked(cand);
		}
		goto out_unlock;
	}

	/*
	 * Compute class (0xc5c0 / 0xcec0) allocated on an unpromoted GR0 candidate:
	 * - If the candidate's VAS already owns a promoted verbatim GR0 lane,
	 *   this is a Vulkan/GL compute queue sharing the client's verbatim
	 *   VAS (e.g. 0xbeed0104 alongside 0xbeef0100/0xbeed0100): promote it
	 *   onto a verbatim GR0 lane so cross-queue semaphores execute on the
	 *   physical GPU instead of deadlocking waiting for V7.
	 * - Otherwise it marks a standalone CUDA/compute channel: release the
	 *   candidate exemption and clear ch->verbatim_gl so it returns to V7
	 *   cleanly (L1 -> L6, then L1 -> L5).
	 */
	if (verbatim_is_compute_class(class_id)) {
		static u32 compute_release_log;
		u32 cand_idx = (u32)(cand - verbatim_cands);
		u32 h_vas = cand->h_vaspace;
		u32 pid = cand->process_id;
		u64 gp_va = cand->gpfifo_va;
		u32 gp_ent = cand->gpfifo_entries;

		if (READ_ONCE(gsp_phys_verbatim_cuda) ||
		    (h_vas &&
		     verbatim_vas_has_gr_lane_locked(vgpu, h_client, h_vas))) {
			promoted = verbatim_promote_gr_cand_locked(
				cand, h_object,
				READ_ONCE(gsp_phys_verbatim_cuda) ?
				"CUDA compute verbatim; lazy HW build on first kick" :
				"compute child on verbatim VAS; lazy HW build queued");
			goto out_unlock;
		}

		verbatim_cand_exempt_clear(cand_idx);
		memset(cand, 0, sizeof(*cand));
		atomic_dec(&verbatim_state_refs);
		gsp_sema_service_channel_mark_verbatim(vgpu, h_client,
						       h_parent, false);
		if (compute_release_log < 32u) {
			compute_release_log++;
			pr_info("vgsp-verbatim: released compute cand hc=0x%x hChan=0x%x hObj=0x%x hVas=0x%x pid=%u gpfifo=0x%llx/%u back to V7\n",
				h_client, h_parent, h_object, h_vas, pid,
				gp_va, gp_ent);
		}
		goto out_unlock;
	}

	/* Deterministic promotion trigger: GR3D (0xc597 / 0xce97) allocated on GR0. */
	if (!verbatim_is_gr3d_class(class_id))
		goto out_unlock;

	promoted = verbatim_promote_gr_cand_locked(cand, h_object,
						   "lazy HW build queued");

out_unlock:
	mutex_unlock(&verbatim_lock);
	if (promoted)
		verbatim_thread_ensure();
	return promoted;
}

void gsp_phys_verbatim_on_free(struct nv_vgpu_device *vgpu, u32 h_root,
			       u32 h_obj_old)
{
	struct gsp_verbatim_vas *vas, *vtmp;
	bool client_free;
	u32 i;

	if (!vgpu || (!h_root && !h_obj_old))
		return;

	/*
	 * Channel removal clears FB USERD. Serialize it with tick() through
	 * lane retirement: a poll between the clear and retirement sees a
	 * valid wrap to GP_PUT=0 and replays stale descriptors. Take L1 before
	 * svc.chan_lock (L5); the spinlock is dropped before sleeping RM calls.
	 * Software-only channels still need removal when no lanes exist.
	 */
	mutex_lock(&verbatim_lock);
	gsp_sema_service_channel_del_client(vgpu, h_root, h_obj_old);
	if (!atomic_read(&verbatim_state_refs))
		goto out_unlock;

	/* Channel removal uses the raw handle, WDDM VAS lookup its client key. */
	if (vgpu->is_wddm_guest && h_root && h_obj_old == 0xff000850u)
		h_obj_old ^= h_root;
	client_free = h_root && h_obj_old == h_root;

	/* Drop matching pre-promotion candidates. */
	for (i = 0; i < GSP_VERBATIM_MAX_CANDS; i++) {
		struct gsp_verbatim_cand *c = &verbatim_cands[i];

		if (!c->used || c->vgpu != vgpu)
			continue;
		if ((client_free && c->h_client == h_root) ||
		    (!client_free &&
		     (!h_root || c->h_client == h_root) &&
		     (c->h_channel == h_obj_old || c->h_tsg == h_obj_old ||
		      c->h_vaspace == h_obj_old))) {
			verbatim_cand_exempt_clear(i);
			memset(c, 0, sizeof(*c));
			atomic_dec(&verbatim_state_refs);
		}
	}

	/* Synchronously tear down matching active lanes before FREE replies. */
	for (i = 0; i < GSP_VERBATIM_MAX_LANES; i++) {
		struct gsp_verbatim_lane *l = &verbatim_lanes[i];

		if (l->state == VERBATIM_LANE_FREE || l->vgpu != vgpu)
			continue;
		if ((client_free && l->h_client == h_root) ||
		    (!client_free &&
		     (!h_root || l->h_client == h_root) &&
		     (l->h_channel == h_obj_old || l->h_vaspace == h_obj_old)))
			verbatim_lane_teardown_locked(l);
		else if (!client_free && (!h_root || l->h_client == h_root) &&
			 l->h_gr3d && l->h_gr3d == h_obj_old)
			l->h_gr3d = 0;
	}

	/*
	 * Preserve lightweight VAS metadata on channel FREE (mid-session channel
	 * recreate); remove VAS only on VAS FREE or client-root FREE.
	 * Keep kernel/WDDM system VASes (0xc/0xb scrubber, 0xff000870 KMD)
	 * across temporary SHARED_MANAGEMENT handle frees, matching
	 * gsp_rm_emulation.c.
	 */
	list_for_each_entry_safe(vas, vtmp, &verbatim_vas_list, list) {
		if (vas->vgpu != vgpu)
			continue;
		if (!client_free &&
		    (vas->h_vaspace == 0xcu || vas->h_vaspace == 0xbu ||
		     (vas->h_client &&
		      (vas->h_vaspace == (vas->h_client ^ 0xcu) ||
		       vas->h_vaspace == (vas->h_client ^ 0xbu))) ||
		     vas->h_vaspace == 0xff000870u))
			continue;
		if ((client_free && vas->h_client == h_root) ||
		    (!client_free && vas->h_vaspace == h_obj_old &&
		     (!h_root || vas->h_client == h_root))) {
			for (i = 0; i < GSP_VERBATIM_MAX_LANES; i++) {
				if (verbatim_lanes[i].state != VERBATIM_LANE_FREE &&
				    verbatim_lanes[i].vas == vas)
					verbatim_lane_teardown_locked(&verbatim_lanes[i]);
			}
			vas->dead = true;
			list_del_init(&vas->list);
			verbatim_vas_count--;
			mutex_lock(&vas->mirror_lock);
			verbatim_vas_mirror_teardown_locked(vas);
			mutex_unlock(&vas->mirror_lock);
			kref_put(&vas->ref, verbatim_vas_release);
		}
	}

	if (client_free) {
		for (i = 0; i < GSP_VERBATIM_MAX_VAS_ALIASES; i++) {
			struct gsp_verbatim_vas_alias_ent *a =
				&verbatim_vas_aliases[i];

			if (a->vgpu == vgpu &&
			    (a->dst_client == h_root ||
			     a->src_client == h_root))
				memset(a, 0, sizeof(*a));
		}
	} else if (h_obj_old && h_obj_old != 0xff000870u) {
		for (i = 0; i < GSP_VERBATIM_MAX_VAS_ALIASES; i++) {
			struct gsp_verbatim_vas_alias_ent *a =
				&verbatim_vas_aliases[i];

			if (a->vgpu != vgpu)
				continue;
			if ((a->dst_obj == h_obj_old &&
			     (!h_root || a->dst_client == h_root)) ||
			    (a->src_obj == h_obj_old &&
			     (!h_root || a->src_client == h_root)))
				memset(a, 0, sizeof(*a));
		}
	}

out_unlock:
	mutex_unlock(&verbatim_lock);
}

/*
 * ============================================================
 * Synchronous Guest MMU_INVALIDATE Hook (before TRIGGER clear)
 * ============================================================
 */

void gsp_phys_verbatim_on_mmu_invalidate(struct nv_vgpu_device *vgpu,
					 u64 pdb_gpa, bool pdb_sys,
					 bool all_pdb)
{
	struct gsp_verbatim_vas *matched[GSP_VERBATIM_MAX_VAS];
	struct gsp_verbatim_vas *vas;
	u32 n = 0, i;

	if (!vgpu || !atomic_read(&verbatim_active_lanes))
		return;

	atomic64_inc(&verbatim_pte_gen);

	/* Briefly take L1 to collect & refcount matching active VASes. */
	mutex_lock(&verbatim_lock);
	list_for_each_entry(vas, &verbatim_vas_list, list) {
		if (vas->dead || vas->vgpu != vgpu || !vas->guest_pdb_pa)
			continue;
		if (!vas->lane_refs)
			continue;
		if (!all_pdb) {
			if (vas->guest_pdb_pa != pdb_gpa)
				continue;
			if ((!vas->guest_pdb_vidmem) != pdb_sys)
				continue;
		}
		if (n < ARRAY_SIZE(matched)) {
			kref_get(&vas->ref);
			matched[n++] = vas;
		}
	}
	mutex_unlock(&verbatim_lock);

	/* Sync & invalidate host TLB strictly under L2 (never L1). */
	for (i = 0; i < n; i++) {
		vas = matched[i];
		mutex_lock(&vas->mirror_lock);
		if (!vas->dead && vas->hw_vas.active) {
			int rc = gsp_phys_verbatim_sync_vas_locked(vas, true,
								   false);

			vas->inval_count++;
			if (READ_ONCE(gsp_phys_verbatim_debug) >= 1u &&
			    vas->inval_count <= GSP_VERBATIM_DBG1_CAP)
				pr_info("vgsp-verbatim: MMU_INVALIDATE sync hc=0x%x hVas=0x%x pdb=0x%llx all=%u inval#=%llu rc=%d\n",
					vas->h_client, vas->h_vaspace, pdb_gpa,
					all_pdb, vas->inval_count, rc);
		}
		mutex_unlock(&vas->mirror_lock);
		kref_put(&vas->ref, verbatim_vas_release);
	}
}

/*
 * Synchronously mirror any guest page-table updates into all active host VASes
 * for @vgpu before a WDDM paging CE releases its monitored fence. WDDM VidMm
 * writes fresh valid PDEs/PTEs without issuing MMU_INVALIDATE (Turing does not
 * cache negative entries), so an already-submitted physical GPU lane waiting
 * on the paging fence would otherwise wake and fault before hostVas mirrors
 * the new PDE/PTE.
 *
 * Lock order: briefly takes L1 (verbatim_lock) to collect & refcount VASes,
 * drops L1, then syncs each VAS under L2 (vas->mirror_lock). Must NOT be
 * called with verbatim_lock or mirror_lock held.
 */
void gsp_phys_verbatim_sync_all_vas(struct nv_vgpu_device *vgpu)
{
	struct gsp_verbatim_vas *matched[GSP_VERBATIM_MAX_VAS];
	struct gsp_verbatim_vas *vas;
	u64 pte_gen;
	u32 n = 0, i;

	if (!vgpu || !atomic_read(&verbatim_active_lanes))
		return;

	pte_gen = (u64)atomic64_read(&verbatim_pte_gen);

	mutex_lock(&verbatim_lock);
	list_for_each_entry(vas, &verbatim_vas_list, list) {
		if (vas->dead || vas->vgpu != vgpu || !vas->guest_pdb_pa ||
		    !vas->lane_refs)
			continue;
		if (READ_ONCE(vas->synced_pte_gen) == pte_gen &&
		    !atomic_read(&vas->inflight_lanes))
			continue;
		if (n < ARRAY_SIZE(matched)) {
			kref_get(&vas->ref);
			matched[n++] = vas;
		}
	}
	mutex_unlock(&verbatim_lock);

	for (i = 0; i < n; i++) {
		vas = matched[i];
		mutex_lock(&vas->mirror_lock);
		if (!vas->dead && vas->hw_vas.active &&
		    (vas->synced_pte_gen != pte_gen ||
		     atomic_read(&vas->inflight_lanes) > 0))
			(void)gsp_phys_verbatim_sync_vas_locked(vas, false,
								false);
		mutex_unlock(&vas->mirror_lock);
		kref_put(&vas->ref, verbatim_vas_release);
	}
}

/*
 * ============================================================
 * Guest Ring Reader & PDB-Scoped BAR1 USERD Latch
 * ============================================================
 */

static int verbatim_read_guest_ring(struct gsp_verbatim_lane *lane,
				    u32 start_idx, u32 count,
				    struct gsp_phys_gp_entry *out)
{
	struct gsp_verbatim_vas *vas = lane->vas;
	struct nv_vgpu_device *vgpu = lane->vgpu;
	u32 entries = lane->guest_gpfifo_entries;
	u64 cached_va_pg = ~0ULL;
	u64 cached_pa_pg = 0;
	u32 cached_ap = 0;
	u32 i = 0;

	if (!vas || !vas->guest_pdb_pa || !entries)
		return -ENOENT;

	/*
	 * GB10B fast path: pin the guest GPFIFO ring pages once and copy
	 * directly via kmap_local_page() without per-submit PDB walks or
	 * vfio_dma_rw() calls.
	 */
	if (vgpu && !vgsp_is_host_client(vgpu) && vgpu->is_gb10b &&
	    IS_ALIGNED(lane->guest_gpfifo_va, PAGE_SIZE) &&
	    atomic_read(&vgpu->vfio_dev_open_count) > 0) {
		u32 ring_pages = DIV_ROUND_UP(entries * 8u, PAGE_SIZE);

		if (ring_pages && ring_pages <= GSP_VERBATIM_RING_PIN_MAX) {
			if (lane->ring_pin_n != ring_pages) {
				u32 p;
				bool ok = true;

				verbatim_lane_unpin_ring_locked(lane);
				for (p = 0; p < ring_pages; p++) {
					u64 pa = 0;
					u32 ap = 0;
					struct page *pg = NULL;

					if (verbatim_guest_walk_va(vgpu,
							vas->guest_pdb_pa,
							vas->guest_pdb_entries,
							vas->guest_pdb_vidmem,
							lane->guest_gpfifo_va +
							((u64)p << PAGE_SHIFT),
							&pa, &ap) ||
					    ap != GSP_VERBATIM_AP_SYS || !pa) {
						ok = false;
						break;
					}
					if (vfio_pin_pages(&vgpu->vfio_dev,
							   (dma_addr_t)pa, 1,
							   IOMMU_READ, &pg) != 1 ||
					    !pg) {
						ok = false;
						break;
					}
					lane->ring_pin_pages[p] = pg;
					lane->ring_pin_gpas[p] = pa;
					verbatim_page_own_add(vgpu, pa,
							      GSP_VERBATIM_AP_LANE);
					atomic_inc(&verbatim_gb10b_pinned_pages);
					lane->ring_pin_n = p + 1u;
				}
				if (!ok)
					verbatim_lane_unpin_ring_locked(lane);
			}
			if (lane->ring_pin_n == ring_pages) {
				while (i < count) {
					u32 idx = (start_idx + i) % entries;
					u32 byte_off = idx * 8u;
					u32 pidx = byte_off >> PAGE_SHIFT;
					u32 pg_off = byte_off & (PAGE_SIZE - 1u);
					u32 max_in_page = (PAGE_SIZE - pg_off) / 8u;
					u32 max_to_wrap = entries - idx;
					u32 chunk_ents = min_t(u32, count - i,
							       min_t(u32, max_in_page,
								     max_to_wrap));
					const __le32 *src;
					void *k;
					u32 c;

					k = kmap_local_page(lane->ring_pin_pages[pidx]);
					src = (const __le32 *)((const u8 *)k + pg_off);
					for (c = 0; c < chunk_ents; c++) {
						out[i + c].e0 = le32_to_cpu(src[c * 2u]);
						out[i + c].e1 = le32_to_cpu(src[c * 2u + 1u]);
					}
					kunmap_local(k);
					i += chunk_ents;
				}
				return 0;
			}
		}
	}

	while (i < count) {
		u32 idx = (start_idx + i) % entries;
		u64 va = lane->guest_gpfifo_va + (u64)idx * 8ULL;
		u64 va_pg = va & ~0xfffULL;
		u32 pg_off = (u32)(va & 0xfffULL);
		u32 chunk_ents, max_in_page, max_to_wrap, k;
		u32 raw[16]; /* 8 entries = 64 bytes per stack chunk */

		if (va_pg != cached_va_pg) {
			if (verbatim_guest_walk_va(lane->vgpu,
						   vas->guest_pdb_pa,
						   vas->guest_pdb_entries,
						   vas->guest_pdb_vidmem,
						   va_pg, &cached_pa_pg,
						   &cached_ap))
				return -ENOENT;
			cached_va_pg = va_pg;
		}

		max_in_page = (4096u - pg_off) / 8u;
		max_to_wrap = entries - idx;
		chunk_ents = min_t(u32, count - i,
				   min_t(u32, max_in_page,
					 min_t(u32, max_to_wrap, 8u)));
		if (!chunk_ents)
			return -EINVAL;

		if (verbatim_guest_read_locked(lane->vgpu, NULL,
					       cached_pa_pg + pg_off,
					       cached_ap, raw,
					       (size_t)chunk_ents * 8, false))
			return -EIO;

		for (k = 0; k < chunk_ents; k++) {
			out[i + k].e0 = le32_to_cpu((__le32)raw[k * 2u]);
			out[i + k].e1 = le32_to_cpu((__le32)raw[k * 2u + 1u]);
		}
		i += chunk_ents;
	}
	return 0;
}

/*
 * Bounded read of a guest VA through the VAS PDB.  Used only by the CE
 * submit-time coverage diagnostic to fetch one pushbuffer copy packet.
 */
static int verbatim_read_guest_va(struct gsp_verbatim_lane *lane, u64 va,
				  void *buf, u32 len)
{
	struct gsp_verbatim_vas *vas = lane->vas;
	u8 *p = buf;
	u32 done = 0;

	while (done < len) {
		u64 cur = va + done;
		u64 pa = 0;
		u32 ap = 0, off = (u32)(cur & 0xfffULL);
		u32 chunk = min_t(u32, len - done, 4096u - off);

		if (verbatim_guest_walk_va(lane->vgpu, vas->guest_pdb_pa,
					   vas->guest_pdb_entries,
					   vas->guest_pdb_vidmem,
					   cur, &pa, &ap))
			return -ENOENT;
		if (verbatim_guest_read_locked(lane->vgpu, NULL, pa, ap,
					       p + done, chunk, false))
			return -EIO;
		done += chunk;
	}
	return 0;
}

/*
 * Read guest virtual memory through a promoted lane's own guest PDB.
 * Lockless lane scan: intended for callbacks invoked under verbatim_lock
 * (e.g. gsp_sema_service_verbatim_ce_witness) so they never re-acquire L1.
 */
int gsp_phys_verbatim_read_chan_va(struct nv_vgpu_device *vgpu, u32 h_channel,
				   u64 va, void *buf, u32 len)
{
	u32 i;

	if (!vgpu || !h_channel || !va || !buf || !len)
		return -EINVAL;

	for (i = 0; i < GSP_VERBATIM_MAX_LANES; i++) {
		struct gsp_verbatim_lane *lane = &verbatim_lanes[i];
		struct gsp_verbatim_vas *vas;

		if (READ_ONCE(lane->state) != VERBATIM_LANE_READY ||
		    READ_ONCE(lane->vgpu) != vgpu ||
		    READ_ONCE(lane->h_channel) != h_channel)
			continue;
		vas = READ_ONCE(lane->vas);
		if (!vas || !READ_ONCE(vas->guest_pdb_pa))
			return -ENOENT;
		return verbatim_read_guest_va(lane, va, buf, len);
	}
	return -ENOENT;
}

/*
 * M1 tail guard: advance the pushbuffer method-run decoder over one
 * submitted GPFIFO entry's data words.
 *
 * `left` is the number of data words the currently open INC/NON_INC/
 * ONE_INC run still owes. A nonzero value at the end of the guest's
 * committed GP_PUT means the run continues into an entry the guest has
 * not committed yet; the flush tail must not be inserted there.
 */
struct verbatim_pb_cache {
	bool valid;
	u64 va_pg;
	u64 pa_pg;
	u32 ap;
};

static int verbatim_read_guest_va_pb(struct gsp_verbatim_lane *lane, u64 va,
				     void *buf, u32 len,
				     struct verbatim_pb_cache *cache)
{
	struct gsp_verbatim_vas *vas = lane->vas;
	u8 *p = buf;
	u32 done = 0;

	/*
	 * Fast path: read directly from already-pinned pages in the mirrored
	 * host VAS windows (canonical L1 verbatim_lock -> L2 mirror_lock order).
	 * Avoids 4-level guest page-table walks and shmem_read_mapping_page()
	 * during pushbuffer scanning (selfmod / tail-guard / sw-strip).
	 */
	if (vas && vas->nwins > 0) {
		mutex_lock(&vas->mirror_lock);
		while (done < len) {
			u64 cur = va + done;
			u32 pde_idx = (u32)(cur >> 21);
			u32 slot = (u32)((cur >> 12) & 0x1ffu);
			u32 off = (u32)(cur & 0xfffu);
			u32 chunk = min_t(u32, len - done, 4096u - off);
			struct gsp_verbatim_win *w;

			w = verbatim_vas_find_win(vas, pde_idx);
			if (!w || !w->installed)
				break;
			if (w->pinned_ap[slot] == 1u && w->pinned[slot]) {
				void *kaddr = kmap_local_page(w->pinned[slot]);

				memcpy(p + done, (u8 *)kaddr + off, chunk);
				kunmap_local(kaddr);
				done += chunk;
				continue;
			}
			if (w->pinned_ap[slot] == 2u &&
			    lane->vgpu->bars[1].vaddr) {
				u64 fboff = w->pinned_pa[slot] + off;
				size_t fbsz = nv_vgpu_fb_emul_size(lane->vgpu);

				if (fboff + chunk <= fbsz) {
					bool in_gddr6 = false;

					if (gsp_phys_gddr6_enabled() &&
					    fboff + chunk >
					    gsp_phys_gddr6_min_off()) {
						u8 *blk = READ_ONCE(
							lane->vgpu->gddr6_blk);
						u32 bcnt = READ_ONCE(
							lane->vgpu->gddr6_blk_count);
						u32 b0 = (u32)(max_t(u64, fboff,
							gsp_phys_gddr6_min_off()) >>
							GSP_GDDR6_BLK_SHIFT);
						u32 b1 = (u32)((fboff + chunk - 1ULL) >>
							GSP_GDDR6_BLK_SHIFT);
						u32 b;

						if (!blk || !bcnt || b1 >= bcnt)
							in_gddr6 = true;
						else {
							for (b = b0; b <= b1; b++) {
								if (READ_ONCE(blk[b]) ==
								    GDDR6_BLK_GDDR6) {
									in_gddr6 = true;
									break;
								}
							}
						}
					}
					if (!in_gddr6) {
						memcpy(p + done,
						       (u8 *)lane->vgpu->bars[1].vaddr +
						       fboff, chunk);
						done += chunk;
						continue;
					}
				}
			}
			break;
		}
		mutex_unlock(&vas->mirror_lock);
		if (done == len)
			return 0;
	}

	while (done < len) {
		u64 cur = va + done;
		u64 va_pg = cur & ~0xfffULL;
		u64 pa;
		u32 ap, off = (u32)(cur & 0xfffULL);
		u32 chunk = min_t(u32, len - done, 4096u - off);

		if (cache && cache->valid && cache->va_pg == va_pg) {
			pa = cache->pa_pg + off;
			ap = cache->ap;
		} else {
			u64 pg_pa = 0;
			u32 pg_ap = 0;

			if (verbatim_guest_walk_va(lane->vgpu,
						   vas->guest_pdb_pa,
						   vas->guest_pdb_entries,
						   vas->guest_pdb_vidmem,
						   va_pg, &pg_pa, &pg_ap))
				return -ENOENT;
			if (cache) {
				cache->valid = true;
				cache->va_pg = va_pg;
				cache->pa_pg = pg_pa;
				cache->ap = pg_ap;
			}
			pa = pg_pa + off;
			ap = pg_ap;
		}
		if (verbatim_guest_read_locked(lane->vgpu, NULL, pa, ap,
					       p + done, chunk, false))
			return -EIO;
		done += chunk;
	}
	return 0;
}

/*
 * Decode a Turing/Ampere PBDMA method header (NVC56F_DMA_SEC_OP_*).
 * - op 1 (INC), 3 (NON_INC), 5 (ONE_INC): 13-bit count in bits [28:16].
 * - op 0 (GRP0_USE_TERT), 2 (GRP2_USE_TERT): only TERT_OP == 0 (bits [17:16])
 *   carries a legacy 11-bit count in bits [28:18]; TERT_OP 1/2/3
 *   (SET/STORE/USE_SUB_DEV_MASK) carry 0 data words.
 * - op 4 (IMMD_DATA_METHOD), 6 (RESERVED6): 0 data words.
 * - op 7 (END_PB_SEGMENT): terminates the current GPFIFO entry immediately.
 */
static inline u32 verbatim_pbdma_hdr_count(u32 d, bool *end_seg)
{
	u32 op = (d >> 29) & 7u;

	if (end_seg)
		*end_seg = false;
	switch (op) {
	case 1u:
	case 3u:
	case 5u:
		return (d >> 16) & 0x1fffu;
	case 0u:
	case 2u:
		return (((d >> 16) & 3u) == 0u) ? ((d >> 18) & 0x7ffu) : 0u;
	case 7u:
		if (end_seg)
			*end_seg = true;
		return 0u;
	default:
		return 0u;
	}
}

static noinline int verbatim_pb_run_advance(struct gsp_verbatim_lane *lane,
				   const struct gsp_phys_gp_entry *e,
				   u32 *left,
				   struct verbatim_pb_cache *cache)
{
	u32 len_dw = (e->e1 >> 10) & 0x1fffffu;
	u64 pb_va;
	u32 done = 0;
	u32 buf[128];

	if (!len_dw)
		return 0;	/* zero-length entry carries no method data */
	pb_va = ((u64)(e->e1 & 0xffu) << 32) | (u64)(e->e0 & ~3u);
	if (pb_va < 0x10000ULL || pb_va >= (1ULL << 40))
		return -EINVAL;
	while (done < len_dw) {
		u32 n = min_t(u32, len_dw - done, ARRAY_SIZE(buf));
		u32 k;
		bool end_seg = false;

		if (verbatim_read_guest_va_pb(lane, pb_va + (u64)done * 4u,
					      buf, n * 4u, cache))
			return -EIO;
		for (k = 0; k < n; k++) {
			u32 d = buf[k];

			if (*left) {
				(*left)--;
				continue;
			}
			*left = verbatim_pbdma_hdr_count(d, &end_seg);
			if (end_seg)
				return 0;
		}
		done += n;
	}
	return 0;
}

static noinline int verbatim_pb_run_scan(struct gsp_verbatim_lane *lane,
				const struct gsp_phys_gp_entry *ents,
				u32 n, u32 *left)
{
	static u32 wddm_desync_log;
	struct verbatim_pb_cache cache = { };
	u32 i, dwords = 0;
	u32 first_open_i = U32_MAX, first_open_left = 0;

	if (!lane->vas || !lane->vas->guest_pdb_pa)
		return -ENOENT;
	for (i = 0; i < n; i++) {
		u32 before = *left;

		dwords += (ents[i].e1 >> 10) & 0x1fffffu;
		if (dwords > GSP_VERBATIM_PB_SCAN_DW_MAX)
			return -E2BIG;
		if (verbatim_pb_run_advance(lane, &ents[i], left, &cache))
			return -EIO;
		if (before == 0 && *left > 256u && first_open_i == U32_MAX) {
			first_open_i = i;
			first_open_left = *left;
		}
	}
	if (*left && lane->vgpu && lane->vgpu->is_wddm_guest &&
	    wddm_desync_log < 8u) {
		u32 idx = (first_open_i != U32_MAX) ? first_open_i : (n ? n - 1u : 0u);
		const struct gsp_phys_gp_entry *e = &ents[idx];
		u32 elen = (e->e1 >> 10) & 0x1fffffu;
		u64 pva = ((u64)(e->e1 & 0xffu) << 32) | (u64)(e->e0 & ~3u);
		u32 head[8] = { 0 };
		u32 show = min_t(u32, elen, 8u);

		wddm_desync_log++;
		if (show && pva >= 0x10000ULL && pva < (1ULL << 40))
			(void)verbatim_read_guest_va_pb(lane, pva, head,
							show * 4u, &cache);
		pr_warn("vgsp-verbatim: WDDM-PB-DESYNC slot=%u hc=0x%x hChan=0x%x n=%u left=%u first_i=%u(left=%u) e0=%08x e1=%08x pb=0x%llx len=%u d0..7=%08x,%08x,%08x,%08x,%08x,%08x,%08x,%08x\n",
			lane->slot, lane->h_client, lane->h_channel, n, *left,
			idx, first_open_left, e->e0, e->e1, pva, elen,
			head[0], head[1], head[2], head[3],
			head[4], head[5], head[6], head[7]);
	}
	return 0;
}

/*
 * M1 tail-scan diagnostics: fetch the last up-to-8 data dwords of the
 * batch from the guest push buffer, walking entries backwards so short
 * trailing entries are included. Missing leading slots stay zero.
 */
#define GSP_VERBATIM_TAIL_SCAN_DW	8u

static int verbatim_read_batch_tail(struct gsp_verbatim_lane *lane,
				    const struct gsp_phys_gp_entry *ents,
				    u32 n, u32 out[GSP_VERBATIM_TAIL_SCAN_DW])
{
	u32 got = 0;
	u32 i;

	if (!lane->vas || !lane->vas->guest_pdb_pa)
		return -ENOENT;
	memset(out, 0, GSP_VERBATIM_TAIL_SCAN_DW * sizeof(out[0]));
	for (i = n; i-- > 0 && got < GSP_VERBATIM_TAIL_SCAN_DW; ) {
		u32 len_dw = (ents[i].e1 >> 10) & 0x1fffffu;
		u32 buf[GSP_VERBATIM_TAIL_SCAN_DW];
		u32 take, k;
		u64 pb_va;
		int ret;

		if (!len_dw)
			continue;	/* zero-length entry has no data */
		pb_va = ((u64)(ents[i].e1 & 0xffu) << 32) |
			(u64)(ents[i].e0 & ~3u);
		if (pb_va < 0x10000ULL || pb_va >= (1ULL << 40))
			return -EINVAL;
		take = min_t(u32, len_dw, GSP_VERBATIM_TAIL_SCAN_DW - got);
		ret = verbatim_read_guest_va(lane,
				pb_va + (u64)(len_dw - take) * 4u,
				buf, take * 4u);
		if (ret)
			return ret;
		for (k = 0; k < take; k++)
			out[GSP_VERBATIM_TAIL_SCAN_DW - got - take + k] =
				buf[k];
		got += take;
	}
	return 0;
}

/*
 * GRWD bit 0: the guest's frame-end cache-maintenance entry.
 *
 * The glcore push ends each frame with a dedicated 4-dword GPFIFO entry
 * whose whole method stream is two channel-class MEM_OP_D writes on
 * subchannel 6 (`2001c00d <op> 2001c00d <op>`; op 0x0d/0x0e = L2
 * PEERMEM/SYSMEM invalidate). Those are virtual-function operations the
 * guest's vGPU host services out of band. Replayed verbatim on the physical
 * USER lane there is no host-software-method handler, so the PBDMA parks on
 * the subchannel-6 method and the flush tail behind it never retires.
 *
 * Only the exact pure shape is matched: LEVEL=MAIN, SYNC=0, four dwords,
 * both headers identical and both payloads a cache-maintenance operation.
 * Anything else (larger pushes, subroutine segments, sync entries) is left
 * untouched.
 */
#define GSP_VERBATIM_MEMOP_D_HDR	0x2001c00du /* INC(1) subch6 m=0x34 */

static bool verbatim_memop_d_inval_word(u32 v)
{
	switch (v >> 27) {
	case 0x0du:	/* NVC46F_MEM_OP_D_OPERATION_L2_PEERMEM_INVALIDATE */
	case 0x0eu:	/* NVC46F_MEM_OP_D_OPERATION_L2_SYSMEM_INVALIDATE */
	case 0x10u:	/* L2_FLUSH_DIRTY */
	case 0x15u:	/* L2_WAIT_FOR_SYS_PENDING_READS */
	case 0x16u:	/* ACCESS_COUNTER_CLR */
		return true;
	default:
		return false;
	}
}

static bool verbatim_entry_is_memop_d_inval(struct gsp_verbatim_lane *lane,
					    const struct gsp_phys_gp_entry *e,
					    u32 *out0, u32 *out1)
{
	u32 len_dw = (e->e1 >> 10) & 0x1fffffu;
	u64 pb_va;
	u32 w[4], i;

	if (out0)
		*out0 = 0;
	if (out1)
		*out1 = 0;
	if (lane->is_ce || (e->e1 & BIT(31)) || (e->e1 & BIT(9)))
		return false;
	/* Only the pure 1- or 2-write cache-maintenance entry. */
	if (len_dw != 2u && len_dw != ARRAY_SIZE(w))
		return false;
	pb_va = ((u64)(e->e1 & 0xffu) << 32) | (u64)(e->e0 & ~3u);
	if (pb_va < 0x10000ULL || pb_va >= (1ULL << 40))
		return false;
	if (verbatim_read_guest_va(lane, pb_va, w, len_dw * 4u))
		return false;
	for (i = 0; i < len_dw; i += 2u) {
		if (w[i] != GSP_VERBATIM_MEMOP_D_HDR ||
		    !verbatim_memop_d_inval_word(w[i + 1u]))
			return false;
	}
	if (out0)
		*out0 = w[0];
	if (out1)
		*out1 = w[1];
	return true;
}

/*
 * NV902D (subch 3) Z-surface zero-clear guard:
 *
 * When guest RM runs with scrub-on-free disabled (VIDMEM_ALLOCS_ARE_CLEARED=0),
 * Vulkan userspace zero-clears fresh 32-bit VIDMEM depth pools (S8Z24/Z24S8)
 * via devImageFill_GF100() with format=__GLfmt_None, which omits
 * NV902D_SET_DST_COLOR_RENDER_TO_ZETA_SURFACE(V=TRUE) (method 0x02b8).
 * On Turing, PROP rejects that 2D write to a Z-kind PTE (0x01..0x05) with a
 * hardware 2D KIND Violation, whereas 3D ZETA requires keeping the Z-kind PTE.
 *
 * Scan MAIN GR pushbuffer entries on VASes that hold any Z-kind PTE. Whenever
 * subch 3 writes SET_DST_OFFSET_UPPER/LOWER (0x0220/0x0224) targeting a Z-kind
 * PTE while method 0x02b8 is FALSE, splice two 2-dword host snippets from
 * hw.va_pb_tail + 0x400/+0x408 to assert 0x02b8=TRUE right before the 2D draw
 * and restore 0x02b8=FALSE right after the trigger (0x060c/0x08ec) or entry end.
 */
#define GSP_VERBATIM_PB_ZETA_TRUE_OFF	0x400u
#define GSP_VERBATIM_PB_ZETA_FALSE_OFF	0x408u
#define GSP_VERBATIM_NV902D_ZETA_HDR	0x200160aeu /* INC(1) subch=3 mthd=0x02b8 */

static bool verbatim_va_is_z_kind(struct gsp_verbatim_vas *vas, u64 va,
				  u32 *kind_out)
{
	struct gsp_verbatim_win *pw;
	u64 pte;
	u32 kind;

	mutex_lock(&vas->mirror_lock);
	pw = verbatim_vas_find_win(vas, (u32)(va >> 21));
	pte = (pw && pw->installed) ?
		le64_to_cpu(pw->host_pte[(va >> 12) & 0x1ffu]) : 0;
	mutex_unlock(&vas->mirror_lock);

	if (!(pte & 1ULL))
		return false;
	kind = (u32)((pte >> 56) & 0xffu);
	if (kind_out)
		*kind_out = kind;
	return kind >= 0x01u && kind <= 0x05u;
}

static inline struct gsp_phys_gp_entry verbatim_make_gp_ent(u64 va, u32 len_dw,
							    u32 flags)
{
	struct gsp_phys_gp_entry g;

	g.e0 = (u32)(va & 0xfffffffcULL);
	g.e1 = (u32)((va >> 32) & 0xffu) | ((len_dw & 0x1fffffu) << 10) |
	       (flags & (BIT(9) | BIT(31)));
	return g;
}

static bool verbatim_patch_emit(struct gsp_phys_gp_entry **out_p,
				u32 *out_n, u32 *out_cap,
				u32 max_cap,
				const struct gsp_phys_gp_entry *orig,
				u32 copy_prefix,
				struct gsp_phys_gp_entry ent)
{
	if (!*out_p) {
		u32 cap = min_t(u32, max_cap, copy_prefix + 64u);
		struct gsp_phys_gp_entry *buf;

		if (copy_prefix + 1u > max_cap)
			return false;
		buf = kvcalloc(cap, sizeof(*buf), GFP_KERNEL);
		if (!buf)
			return false;
		if (copy_prefix)
			memcpy(buf, orig, copy_prefix * sizeof(*buf));
		*out_p = buf;
		*out_n = copy_prefix;
		*out_cap = cap;
	} else if (*out_n >= *out_cap) {
		u32 new_cap = min_t(u32, max_cap, *out_cap * 2u);
		struct gsp_phys_gp_entry *nbuf;

		if (*out_n >= max_cap || new_cap <= *out_cap)
			return false;
		nbuf = kvcalloc(new_cap, sizeof(*nbuf), GFP_KERNEL);
		if (!nbuf)
			return false;
		memcpy(nbuf, *out_p, (*out_n) * sizeof(*nbuf));
		kvfree(*out_p);
		*out_p = nbuf;
		*out_cap = new_cap;
	}
	(*out_p)[(*out_n)++] = ent;
	return true;
}

/*
 * Windows WDDM allocates NV50_DEFERRED_API_CLASS (0x5080, ENG_SW) on every
 * GR0 and CE channel and binds it to subchannel 5 via SET_OBJECT(0x1)
 * (2001a000 00000001) in each channel's init pushbuffer. Physical USER
 * verbatim lanes have no host SW-class object bound, so hardware PBDMA raises
 * NV_PPBDMA_INTR_0_DEVICE (intr 0x00800000, except=0x20) on subch-5 packets.
 * Split GPFIFO entries around subch-5 (and subch-6 SET_OBJECT) packets without
 * modifying guest memory.
 */
static struct gsp_phys_gp_entry *
verbatim_strip_wddm_sw_methods(struct gsp_verbatim_lane *lane,
			       const struct gsp_phys_gp_entry *in_ents,
			       u32 in_n, u32 max_out, u32 *out_n_p)
{
	static u32 sw_strip_log;
	struct verbatim_pb_cache cache = { };
	struct gsp_phys_gp_entry *out = NULL;
	u32 out_n = 0, out_cap = 0;
	u32 cur_left = 0, cur_subch = 0, cur_mthd = 0, cur_dw0 = 0;
	bool pkt_in_entry = false, sync_lost = false;
	u32 i;

	*out_n_p = in_n;
	if (!lane->vgpu || !lane->vgpu->is_wddm_guest || !in_n ||
	    lane->pb_run_left)
		return NULL;
	/*
	 * Subch 5/6 SW methods only appear on KMD VAS (0xff000870) channels and
	 * user-channel init preambles; skip scanning steady-state 3D app draws.
	 */
	if (lane->vas && lane->vas->h_vaspace != 0xff000870u &&
	    lane->batches_submitted >= 4u)
		return NULL;

	for (i = 0; i < in_n; i++) {
		static u32 wddm_pb_dump;
		const struct gsp_phys_gp_entry *e = &in_ents[i];
		u32 len_dw = (e->e1 >> 10) & 0x1fffffu;
		u64 pb_va;
		u32 done = 0, emit_from = 0;
		u32 pkt_start_dw = 0;
		bool first_sub = true, entry_patched = false;
		u32 buf[128];

		pkt_in_entry = false;
		if (sync_lost) {
			if (out && !verbatim_patch_emit(&out, &out_n, &out_cap,
							max_out, in_ents, i, *e))
				goto fail;
			continue;
		}
		if (!len_dw) {
			if (out && !verbatim_patch_emit(&out, &out_n, &out_cap,
							max_out, in_ents, i, *e))
				goto fail;
			continue;
		}
		if (cur_left >= len_dw) {
			/* Whole GPFIFO entry is raw payload data of an open packet. */
			cur_left -= len_dw;
			if (out && !verbatim_patch_emit(&out, &out_n, &out_cap,
							max_out, in_ents, i, *e))
				goto fail;
			continue;
		}
		if (len_dw > GSP_VERBATIM_PB_SCAN_DW_MAX) {
			sync_lost = true;
			if (out && !verbatim_patch_emit(&out, &out_n, &out_cap,
							max_out, in_ents, i, *e))
				goto fail;
			continue;
		}
		pb_va = ((u64)(e->e1 & 0xffu) << 32) | (u64)(e->e0 & ~3u);
		if (pb_va < 0x10000ULL || pb_va >= (1ULL << 40)) {
			sync_lost = true;
			if (out && !verbatim_patch_emit(&out, &out_n, &out_cap,
							max_out, in_ents, i, *e))
				goto fail;
			continue;
		}

		while (done < len_dw) {
			u32 chunk = min_t(u32, len_dw - done, ARRAY_SIZE(buf));
			u32 k;

			if (verbatim_read_guest_va_pb(lane,
						      pb_va + (u64)done * 4u,
						      buf, chunk * 4u, &cache)) {
				sync_lost = true;
				goto abort_entry;
			}
			if (done == 0 && !lane->is_ce &&
			    READ_ONCE(gsp_phys_verbatim_debug) >= 1u &&
			    lane->slot >= 7u && wddm_pb_dump < 6u) {
				u32 show = min_t(u32, chunk, 64u);
				u32 di;

				wddm_pb_dump++;
				pr_info("vgsp-verbatim: WDDM-PB-DUMP slot=%u hc=0x%x hChan=0x%x pb=0x%llx ndw=%u:\n",
					lane->slot, lane->h_client,
					lane->h_channel, pb_va, len_dw);
				for (di = 0; di < show; di += 8u) {
					pr_info("vgsp-verbatim:   +%02u: %08x %08x %08x %08x %08x %08x %08x %08x\n",
						di,
						di + 0u < show ? buf[di + 0u] : 0u,
						di + 1u < show ? buf[di + 1u] : 0u,
						di + 2u < show ? buf[di + 2u] : 0u,
						di + 3u < show ? buf[di + 3u] : 0u,
						di + 4u < show ? buf[di + 4u] : 0u,
						di + 5u < show ? buf[di + 5u] : 0u,
						di + 6u < show ? buf[di + 6u] : 0u,
						di + 7u < show ? buf[di + 7u] : 0u);
				}
			}

			for (k = 0; k < chunk; k++) {
				u32 dw_idx = done + k;
				u32 d = buf[k];
				bool pkt_done = false;

				if (cur_left == 0) {
					u32 op = (d >> 29) & 7u;
					bool end_seg = false;

					if (d == 0)
						continue;
					pkt_start_dw = dw_idx;
					pkt_in_entry = true;
					cur_subch = (d >> 13) & 7u;
					cur_mthd = (d & 0xfffu) << 2;
					cur_dw0 = 0;
					cur_left = verbatim_pbdma_hdr_count(d, &end_seg);
					if (end_seg)
						goto abort_entry;
					if (cur_left == 0) {
						if (op == 4u)
							cur_dw0 = (d >> 16) & 0x1fffu;
						pkt_done = true;
					}
				} else {
					if (pkt_in_entry &&
					    dw_idx == pkt_start_dw + 1u)
						cur_dw0 = d;
					cur_left--;
					if (cur_left == 0)
						pkt_done = true;
				}

				if (!pkt_done)
					continue;

				if (pkt_in_entry &&
				    ((cur_subch == 5u &&
				      (cur_mthd == 0x0000u ||
				       cur_mthd == 0x0200u)) ||
				     (cur_subch == 6u && cur_mthd == 0x0000u))) {
					u32 slice_len = pkt_start_dw - emit_from;
					u32 fl = first_sub ?
						 (e->e1 & (BIT(31) | BIT(9))) :
						 (e->e1 & BIT(9));

					if (slice_len) {
						if (!verbatim_patch_emit(&out, &out_n,
								&out_cap, max_out,
								in_ents, i,
								verbatim_make_gp_ent(
									pb_va + (u64)emit_from * 4u,
									slice_len, fl)))
							goto fail;
						first_sub = false;
					} else if (!out) {
						/* Materialize output array with prior entries. */
						out_cap = max_t(u32, i + 4u, 16u);
						if (out_cap > max_out)
							out_cap = max_out;
						out = kvcalloc(out_cap, sizeof(*out),
							       GFP_KERNEL);
						if (!out)
							goto fail;
						if (i) {
							memcpy(out, in_ents,
							       i * sizeof(*out));
							out_n = i;
						}
					}
					emit_from = dw_idx + 1u;
					entry_patched = true;
					if (cur_mthd != 0x0000u) {
						pr_info_ratelimited("vgsp-verbatim: WDDM-SW-STRIP non-SET_OBJECT slot=%u hc=0x%x hChan=0x%x subch=%u mthd=0x%x dw0=0x%x\n",
								    lane->slot,
								    lane->h_client,
								    lane->h_channel,
								    cur_subch,
								    cur_mthd,
								    cur_dw0);
					} else if (sw_strip_log < 16u) {
						sw_strip_log++;
						pr_info("vgsp-verbatim: WDDM-SW-STRIP SET_OBJECT slot=%u hc=0x%x hChan=0x%x subch=%u dw0=0x%x pb=0x%llx+%u..%u/%u\n",
							lane->slot,
							lane->h_client,
							lane->h_channel,
							cur_subch, cur_dw0,
							pb_va, pkt_start_dw,
							dw_idx + 1u, len_dw);
					}
				}
			}
			done += chunk;
		}

abort_entry:
		if (entry_patched) {
			if (emit_from < len_dw) {
				u32 fl = first_sub ?
					 (e->e1 & (BIT(31) | BIT(9))) :
					 (e->e1 & BIT(9));

				if (!verbatim_patch_emit(&out, &out_n, &out_cap,
						max_out, in_ents, i,
						verbatim_make_gp_ent(
							pb_va + (u64)emit_from * 4u,
							len_dw - emit_from, fl)))
					goto fail;
			}
		} else if (out) {
			if (!verbatim_patch_emit(&out, &out_n, &out_cap,
						 max_out, in_ents, i, *e))
				goto fail;
		}
	}

	if (!out)
		return NULL;
	*out_n_p = out_n;
	return out;

fail:
	kvfree(out);
	*out_n_p = in_n;
	return NULL;
}

/*
 * Windows WDDM D3D11/D3D12/OpenGL/DWM command submission uses GPU-side
 * self-modifying GPFIFO rings: a subch-4 (NVC5B5) LAUNCH_DMA inside a
 * batch copies indirect command-buffer GPFIFO entries directly into the
 * channel's own GPFIFO ring ahead of the current entry (replacing NOP
 * placeholders). Because verbatim replay stages entries from the guest
 * ring into a separate host ring, any entry past that LAUNCH_DMA would
 * replay stale NOP placeholders unless we cut the batch immediately
 * after the LAUNCH_DMA, let hardware retire the copy into the guest
 * ring, and re-read the freshly patched entries on the next tick.
 */
static inline u64 verbatim_selfmod_dst(u32 hi, u32 lo)
{
	return ((u64)(hi & 0xffu) << 32) | (u64)lo;
}

static u32 verbatim_wddm_gpfifo_selfmod_cut(struct gsp_verbatim_lane *lane,
					    const struct gsp_phys_gp_entry *ents,
					    u32 n, bool *hit_out,
					    u32 *open_left_out,
					    u32 *last_closed_out)
{
	static u32 split_log;
	struct verbatim_pb_cache cache = { };
	struct gsp_verbatim_selfmod_state sm, sm_closed, sm_prev1, sm_prev2;
	u64 ring_lo, ring_hi;
	u32 cur_left = 0, prev_left_1 = 0, prev_left_2 = 0;
	u32 cur_mthd = 0, cur_op = 0, cur_subch = 0;
	u32 last_closed = 0;
	bool selfmod_hit = false;
	u64 selfmod_dst = 0;
	u32 i;

	if (hit_out)
		*hit_out = false;
	if (open_left_out)
		*open_left_out = 0;
	if (last_closed_out)
		*last_closed_out = n;
	if (!lane || !lane->vgpu || !lane->vgpu->is_wddm_guest ||
	    !lane->guest_gpfifo_va ||
	    !lane->guest_gpfifo_entries || lane->pb_run_left || !n)
		return n;

	sm = lane->selfmod;
	sm_closed = sm;
	sm_prev1 = sm;
	sm_prev2 = sm;
	ring_lo = lane->guest_gpfifo_va;
	ring_hi = ring_lo + (u64)lane->guest_gpfifo_entries * 8ULL;

	for (i = 0; i < n; i++) {
		const struct gsp_phys_gp_entry *e = &ents[i];
		struct gsp_verbatim_selfmod_state sm_entry = sm;
		u32 len_dw = (e->e1 >> 10) & 0x1fffffu;
		u64 pb_va = ((u64)(e->e1 & 0xffu) << 32) | (u64)(e->e0 & ~3u);
		u32 done = 0;
		u32 buf[64];
		u32 entry_left = cur_left;

		if (!len_dw) {
			/*
			 * Windows WDDM KMD submission preamble ends with a
			 * MAIN-level GP_ENTRY1_SYNC_WAIT barrier (e0=0,
			 * e1=0x80000000) right after ACQ(prev_fence) /
			 * REL(started_fence) / ACQ(0x120001240 == 0xfeed) and
			 * before the 64-entry prefetch drain + self-modifying
			 * LAUNCH_DMA (H1[67]). During DxgkDdiPreemptCommand,
			 * nvlddmkm cancels queued-but-unstarted packets by
			 * patching guest GPFIFO entries after this barrier (or
			 * before H1[0]) while holding 0x120001240. Because
			 * verbatim replay copies into a separate host GPFIFO
			 * ring, staging entries past this barrier would replay
			 * a stale pre-cancel LAUNCH_DMA and execute the same
			 * UMD DMA buffer twice (triggering PGRAPH 0x00bd).
			 * Cut strictly before H1[0] when preceded by a prior
			 * packet (ONLY if prev_left_2 == 0 so we never chop
			 * an open multi-entry method packet in half!), and
			 * strictly after H1[2] SYNC otherwise.
			 * Skip i==0 (GP[0] immediately after a retired selfmod
			 * LAUNCH_DMA tail) since the hardware tail already
			 * retired the preceding copy.
			 */
			if (i > 0u && e->e0 == 0u && e->e1 == 0x80000000u &&
			    cur_left == 0) {
				u32 sync_cut;

				if (i >= 3u && prev_left_2 == 0 &&
				    prev_left_1 == 0 &&
				    (ents[i - 2u].e1 & BIT(9)) &&
				    !(ents[i - 1u].e1 & BIT(9))) {
					sync_cut = i - 2u;
					lane->selfmod = sm_prev2;
				} else {
					sync_cut = i + 1u;
					lane->selfmod = sm;
				}
				if (hit_out)
					*hit_out = true;
				if (last_closed_out)
					*last_closed_out = sync_cut;
				return sync_cut;
			}
			if (cur_left == 0) {
				last_closed = i + 1u;
				sm_closed = sm;
			}
			sm_prev2 = sm_prev1;
			sm_prev1 = sm_entry;
			prev_left_2 = prev_left_1;
			prev_left_1 = entry_left;
			continue;
		}
		if (cur_left >= len_dw) {
			cur_left -= len_dw;
			if (cur_left == 0) {
				if (selfmod_hit) {
					lane->selfmod = sm;
					if (hit_out)
						*hit_out = true;
					if (last_closed_out)
						*last_closed_out = i + 1u;
					if (i + 1u < n && split_log < 16u) {
						split_log++;
						pr_info("vgsp-verbatim: WDDM-SELFMOD-SPLIT slot=%u hc=0x%x hChan=0x%x cut=%u/%u dst=0x%llx (ring_idx=%llu)\n",
							lane->slot,
							lane->h_client,
							lane->h_channel,
							i + 1u, n, selfmod_dst,
							(selfmod_dst - ring_lo) >> 3);
					}
					return i + 1u;
				}
				last_closed = i + 1u;
				sm_closed = sm;
			}
			sm_prev2 = sm_prev1;
			sm_prev1 = sm_entry;
			prev_left_2 = prev_left_1;
			prev_left_1 = entry_left;
			continue;
		}
		if (len_dw > GSP_VERBATIM_PB_SCAN_DW_MAX ||
		    pb_va < 0x10000ULL || pb_va >= (1ULL << 40)) {
			cur_left = 0;
			last_closed = n;
			sm_closed = sm;
			break;
		}

		while (done < len_dw) {
			u32 chunk = min_t(u32, len_dw - done, ARRAY_SIZE(buf));
			u32 k;
			bool end_seg = false;

			if (verbatim_read_guest_va_pb(lane,
						      pb_va + (u64)done * 4u,
						      buf, chunk * 4u, &cache))
				return n;
			for (k = 0; k < chunk; k++) {
				u32 d = buf[k];

				if (cur_left == 0) {
					if (d == 0)
						continue;
					cur_op = (d >> 29) & 7u;
					cur_subch = (d >> 13) & 7u;
					cur_mthd = (d & 0xfffu) << 2;
					cur_left = verbatim_pbdma_hdr_count(d, &end_seg);
					if (end_seg) {
						done = len_dw;
						break;
					}
					if (cur_left == 0 && cur_op == 4u) {
						/* IMMD_DATA_METHOD on LAUNCH_DMA */
						if (cur_subch == 4u &&
						    cur_mthd == 0x0300u &&
						    sm.ce_have_hi &&
						    sm.ce_have_lo) {
							u64 dst_va = verbatim_selfmod_dst(sm.ce_hi,
											  sm.ce_lo);

							if (dst_va >= ring_lo && dst_va < ring_hi) {
								selfmod_hit = true;
								selfmod_dst = dst_va;
							}
						} else if (cur_subch == 2u &&
							   cur_mthd == 0x01b0u &&
							   sm.i2m_have_hi &&
							   sm.i2m_have_lo) {
							u64 dst_va =
								verbatim_selfmod_dst(
									sm.i2m_hi,
									sm.i2m_lo);

							if (dst_va >= ring_lo && dst_va < ring_hi) {
								selfmod_hit = true;
								selfmod_dst = dst_va;
							}
						} else if ((cur_subch == 0u || cur_subch == 1u) &&
							   cur_mthd == 0x01b0u &&
							   sm.gr_have_hi &&
							   sm.gr_have_lo) {
							u64 dst_va = verbatim_selfmod_dst(sm.gr_hi,
											  sm.gr_lo);

							if (dst_va >= ring_lo && dst_va < ring_hi) {
								selfmod_hit = true;
								selfmod_dst = dst_va;
							}
						}
					}
				} else {
					if (cur_subch == 4u) {
						if (cur_mthd == 0x0408u) {
							sm.ce_hi = d;
							sm.ce_have_hi = true;
						} else if (cur_mthd == 0x040cu) {
							sm.ce_lo = d;
							sm.ce_have_lo = true;
						} else if (cur_mthd == 0x0300u &&
							   sm.ce_have_hi &&
							   sm.ce_have_lo) {
							u64 dst_va = verbatim_selfmod_dst(sm.ce_hi,
											  sm.ce_lo);

							if (dst_va >= ring_lo && dst_va < ring_hi) {
								selfmod_hit = true;
								selfmod_dst = dst_va;
							}
						}
					} else if (cur_subch == 2u) {
						if (cur_mthd == 0x0188u) {
							sm.i2m_hi = d;
							sm.i2m_have_hi = true;
						} else if (cur_mthd == 0x018cu) {
							sm.i2m_lo = d;
							sm.i2m_have_lo = true;
						} else if (cur_mthd == 0x01b0u &&
							   sm.i2m_have_hi &&
							   sm.i2m_have_lo) {
							u64 dst_va =
								verbatim_selfmod_dst(
									sm.i2m_hi,
									sm.i2m_lo);

							if (dst_va >= ring_lo && dst_va < ring_hi) {
								selfmod_hit = true;
								selfmod_dst = dst_va;
							}
						}
					} else if (cur_subch == 0u || cur_subch == 1u) {
						if (cur_mthd == 0x0188u) {
							sm.gr_hi = d;
							sm.gr_have_hi = true;
						} else if (cur_mthd == 0x018cu) {
							sm.gr_lo = d;
							sm.gr_have_lo = true;
						} else if (cur_mthd == 0x01b0u &&
							   sm.gr_have_hi &&
							   sm.gr_have_lo) {
							u64 dst_va = verbatim_selfmod_dst(sm.gr_hi,
											  sm.gr_lo);

							if (dst_va >= ring_lo && dst_va < ring_hi) {
								selfmod_hit = true;
								selfmod_dst = dst_va;
							}
						}
					}
					if (cur_op == 1u || cur_op == 0u) {
						cur_mthd += 4u;
					} else if (cur_op == 5u) {
						cur_mthd += 4u;
						cur_op = 3u;
					}
					cur_left--;
				}
			}
			done += chunk;
		}
		if (cur_left == 0) {
			if (selfmod_hit) {
				lane->selfmod = sm;
				if (hit_out)
					*hit_out = true;
				if (last_closed_out)
					*last_closed_out = i + 1u;
				if (i + 1u < n && split_log < 16u) {
					split_log++;
					pr_info("vgsp-verbatim: WDDM-SELFMOD-SPLIT slot=%u hc=0x%x hChan=0x%x cut=%u/%u dst=0x%llx (ring_idx=%llu)\n",
						lane->slot, lane->h_client,
						lane->h_channel, i + 1u, n,
						selfmod_dst,
						(selfmod_dst - ring_lo) >> 3);
				}
				return i + 1u;
			}
			last_closed = i + 1u;
			sm_closed = sm;
		}
		sm_prev2 = sm_prev1;
		sm_prev1 = sm_entry;
		prev_left_2 = prev_left_1;
		prev_left_1 = entry_left;
	}
	if (cur_left) {
		lane->selfmod = sm_closed;
		if (open_left_out)
			*open_left_out = cur_left;
		if (last_closed_out)
			*last_closed_out = last_closed;
		return n;
	}
	lane->selfmod = sm;
	return n;
}

static void verbatim_wddm_sem_audit(struct gsp_verbatim_lane *lane)
{
	static u32 audit_batches;
	struct verbatim_pb_cache cache = { };
	u32 i, found = 0;

	if (!lane || !lane->vgpu || !lane->vgpu->is_wddm_guest ||
	    lane->is_ce || lane->slot < 11u || !lane->batch_buf ||
	    !lane->perf_n || !lane->vas ||
	    READ_ONCE(gsp_phys_verbatim_debug) < 2u)
		return;
	if (audit_batches >= 12u)
		return;
	audit_batches++;

	for (i = 0; i < lane->perf_n && found < 64u; i++) {
		const struct gsp_phys_gp_entry *e = &lane->batch_buf[i];
		u32 len_dw = (e->e1 >> 10) & 0x1fffffu;
		u64 pb_va = ((u64)(e->e1 & 0xffu) << 32) | (u64)(e->e0 & ~3u);
		u32 done = 0, cur_left = 0, cur_subch = 0, cur_mthd = 0;
		u32 cur_idx = 0, args[6] = { 0 };
		u32 buf[128];

		if (!len_dw || len_dw > GSP_VERBATIM_PB_SCAN_DW_MAX ||
		    pb_va < 0x10000ULL || pb_va >= (1ULL << 40))
			continue;

		while (done < len_dw && found < 64u) {
			u32 chunk = min_t(u32, len_dw - done, ARRAY_SIZE(buf));
			u32 k;

			if (verbatim_read_guest_va_pb(lane,
						      pb_va + (u64)done * 4u,
						      buf, chunk * 4u, &cache))
				break;
			for (k = 0; k < chunk && found < 64u; k++) {
				u32 d = buf[k];
				bool pkt_done = false;

				if (cur_left == 0) {
					u32 op = (d >> 29) & 7u;

					if (d == 0)
						continue;
					cur_subch = (d >> 13) & 7u;
					cur_mthd = (d & 0xfffu) << 2;
					cur_idx = 0;
					memset(args, 0, sizeof(args));
					if (op == 1u || op == 3u || op == 5u) {
						cur_left = (d >> 16) & 0x1fffu;
						if (!cur_left)
							pkt_done = true;
					} else {
						args[0] = (d >> 16) & 0x1fffu;
						cur_idx = 1u;
						pkt_done = true;
					}
				} else {
					if (cur_idx < ARRAY_SIZE(args))
						args[cur_idx] = d;
					cur_idx++;
					cur_left--;
					if (!cur_left)
						pkt_done = true;
				}
				if (!pkt_done)
					continue;
				if (cur_mthd == 0x0008u)
					continue;
				if (lane->inflight_seq == 2u ||
				    lane->inflight_seq == 3u ||
				    cur_mthd == 0x0010u || cur_mthd == 0x005cu ||
				    cur_mthd == 0x01dcu || cur_mthd == 0x0240u ||
				    cur_mthd == 0x06c0u || cur_mthd == 0x1b00u ||
				    cur_mthd == 0x0020u || cur_mthd == 0x0100u) {
					u64 sva = 0, pa = 0;
					u32 ap = 0, actual = 0xdeadbeefu;
					int wrc = -1;

					if (cur_mthd == 0x0010u ||
					    cur_mthd == 0x01dcu ||
					    cur_mthd == 0x0240u ||
					    cur_mthd == 0x06c0u ||
					    cur_mthd == 0x1b00u)
						sva = ((u64)args[0] << 32) | args[1];
					else if (cur_mthd == 0x005cu)
						sva = ((u64)args[1] << 32) | args[0];
					if (sva) {
						wrc = verbatim_guest_walk_va(
							lane->vgpu,
							lane->vas->guest_pdb_pa,
							lane->vas->guest_pdb_entries,
							lane->vas->guest_pdb_vidmem,
							sva, &pa, &ap);
						if (!wrc)
							verbatim_guest_read_locked(
								lane->vgpu, NULL,
								pa, ap, &actual,
								4, false);
					}
					pr_info("vgsp-verbatim: WDDM-AUDIT slot=%u seq=%u ent=%u/%u sub=%u mthd=0x%x n=%u a=[%08x %08x %08x %08x %08x] sva=0x%llx wrc=%d pa=0x%llx ap=%u mem=0x%08x\n",
						lane->slot, lane->inflight_seq,
						i, lane->perf_n, cur_subch,
						cur_mthd, cur_idx,
						args[0], args[1], args[2],
						args[3], args[4], sva, wrc, pa,
						ap, actual);
					found++;
				}
			}
			done += chunk;
		}
	}
	if (!found)
		pr_info("vgsp-verbatim: WDDM-AUDIT slot=%u seq=%u ents=%u NO sem/setobj methods found\n",
			lane->slot, lane->inflight_seq, lane->perf_n);
}

static struct gsp_phys_gp_entry *
verbatim_patch_2d_zeta_clear(struct gsp_verbatim_lane *lane,
			     const struct gsp_phys_gp_entry *in_ents,
			     u32 in_n, u32 max_out, u32 *out_n_p)
{
	struct verbatim_pb_cache cache = { };
	struct gsp_phys_gp_entry *out = NULL;
	u32 out_n = 0, out_cap = 0;
	u32 i;
	bool dst_c_to_z = false;
	bool have_hi = false, have_lo = false, pending_z = false;
	u32 dst_hi = 0, dst_lo = 0;
	u32 cur_left = 0, cur_op = 0, cur_subch = 0, cur_mthd = 0;
	u64 va_true, va_false;
	bool snippets_ready = false;

	*out_n_p = in_n;
	if (lane->is_ce || !lane->vas || !lane->vas->has_z_kind ||
	    (lane->vgpu && lane->vgpu->is_wddm_guest) ||
	    lane->pb_run_left || !lane->hw.ready ||
	    !lane->hw.c[GSP_PHYS_HW_C_PB_TAIL].va)
		return NULL;

	va_true = lane->hw.va_pb_tail + GSP_VERBATIM_PB_ZETA_TRUE_OFF;
	va_false = lane->hw.va_pb_tail + GSP_VERBATIM_PB_ZETA_FALSE_OFF;

	for (i = 0; i < in_n; i++) {
		const struct gsp_phys_gp_entry *e = &in_ents[i];
		u32 len_dw = (e->e1 >> 10) & 0x1fffffu;
		u64 pb_va;
		u32 done = 0, emit_from = 0;
		u32 pkt_start_dw = 0;
		bool first_sub = true;
		bool saw_trigger = false, saw_02b8 = false;
		bool entry_patched = false;
		u32 buf[128];

		if (cur_left >= len_dw) {
			/* Whole GPFIFO entry is raw payload of an open packet. */
			cur_left -= len_dw;
			if (out && !verbatim_patch_emit(&out, &out_n, &out_cap,
							max_out, in_ents, i, *e))
				goto fail;
			continue;
		}
		if (!len_dw || (e->e1 & BIT(9)) ||
		    len_dw > GSP_VERBATIM_PB_SCAN_DW_MAX) {
			cur_left = 0;
			if (out && !verbatim_patch_emit(&out, &out_n, &out_cap,
							max_out, in_ents, i, *e))
				goto fail;
			continue;
		}

		pb_va = ((u64)(e->e1 & 0xffu) << 32) | (u64)(e->e0 & ~3u);
		if (pb_va < 0x10000ULL || pb_va >= (1ULL << 40)) {
			if (out && !verbatim_patch_emit(&out, &out_n, &out_cap,
							max_out, in_ents, i, *e))
				goto fail;
			continue;
		}

		while (done < len_dw) {
			u32 chunk = min_t(u32, len_dw - done, ARRAY_SIZE(buf));
			u32 k;

			if (verbatim_read_guest_va_pb(lane,
						      pb_va + (u64)done * 4u,
						      buf, chunk * 4u, &cache))
				goto abort_entry;

			for (k = 0; k < chunk; k++) {
				u32 dw_idx = done + k;
				u32 d = buf[k];
				bool pkt_done = false;

				if (cur_left == 0) {
					u32 op = (d >> 29) & 7u;
					u32 subch = (d >> 13) & 7u;
					u32 mthd = (d & 0xfffu) << 2;
					bool end_seg = false;

					pkt_start_dw = dw_idx;
					cur_op = op;
					cur_subch = subch;
					cur_mthd = mthd;
					saw_trigger = false;
					saw_02b8 = false;

					cur_left = verbatim_pbdma_hdr_count(d, &end_seg);
					if (end_seg)
						goto abort_entry;
					if (cur_left == 0) {
						if (op == 4u && subch == 3u &&
						    mthd == 0x02b8u) {
							dst_c_to_z = !!((d >> 16) & 1u);
							saw_02b8 = true;
						}
						pkt_done = true;
					}
				} else {
					if (cur_subch == 3u) {
						if (cur_mthd == 0x0220u) {
							dst_hi = d;
							have_hi = true;
						} else if (cur_mthd == 0x0224u) {
							dst_lo = d;
							have_lo = true;
						} else if (cur_mthd == 0x02b8u) {
							dst_c_to_z = !!(d & 1u);
							saw_02b8 = true;
						} else if (cur_mthd == 0x060cu ||
							   cur_mthd == 0x08ecu) {
							saw_trigger = true;
						}
					}
					if (cur_op == 1u || cur_op == 0u) {
						cur_mthd += 4u;
					} else if (cur_op == 5u) {
						cur_mthd += 4u;
						cur_op = 3u;
					}
					cur_left--;
					if (cur_left == 0)
						pkt_done = true;
				}

				if (!pkt_done)
					continue;

				if (have_hi && have_lo) {
					u64 dst_va = ((u64)(dst_hi & 0xffu) << 32) |
						     (u64)dst_lo;
					u32 zkind = 0;
					bool is_z = verbatim_va_is_z_kind(
							lane->vas, dst_va, &zkind);

					have_lo = false;
					if (is_z && !dst_c_to_z && !pending_z) {
						u32 next_dw = dw_idx + 1u;
						u32 slice_len = next_dw - emit_from;
						u32 fl = first_sub ? (e->e1 & BIT(31)) : 0u;

						if (!snippets_ready) {
							u32 *sp = (u32 *)((u8 *)lane->hw.c[GSP_PHYS_HW_C_PB_TAIL].va +
									  GSP_VERBATIM_PB_ZETA_TRUE_OFF);

							sp[0] = GSP_VERBATIM_NV902D_ZETA_HDR;
							sp[1] = 1u;
							sp[2] = GSP_VERBATIM_NV902D_ZETA_HDR;
							sp[3] = 0u;
							/* Ensure preceding writes complete before device MMIO/doorbell */
							wmb();
							snippets_ready = true;
						}
						if (slice_len) {
							if (!verbatim_patch_emit(&out, &out_n, &out_cap,
									max_out, in_ents, i,
									verbatim_make_gp_ent(
										pb_va + (u64)emit_from * 4u,
										slice_len, fl)))
								goto fail;
							first_sub = false;
						}
						if (!verbatim_patch_emit(&out, &out_n, &out_cap,
								max_out, in_ents, i,
								verbatim_make_gp_ent(va_true, 2u, 0u)))
							goto fail;
						emit_from = next_dw;
						pending_z = true;
						entry_patched = true;
						if (lane->zeta_2d_patch_log < GSP_VERBATIM_DBG1_CAP) {
							lane->zeta_2d_patch_log++;
							pr_info("vgsp-verbatim: NV902D-ZETA-GUARD slot=%u hc=0x%x hChan=0x%x dst_va=0x%llx kind=0x%02x pb=0x%llx+%u/%u (splicing 0x02b8=TRUE)\n",
								lane->slot, lane->h_client,
								lane->h_channel, dst_va, zkind,
								pb_va, next_dw, len_dw);
						}
					} else if (!is_z && pending_z) {
						u32 slice_len = pkt_start_dw - emit_from;
						u32 fl = first_sub ? (e->e1 & BIT(31)) : 0u;

						if (slice_len) {
							if (!verbatim_patch_emit(&out, &out_n, &out_cap,
									max_out, in_ents, i,
									verbatim_make_gp_ent(
										pb_va + (u64)emit_from * 4u,
										slice_len, fl)))
								goto fail;
							first_sub = false;
						}
						if (!verbatim_patch_emit(&out, &out_n, &out_cap,
								max_out, in_ents, i,
								verbatim_make_gp_ent(va_false, 2u, 0u)))
							goto fail;
						emit_from = pkt_start_dw;
						pending_z = false;
						entry_patched = true;
					}
				}

				if (pending_z && saw_02b8) {
					/* Guest explicitly updated 0x02b8; drop our guard. */
					pending_z = false;
				} else if (pending_z && saw_trigger) {
					u32 next_dw = dw_idx + 1u;
					u32 slice_len = next_dw - emit_from;
					u32 fl = first_sub ? (e->e1 & BIT(31)) : 0u;

					if (slice_len) {
						if (!verbatim_patch_emit(&out, &out_n, &out_cap,
								max_out, in_ents, i,
								verbatim_make_gp_ent(
									pb_va + (u64)emit_from * 4u,
									slice_len, fl)))
							goto fail;
						first_sub = false;
					}
					if (!verbatim_patch_emit(&out, &out_n, &out_cap,
							max_out, in_ents, i,
							verbatim_make_gp_ent(va_false, 2u, 0u)))
						goto fail;
					emit_from = next_dw;
					pending_z = false;
					entry_patched = true;
				}
			}
			done += chunk;
		}

abort_entry:
		if (entry_patched) {
			if (emit_from < len_dw) {
				u32 fl = first_sub ? (e->e1 & BIT(31)) : 0u;

				if (!verbatim_patch_emit(&out, &out_n, &out_cap,
						max_out, in_ents, i,
						verbatim_make_gp_ent(
							pb_va + (u64)emit_from * 4u,
							len_dw - emit_from, fl)))
					goto fail;
			}
		} else if (out) {
			if (!verbatim_patch_emit(&out, &out_n, &out_cap,
						 max_out, in_ents, i, *e))
				goto fail;
		}
	}

	if (pending_z && out) {
		if (!verbatim_patch_emit(&out, &out_n, &out_cap,
					 max_out, in_ents, in_n,
					 verbatim_make_gp_ent(va_false, 2u, 0u)))
			goto fail;
	}

	if (out) {
		*out_n_p = out_n;
		return out;
	}
	return NULL;

fail:
	kvfree(out);
	*out_n_p = in_n;
	return NULL;
}

/*
 * GRWD bit 1: acquire satisfaction. The FE latches the acquire's address,
 * payload and operation word (0 = equal, bit16 = GE). A word already at or
 * past the payload is never rewritten (forward-only, like every other
 * release); a poison 0xffffffff or a small behind delta is authorable.
 */
static bool verbatim_sem_satisfied(u32 cur, u32 pay, bool ge)
{
	return ge ? (s32)(cur - pay) >= 0 : cur == pay;
}

static bool verbatim_sem_authorable(u32 cur, u32 pay, bool ge)
{
	if (verbatim_sem_satisfied(cur, pay, ge))
		return false;
	if (cur == 0xffffffffu)
		return true;
	if (!ge && (s32)(cur - pay) > 0)
		return false;
	return (u32)(pay - cur) <= GSP_VERBATIM_GRWD_DELTA_MAX;
}

/*
 * Decode the BL->PITCH copy operands (src/dst VA, byte count) from one
 * guest pushbuffer entry, mirroring the software path's DMA 0x70e layout.
 */
static bool verbatim_ce_decode_entry(struct gsp_verbatim_lane *lane,
				     const struct gsp_phys_gp_entry *e,
				     u64 *src, u64 *dst, u32 *bytes,
				     u32 *dma_out)
{
	u32 len_dw = (e->e1 >> 10) & 0x1fffffu;
	u64 pb_va;
	static u8 buf[1024];	/* service thread only, serialized by L1 */
	u32 len, off = 0;
	u64 off_in = 0, off_out = 0;
	u32 have_in = 0, have_out = 0, dma = 0, w = 0, h = 0;

	if (!len_dw || !lane->vas)
		return false;
	pb_va = ((u64)(e->e1 & 0xffu) << 32) | (u64)(e->e0 & ~3u);
	len = min_t(u32, len_dw * 4u, sizeof(buf));
	if (!pb_va || !len || verbatim_read_guest_va(lane, pb_va, buf, len))
		return false;

	while (off + 4u <= len) {
		u32 hdr, op, count, addr, w0;
		u64 end;

		memcpy(&hdr, buf + off, 4);
		if (!hdr) {
			off += 4;
			continue;
		}
		op = (hdr >> 29) & 0x7u;
		count = (hdr >> 16) & 0xfffu;
		addr = (hdr & 0x1fffu) << 2;
		if (op == 4u && addr == 0x300u) {
			u32 d = (hdr >> 16) & 0x1fffu;

			if ((d & 0x3u) && !(dma & 0x3u)) {
				dma = d;
				if (have_in && have_out && w && h)
					break;
			}
			off += 4;
			continue;
		}
		if (op == 0u || op == 2u || op == 4u || op == 7u) {
			off += 4;
			continue;
		}
		if (op != 1u && op != 3u && op != 5u)
			break;
		if (!count)
			break;
		end = (u64)off + 4u + (u64)count * 4u;
		if (end > len)
			break;
		if (addr >= 0x400u && addr <= 0x41cu) {
			u32 k;

			for (k = 0; k < count; k++) {
				if (off + 4u + 4u * k + 4u > len)
					break;
				memcpy(&w0, buf + off + 4u + 4u * k, 4);
				switch (addr + 4u * k) {
				case 0x400u:
					off_in = (off_in & 0xffffffffULL) |
						 ((u64)(w0 & 0x1ffffu) << 32);
					have_in = 1;
					break;
				case 0x404u:
					off_in = (off_in & ~0xffffffffULL) | w0;
					have_in = 1;
					break;
				case 0x408u:
					off_out = (off_out & 0xffffffffULL) |
						  ((u64)(w0 & 0x1ffffu) << 32);
					have_out = 1;
					break;
				case 0x40cu:
					off_out = (off_out & ~0xffffffffULL) | w0;
					have_out = 1;
					break;
				case 0x418u:
					w = w0;
					break;
				case 0x41cu:
					h = w0;
					break;
				}
			}
		} else if (addr == 0x300u && count) {
			u32 d;

			/*
			 * Latch the first real data-transfer LAUNCH_DMA
			 * ((d & 3) != 0); trailing semaphore-only 0x300
			 * writes (0x14/0x0c) have DATA_TRANSFER_TYPE=NONE
			 * and must not clobber it.
			 */
			memcpy(&d, buf + off + 4u, 4);
			if ((d & 0x3u) && !(dma & 0x3u)) {
				dma = d;
				if (have_in && have_out && w && h)
					break;
			}
		}
		off += 4u + count * 4u;
	}

	if (!have_in || !have_out || !w || !h || !(dma & 0x3u) ||
	    (dma & 0x80u) || !(dma & 0x100u) || !(dma & 0x400u))
		return false;
	*src = off_in;
	*dst = off_out;
	*bytes = w * 4u * h;
	if (dma_out)
		*dma_out = dma;
	return true;
}

static void verbatim_ce_coverage_locked(struct gsp_verbatim_lane *lane,
					u64 src, u64 dst, u32 bytes, u32 dma)
{
	struct gsp_verbatim_vas *vas = lane->vas;
	struct gsp_verbatim_win *sw, *dw;
	u32 src_win = (u32)(src >> 21), dst_win = (u32)(dst >> 21);
	u32 src_slot = (u32)((src >> 12) & 0x1ffu);
	u32 dst_slot = (u32)((dst >> 12) & 0x1ffu);
	bool src_inst = false, dst_inst = false;
	bool src_pte = false, dst_pte = false;
	u64 pre_src8 = 0, pre_dst8 = 0;
	int src_rc, dst_rc;
	u32 nwins;

	if (!vas || !READ_ONCE(gsp_phys_verb_full_mirror))
		return;
	if (lane->ce_cov_log >= GSP_VERBATIM_CE_COV_CAP)
		return;

	mutex_lock(&vas->mirror_lock);
	sw = verbatim_vas_find_win(vas, src_win);
	dw = verbatim_vas_find_win(vas, dst_win);
	src_inst = sw && sw->installed;
	dst_inst = dw && dw->installed;
	src_pte = src_inst && sw->host_pte[src_slot] != 0;
	dst_pte = dst_inst && dw->host_pte[dst_slot] != 0;
	nwins = vas->nwins;
	mutex_unlock(&vas->mirror_lock);

	src_rc = verbatim_read_guest_va(lane, src, &pre_src8, sizeof(pre_src8));
	dst_rc = verbatim_read_guest_va(lane, dst, &pre_dst8, sizeof(pre_dst8));

	lane->ce_cov_pending = true;
	lane->ce_cov_src = src;
	lane->ce_cov_dst = dst;
	lane->ce_cov_bytes = bytes;
	lane->ce_cov_dma = dma;
	lane->ce_cov_pre_src8 = pre_src8;
	lane->ce_cov_pre_dst8 = pre_dst8;

	lane->ce_cov_log++;
	pr_info("vgsp-verbatim: VERB-CE-COVERAGE phase=pre ch=0x%x slot=%u nwins=%u dma=0x%x src_va=0x%llx src_win=%u src_installed=%u src_pte=%u dst_va=0x%llx dst_win=%u dst_installed=%u dst_pte=%u bytes=0x%x pre_src=0x%016llx(rc=%d) pre_dst=0x%016llx(rc=%d)\n",
		lane->h_channel, lane->slot, nwins, dma, src, src_win,
		src_inst ? 1u : 0u, src_pte ? 1u : 0u, dst, dst_win,
		dst_inst ? 1u : 0u, dst_pte ? 1u : 0u, bytes,
		pre_src8, src_rc, pre_dst8, dst_rc);
}

static void verbatim_ce_coverage_post_locked(struct gsp_verbatim_lane *lane)
{
	u64 post_src8 = 0, post_dst8 = 0;
	int src_rc, dst_rc;

	if (!lane->ce_cov_pending)
		return;
	lane->ce_cov_pending = false;
	if (!lane->vas || lane->ce_cov_post_log >= GSP_VERBATIM_CE_COV_CAP)
		return;

	src_rc = verbatim_read_guest_va(lane, lane->ce_cov_src,
					&post_src8, sizeof(post_src8));
	dst_rc = verbatim_read_guest_va(lane, lane->ce_cov_dst,
					&post_dst8, sizeof(post_dst8));
	lane->ce_cov_post_log++;
	pr_info("vgsp-verbatim: VERB-CE-COVERAGE phase=post ch=0x%x slot=%u dma=0x%x src_va=0x%llx dst_va=0x%llx bytes=0x%x pre_src=0x%016llx post_src=0x%016llx(rc=%d) pre_dst=0x%016llx post_dst=0x%016llx(rc=%d)\n",
		lane->h_channel, lane->slot, lane->ce_cov_dma,
		lane->ce_cov_src, lane->ce_cov_dst, lane->ce_cov_bytes,
		lane->ce_cov_pre_src8, post_src8, src_rc,
		lane->ce_cov_pre_dst8, post_dst8, dst_rc);
}

static bool verbatim_entry_plausible_for_vas(struct gsp_verbatim_lane *lane,
					     const struct gsp_phys_gp_entry *e)
{
	struct gsp_verbatim_vas *vas = lane->vas;
	u32 len_dw = (e->e1 >> 10) & 0x1fffffu;
	u64 pb_va, pa = 0;
	u32 ap = 0;

	if (!e->e0 && !e->e1)
		return false;
	if (len_dw == 0) {
		u32 op = e->e1 & 0xffu;

		/*
		 * Allow Turing/Hopper/Blackwell zero-length GPFIFO opcodes:
		 * NOP(0), GP_CRC(2), PB_CRC(3), and on Blackwell (CA6F)
		 * SET_PB_SEGMENT_EXTENDED_BASE(4) emitted by nvidia-push/Xorg.
		 */
		return op == 0u || op == 2u || op == 3u ||
		       (lane->vgpu && lane->vgpu->is_gb10b && op == 4u);
	}
	if (len_dw > 0x40000u)
		return false;
	pb_va = ((u64)(e->e1 & 0xffu) << 32) | (u64)(e->e0 & ~3u);
	if (pb_va < 0x10000ULL || pb_va >= (1ULL << 40))
		return false;
	if ((pb_va >= GSP_VERBATIM_RSVD_VA_LO && pb_va < GSP_VERBATIM_RSVD_VA_HI) ||
	    (pb_va >= GSP_VERBATIM_RSVD_EXT_VA_LO && pb_va < GSP_VERBATIM_RSVD_EXT_VA_HI))
		return false;
	return verbatim_guest_walk_va(lane->vgpu, vas->guest_pdb_pa,
				      vas->guest_pdb_entries,
				      vas->guest_pdb_vidmem,
				      pb_va, &pa, &ap) == 0;
}

static bool verbatim_validate_ring_put(struct gsp_verbatim_lane *lane, u32 put,
				       bool *frontier_zero_out)
{
	struct gsp_phys_gp_entry sample[4];
	struct gsp_phys_gp_entry tail, after;
	u32 entries = lane->guest_gpfifo_entries;
	u32 n_head, k, valid_head = 0;

	if (frontier_zero_out)
		*frontier_zero_out = false;
	if (!put || put > entries)
		return false;

	n_head = min_t(u32, put, 4u);
	if (verbatim_read_guest_ring(lane, 0, n_head, sample))
		return false;
	for (k = 0; k < n_head; k++) {
		if (!sample[k].e0 && !sample[k].e1)
			continue;
		if (!verbatim_entry_plausible_for_vas(lane, &sample[k]))
			return false;
		valid_head++;
	}
	if (!valid_head)
		return false;

	/* Verify the newest claimed slot (put - 1) is genuinely populated. */
	if (verbatim_read_guest_ring(lane, (put - 1u) % entries, 1u, &tail))
		return false;
	if (!verbatim_entry_plausible_for_vas(lane, &tail))
		return false;

	if (frontier_zero_out && put < entries) {
		if (!verbatim_read_guest_ring(lane, put % entries, 1u, &after) &&
		    !after.e0 && !after.e1)
			*frontier_zero_out = true;
	}
	return true;
}

static bool verbatim_fb_slot_owned_by_other_lane_locked(
		const struct gsp_verbatim_lane *self, u64 fb_off)
{
	u64 slot_base = fb_off & ~0x1ffULL;
	u32 i;

	for (i = 0; i < GSP_VERBATIM_MAX_LANES; i++) {
		const struct gsp_verbatim_lane *o = &verbatim_lanes[i];

		if (o == self || o->state == VERBATIM_LANE_FREE ||
		    o->vgpu != self->vgpu || !o->guest_userd_latched ||
		    o->guest_userd_as != GSP_VERBATIM_AP_FB)
			continue;
		/* Compare 512-byte USERD slot; sibling channels share a 4K page. */
		if ((o->guest_userd_pa & ~0x1ffULL) == slot_base)
			return true;
	}
	return false;
}

static bool verbatim_userd_is_rejected(const struct gsp_verbatim_lane *lane,
				       u64 off)
{
	u32 i;

	for (i = 0; i < lane->userd_reject_n; i++) {
		if (lane->userd_reject_offs[i] == off)
			return true;
	}
	return false;
}

static inline bool verbatim_lane_is_mode2_dev_gr(
		const struct gsp_verbatim_lane *lane)
{
	return READ_ONCE(gsp_phys_verbatim_gl) == 2u &&
	       !lane->is_ce && !lane->h_tsg && !lane->h_ctxshare;
}

static bool verbatim_scan_bar1_userd_locked(struct gsp_verbatim_lane *lane,
					    u64 exclude_off,
					    bool require_diff_put,
					    u32 diff_put,
					    u64 *out_off, u32 *out_put,
					    u32 *out_get, int *out_score,
					    bool *out_fz)
{
	struct nv_vgpu_device *vgpu = lane->vgpu;
	u8 *bar1 = vgpu->bars[1].vaddr;
	u64 lim, off, best_off = 0;
	u32 entries = lane->guest_gpfifo_entries;
	u32 best_put = 0, best_get = 0;
	int best_score = -1;
	bool best_fz = false;
	bool mode2_dev = verbatim_lane_is_mode2_dev_gr(lane);
	int break_score = mode2_dev ? 17 : 15;

	if (!bar1)
		return false;
	lim = min_t(u64, nv_vgpu_fb_emul_size(vgpu),
		    GSP_VERBATIM_USERD_SCAN_LIM);
	for (off = 0; off + 0xa0ULL <= lim; off += 0x200ULL) {
		u32 hp = 0, hg = 0;
		bool frontier_zero = false;
		int score = 0;

		if (exclude_off != ~0ULL && off == exclude_off)
			continue;
		if (verbatim_userd_is_rejected(lane, off))
			continue;

		memcpy(&hp, bar1 + off + GSP_VERBATIM_USERD_GPPUT_OFF, 4);
		if (!hp || hp > entries)
			continue;
		if (require_diff_put && hp == diff_put)
			continue;
		if (lane->ring_frontier_active &&
		    lane->entries_submitted < entries &&
		    hp < lane->guest_get)
			continue;
		memcpy(&hg, bar1 + off + GSP_VERBATIM_USERD_GPGET_OFF, 4);

		if (verbatim_fb_slot_owned_by_other_lane_locked(lane, off) ||
		    gsp_sema_service_fb_userd_foreign(vgpu, lane->h_client,
						      lane->h_channel, off))
			continue;

		if (!verbatim_validate_ring_put(lane, hp, &frontier_zero))
			continue;

		/*
		 * Strongly prefer frontier_zero (ring[put] unwritten, ring[put-1]
		 * valid in this VAS) so non-USERD FB buffers containing small
		 * integers cannot beat a live USERD block.
		 */
		if (frontier_zero)
			score += 8;
		if (mode2_dev && off + 0x100ULL <= lim) {
			/*
			 * Mode-2 Device-parented GR0 (Xorg 0x1000014): guest RM
			 * maps a 4K-aligned BAR1 USERD page (e.g. fb 0x80000,
			 * low bits 0x000) even though wire userdMem carried
			 * idx=2 (+0x400). Prefer a pristine USERD control block
			 * (all bytes outside GP_GET/GP_PUT zero) over a random
			 * FB buffer that happens to match wire low bits.
			 */
			if (!memchr_inv(bar1 + off, 0,
					GSP_VERBATIM_USERD_GPGET_OFF) &&
			    !memchr_inv(bar1 + off + GSP_VERBATIM_USERD_GPPUT_OFF + 4u,
					0,
					0x100u - (GSP_VERBATIM_USERD_GPPUT_OFF + 4u)))
				score += 6;
			if (lane->ring_frontier_active && hp == lane->guest_get)
				score += 2;
		}
		if (lane->guest_userd_wire_pa &&
		    (off & 0xe00ULL) == (lane->guest_userd_wire_pa & 0xe00ULL))
			score += 4;
		if (hg <= hp)
			score += 2;
		if (hg == 0 && lane->guest_get == 0)
			score += 1;

		if (score > best_score) {
			best_score = score;
			best_off = off;
			best_put = hp;
			best_get = hg;
			best_fz = frontier_zero;
			if (score >= break_score)
				break;
		}
	}

	if (best_score < 0)
		return false;
	*out_off = best_off;
	*out_put = best_put;
	*out_get = best_get;
	*out_score = best_score;
	*out_fz = best_fz;
	return true;
}

/*
 * Lockless read of the BAR1 USERD a lane latched for a guest channel. The
 * software completion path runs under svc.chan_lock (L5) and therefore may
 * not take verbatim_lock (L1); the latch's write order (pa, as, then
 * latched, all under L1) plus the read barrier below makes the values
 * self-consistent for a lane that is still live. A lane recycled while we
 * read can only yield a block for the same (vgpu, h_channel) pair.
 */
bool gsp_phys_verbatim_userd_lookup(struct nv_vgpu_device *vgpu,
				    u32 h_channel, u64 *pa, u32 *as)
{
	u32 i;

	if (!vgpu || !pa || !as)
		return false;
	for (i = 0; i < GSP_VERBATIM_MAX_LANES; i++) {
		struct gsp_verbatim_lane *lane = &verbatim_lanes[i];

		if (READ_ONCE(lane->state) == VERBATIM_LANE_FREE ||
		    READ_ONCE(lane->vgpu) != vgpu ||
		    READ_ONCE(lane->h_channel) != h_channel)
			continue;
		if (!READ_ONCE(lane->guest_userd_latched))
			continue;
		/* Pair with producer write barrier before reading shared payload */
		smp_rmb();
		*pa = READ_ONCE(lane->guest_userd_pa);
		*as = READ_ONCE(lane->guest_userd_as);
		return *pa != 0;
	}
	return false;
}

bool gsp_phys_verbatim_fb_userd_owned(struct nv_vgpu_device *vgpu,
				      u32 h_client, u32 h_channel, u64 fb_off)
{
	u64 slot_base = fb_off & ~0x1ffULL;
	u32 i;

	if (!vgpu || !atomic_read(&verbatim_active_lanes))
		return false;
	for (i = 0; i < GSP_VERBATIM_MAX_LANES; i++) {
		const struct gsp_verbatim_lane *lane = &verbatim_lanes[i];

		if (READ_ONCE(lane->state) == VERBATIM_LANE_FREE ||
		    READ_ONCE(lane->vgpu) != vgpu)
			continue;
		if (READ_ONCE(lane->h_channel) == h_channel &&
		    (!h_client || READ_ONCE(lane->h_client) == h_client))
			continue;
		if (!READ_ONCE(lane->guest_userd_latched))
			continue;
		/* Pair with producer write barrier before reading shared payload */
		smp_rmb();
		if (READ_ONCE(lane->guest_userd_as) != GSP_VERBATIM_AP_FB)
			continue;
		if ((READ_ONCE(lane->guest_userd_pa) & ~0x1ffULL) == slot_base)
			return true;
	}
	return false;
}

/*
 * Lockless translation of a declared FBMEM USERD page through a promoted
 * lane's learned BAR1 window.
 *
 * The wire userdMem value names the allocation site in the FB aperture, but
 * the guest RM maps that 4K page into BAR1 with a client-specific bias and
 * the client's GP_GET/GP_PUT writes land in the alias.  The direct-GL client
 * declares one USERD page for a whole channel family (GR 0x16fe00, CE
 * 0xbeef0101 0x16fc00, CE 0xbeef0102 0x16fa00 in the observed live shape);
 * a promoted lane latches the family's live alias page (0x14fe00) and
 * PDB-validates it against its own ring.  When async-CE lanes are disabled
 * only the GR owner lane is promoted, so the CE channel has no lane of its
 * own to latch its slot, even though the same page translation covers it.
 *
 * The bias is a property of the guest's BAR1 mapping of the page, while the
 * low 12 bits are the channel's own allocation slot (the RM's userd index /
 * page flags).  The alias is therefore the lane's latched page with the
 * requesting channel's slot offset.  The derived 512-byte slot must not be
 * another live channel's latched USERD: a page deals its slots to the family
 * channels, it does not lend one channel's slot to another.  Read-only and
 * lockless (same publication order as the exact lookup above); callers use
 * the result for a single publication, never as the channel's decode source.
 */
bool gsp_phys_verbatim_userd_alias_lookup(struct nv_vgpu_device *vgpu,
					  u32 h_client, u32 h_vaspace,
					  u32 h_channel, u64 wire_pa,
					  u64 *pa, u32 *as, u32 *owner)
{
	u64 lim, wire_page;
	u32 i, j;

	if (!vgpu || !wire_pa || !pa || !as)
		return false;
	lim = nv_vgpu_fb_emul_size(vgpu);
	if (!lim)
		return false;
	wire_page = wire_pa & ~0xfffULL;
	if (wire_page >= lim)
		return false;

	for (i = 0; i < GSP_VERBATIM_MAX_LANES; i++) {
		struct gsp_verbatim_lane *lane = &verbatim_lanes[i];
		u64 lpa_page, alias;
		bool foreign = false;

		if (READ_ONCE(lane->state) == VERBATIM_LANE_FREE ||
		    READ_ONCE(lane->vgpu) != vgpu)
			continue;
		if (h_client && READ_ONCE(lane->h_client) != h_client)
			continue;
		if (h_vaspace && READ_ONCE(lane->h_vaspace) != h_vaspace)
			continue;
		if (!READ_ONCE(lane->guest_userd_latched))
			continue;
		/* Pair with producer write barrier before reading shared payload */
		smp_rmb();
		if (READ_ONCE(lane->guest_userd_as) != GSP_VERBATIM_AP_FB)
			continue;
		/* The lane must have latched this declared FB page itself. */
		if ((READ_ONCE(lane->guest_userd_wire_pa) & ~0xfffULL) !=
		    wire_page)
			continue;
		lpa_page = READ_ONCE(lane->guest_userd_pa) & ~0xfffULL;
		if (!lpa_page)
			continue;
		alias = lpa_page | (wire_pa & 0xfffULL);
		if (alias + 0xa0ULL > lim)
			continue;
		for (j = 0; j < GSP_VERBATIM_MAX_LANES; j++) {
			struct gsp_verbatim_lane *o = &verbatim_lanes[j];

			if (READ_ONCE(o->state) == VERBATIM_LANE_FREE ||
			    READ_ONCE(o->vgpu) != vgpu ||
			    READ_ONCE(o->h_channel) == h_channel)
				continue;
			if (!READ_ONCE(o->guest_userd_latched))
				continue;
			/* Pair with producer write barrier before reading shared payload */
			smp_rmb();
			if (READ_ONCE(o->guest_userd_as) !=
			    GSP_VERBATIM_AP_FB)
				continue;
			if ((READ_ONCE(o->guest_userd_pa) & ~0x1ffULL) ==
			    (alias & ~0x1ffULL)) {
				foreign = true;
				break;
			}
		}
		if (foreign)
			continue;
		*pa = alias;
		*as = GSP_VERBATIM_AP_FB;
		if (owner)
			*owner = READ_ONCE(lane->h_channel);
		return true;
	}
	return false;
}

static noinline void verbatim_log_userd_miss_locked(
		struct gsp_verbatim_lane *lane)
{
	struct nv_vgpu_device *vgpu = lane->vgpu;
	u8 *bar1 = vgpu->bars[1].vaddr;
	struct gsp_phys_gp_entry ents[4] = { };
	u32 entries = lane->guest_gpfifo_entries;
	u32 n_head = min_t(u32, entries, (u32)ARRAY_SIZE(ents));
	u32 plaus_mask = 0, wp = 0, wg = 0, bar1_hits = 0, k;
	int ring_rc = -ENOENT, wire_rc = -ENOENT;
	struct {
		u64 off;
		u32 hp;
		u32 hg;
		u8 foreign;
		u8 ring_ok;
		int rank;
	} top[3] = { { .rank = -1 }, { .rank = -1 }, { .rank = -1 } };

	lane->userd_diag_logged = true;
	if (n_head)
		ring_rc = verbatim_read_guest_ring(lane, 0, n_head, ents);
	if (!ring_rc) {
		for (k = 0; k < n_head; k++) {
			if (verbatim_entry_plausible_for_vas(lane, &ents[k]))
				plaus_mask |= BIT(k);
		}
	}
	if (lane->guest_userd_wire_pa) {
		wire_rc = gsp_sema_service_guest_read(vgpu,
				lane->guest_userd_wire_pa +
				GSP_VERBATIM_USERD_GPPUT_OFF,
				lane->guest_userd_wire_as, &wp, sizeof(wp));
		if (!wire_rc)
			wire_rc = gsp_sema_service_guest_read(vgpu,
				lane->guest_userd_wire_pa +
				GSP_VERBATIM_USERD_GPGET_OFF,
				lane->guest_userd_wire_as, &wg, sizeof(wg));
	}
	if (bar1) {
		u64 lim = min_t(u64, nv_vgpu_fb_emul_size(vgpu),
				GSP_VERBATIM_USERD_SCAN_LIM);
		u64 off;

		for (off = 0; off + 0xa0ULL <= lim; off += 0x200ULL) {
			u32 hp = 0, hg = 0;
			bool fgn, rok, pris = false;
			int rank;

			memcpy(&hp, bar1 + off + GSP_VERBATIM_USERD_GPPUT_OFF, 4);
			if (!hp || hp > entries)
				continue;
			bar1_hits++;
			memcpy(&hg, bar1 + off + GSP_VERBATIM_USERD_GPGET_OFF, 4);
			fgn = verbatim_fb_slot_owned_by_other_lane_locked(lane, off) ||
			      gsp_sema_service_fb_userd_foreign(vgpu,
					lane->h_client, lane->h_channel, off);
			rok = verbatim_validate_ring_put(lane, hp, NULL);
			if (off + 0x100ULL <= lim)
				pris = !memchr_inv(bar1 + off, 0,
						   GSP_VERBATIM_USERD_GPGET_OFF) &&
				       !memchr_inv(bar1 + off +
						   GSP_VERBATIM_USERD_GPPUT_OFF + 4u,
						   0,
						   0x100u - (GSP_VERBATIM_USERD_GPPUT_OFF + 4u));
			rank = (rok ? 8 : 0) + (pris ? 4 : 0) +
			       (hg <= hp ? 2 : 0) + (!fgn ? 1 : 0);
			for (k = 0; k < ARRAY_SIZE(top); k++) {
				if (rank > top[k].rank) {
					u32 m;

					for (m = ARRAY_SIZE(top) - 1u; m > k; m--)
						top[m] = top[m - 1u];
					top[k].off = off;
					top[k].hp = hp;
					top[k].hg = hg;
					top[k].foreign = fgn ? 1u : 0u;
					top[k].ring_ok = rok ? 1u : 0u;
					top[k].rank = rank;
					break;
				}
			}
		}
	}

	pr_info("vgsp-verbatim: USERD-MISS-DIAG slot=%u hc=0x%x hChan=0x%x tries=%u ring_rc=%d gp[0..3]=%08x:%08x,%08x:%08x,%08x:%08x,%08x:%08x plaus=0x%x wire=0x%llx/as=%u(rc=%d wp=%u wg=%u) bar1_hits=%u top3=[0x%llx:%u/%u/f%u/r%u, 0x%llx:%u/%u/f%u/r%u, 0x%llx:%u/%u/f%u/r%u]\n",
		lane->slot, lane->h_client, lane->h_channel,
		lane->userd_scan_tries, ring_rc,
		ents[0].e0, ents[0].e1, ents[1].e0, ents[1].e1,
		ents[2].e0, ents[2].e1, ents[3].e0, ents[3].e1,
		plaus_mask, lane->guest_userd_wire_pa,
		lane->guest_userd_wire_as, wire_rc, wp, wg, bar1_hits,
		top[0].off, top[0].hp, top[0].hg, top[0].foreign, top[0].ring_ok,
		top[1].off, top[1].hp, top[1].hg, top[1].foreign, top[1].ring_ok,
		top[2].off, top[2].hp, top[2].hg, top[2].foreign, top[2].ring_ok);
}

static u32 verbatim_probe_ring_frontier_locked(struct gsp_verbatim_lane *lane,
					       u32 start_idx)
{
	u32 entries = lane->guest_gpfifo_entries;
	u32 lim, k = 0;
	u32 cur = start_idx;

	if (!lane->vas || !lane->vas->guest_pdb_pa || entries < 2u)
		return start_idx;

	lim = min_t(u32, GSP_VERBATIM_FRONTIER_MAX, entries - 1u);
	while (k < lim) {
		struct gsp_phys_gp_entry chunk[8];
		u32 batch = min_t(u32, lim - k, (u32)ARRAY_SIZE(chunk));
		u32 j;

		if (verbatim_read_guest_ring(lane, (start_idx + k) % entries,
					     batch, chunk))
			break;
		for (j = 0; j < batch; j++) {
			u32 idx = (start_idx + k + j) % entries;
			const struct gsp_phys_gp_entry *e = &chunk[j];

			/* Reject unwritten slots and torn half-written (e1==0). */
			if (!e->e1)
				return cur;
			if (lane->ring_shadow &&
			    idx < lane->ring_shadow_entries &&
			    e->e0 == lane->ring_shadow[idx].e0 &&
			    e->e1 == lane->ring_shadow[idx].e1)
				return cur;
			if (!verbatim_entry_plausible_for_vas(lane, e))
				return cur;
			cur = (idx + 1u) % entries;
		}
		k += batch;
	}
	return cur;
}

static void verbatim_ring_shadow_record_locked(struct gsp_verbatim_lane *lane,
					       u32 start_idx, u32 n_orig,
					       u32 n_kept)
{
	u32 entries = lane->guest_gpfifo_entries;
	u32 i;

	if (!lane->ring_shadow || !entries ||
	    lane->ring_shadow_entries != entries || !n_orig)
		return;
	if (n_kept == n_orig) {
		for (i = 0; i < n_orig; i++)
			lane->ring_shadow[(start_idx + i) % entries] =
				lane->batch_buf[i];
		return;
	}
	/* Rare: GRWD dropped a MEM_OP_D entry; mirror the raw n_orig slots. */
	i = 0;
	while (i < n_orig) {
		struct gsp_phys_gp_entry chunk[8];
		u32 batch = min_t(u32, n_orig - i, (u32)ARRAY_SIZE(chunk));
		u32 j;

		if (verbatim_read_guest_ring(lane, (start_idx + i) % entries,
					     batch, chunk))
			break;
		for (j = 0; j < batch; j++)
			lane->ring_shadow[(start_idx + i + j) % entries] =
				chunk[j];
		i += batch;
	}
}

static u32 verbatim_userd_scan_backoff_ms(u32 empty_scans)
{
	u32 shift;

	if (empty_scans < 4u)
		return 25u;
	shift = min_t(u32, empty_scans - 3u, 5u);
	return min_t(u32, 25u << shift, 500u);
}

static bool verbatim_latch_userd_locked(struct gsp_verbatim_lane *lane)
{
	struct nv_vgpu_device *vgpu = lane->vgpu;
	struct gsp_phys_gp_entry head[4];
	u64 best_off = 0;
	u64 pokes_now = atomic64_read(&verbatim_doorbell_pokes);
	u32 entries = lane->guest_gpfifo_entries;
	u32 n_head, k, cooldown_ms;
	u32 best_put = 0, best_get = 0;
	int best_score = -1;
	bool best_fz = false;
	bool head_nonzero = false;
	bool found_bar1;
	bool mode2_dev = verbatim_lane_is_mode2_dev_gr(lane);
	bool upgraded;

	if (lane->guest_userd_latched)
		return true;
	cooldown_ms = verbatim_userd_scan_backoff_ms(lane->userd_bar1_misses);
	if (lane->userd_scan_tries &&
	    !(mode2_dev && !lane->userd_bar1_misses &&
	      pokes_now > lane->userd_scan_pokes) &&
	    time_before(jiffies,
			lane->userd_scan_at + msecs_to_jiffies(cooldown_ms)))
		return false;

	if (mode2_dev)
		verbatim_vas_rebase_if_stale(lane);

	/* Step 1: Try wire-declared USERD offset/aperture first. */
	if (lane->guest_userd_wire_pa) {
		u32 wp = 0, wg = 0;
		/*
		 * Only CUDA channel-pool channels (gpfifo in [8 GiB, 12 GiB))
		 * have an authoritative BAR1-direct wire USERD that can safely
		 * latch at wp==0. OpenGL/Vulkan channels (e.g. HL2's 4th queue
		 * 0xbeea0100 with wire pa=0x23f600) may map their real USERD
		 * through BAR1 at another page and must require wp>=1 + ring
		 * validation (falling through to Step 2 BAR1 scan otherwise).
		 */
		bool is_cuda_pool =
			lane->guest_gpfifo_va >= GSP_VERBATIM_CUDA_POOL_VA_LO &&
			lane->guest_gpfifo_va < GSP_VERBATIM_CUDA_POOL_VA_HI;
		bool wddm_sys_wire = vgpu->is_wddm_guest &&
				     lane->guest_userd_wire_as == GSP_VERBATIM_AP_SYS;
		bool host_fb_wire = vgsp_is_host_client(vgpu) &&
				    nv_vgpu_bar1_mmu_active(vgpu) &&
				    lane->guest_userd_wire_as == GSP_VERBATIM_AP_FB;
		bool bar1_wire = wddm_sys_wire || host_fb_wire ||
				 (!mode2_dev && is_cuda_pool &&
				  nv_vgpu_bar1_mmu_active(vgpu) &&
				  lane->guest_userd_wire_as == GSP_VERBATIM_AP_FB);

		if (!gsp_sema_service_guest_read(vgpu,
				lane->guest_userd_wire_pa +
				GSP_VERBATIM_USERD_GPPUT_OFF,
				lane->guest_userd_wire_as, &wp, sizeof(wp)) &&
		    !gsp_sema_service_guest_read(vgpu,
				lane->guest_userd_wire_pa +
				GSP_VERBATIM_USERD_GPGET_OFF,
				lane->guest_userd_wire_as, &wg, sizeof(wg)) &&
		    ((bar1_wire && wp <= entries && wg <= entries &&
		      (wddm_sys_wire || wp == 0 ||
		       verbatim_validate_ring_put(lane, wp, NULL))) ||
		     (wp >= 1u && wp <= entries &&
		      !(lane->ring_frontier_active &&
			lane->entries_submitted < entries &&
			wp < lane->guest_get) &&
		      verbatim_validate_ring_put(lane, wp, NULL)))) {
			upgraded = lane->ring_frontier_active;
			lane->guest_userd_pa = lane->guest_userd_wire_pa;
			lane->guest_userd_as = lane->guest_userd_wire_as;
			if (lane->guest_userd_as == GSP_VERBATIM_AP_FB &&
			    gsp_phys_gddr6_enabled())
				verbatim_fb_ensure_sysmem_locked(
					vgpu, lane->guest_userd_pa, PAGE_SIZE,
					GDDR6_BLK_PT_PIN, 0, NULL);
			/* Publish preceding stores before advancing shared index/flag */
			smp_wmb();
			WRITE_ONCE(lane->guest_userd_latched, true);
			if (!upgraded) {
				lane->guest_get = 0;
				lane->guest_submitted = 0;
			} else {
				lane->ring_frontier_active = false;
				gsp_sema_service_guest_write(vgpu,
					lane->guest_userd_pa +
					GSP_VERBATIM_USERD_GPGET_OFF,
					lane->guest_userd_as,
					&lane->guest_get,
					sizeof(lane->guest_get));
				dma_wmb();
			}
			lane->userd_initial_put = wp;
			lane->userd_last_put = wp;
			lane->userd_put_advanced = upgraded;
			lane->userd_last_adv_at = jiffies;
			lane->userd_latched_pokes = pokes_now;
			pr_info("vgsp-verbatim: latched wire USERD slot=%u hc=0x%x hChan=0x%x pa=0x%llx as=%u put=%u get=%u%s\n",
				lane->slot, lane->h_client, lane->h_channel,
				lane->guest_userd_pa, lane->guest_userd_as,
				wp, wg,
				upgraded ? " (upgraded from ring-frontier)" : "");
			return true;
		}
		/*
		 * With BAR1 GMMU active, wire_pa IS the authoritative FB slot;
		 * never fall through to a 512 MiB BAR1 scan that can hijack an
		 * unrelated channel's USERD (e.g. 0xc0000).
		 */
		if (bar1_wire) {
			lane->userd_scan_at = jiffies;
			lane->userd_scan_pokes = pokes_now;
			lane->userd_scan_tries++;
			return false;
		}
	}

	/*
	 * Step 2a: Never hold verbatim_lock across a 512 MiB BAR1 scan while a
	 * sibling lane on this vGPU is inflight and waiting for completion.
	 * Defer without advancing cooldown so we retry once it drains.
	 */
	if (verbatim_any_inflight_locked(vgpu))
		return false;

	/*
	 * Step 2b: verbatim_validate_ring_put() requires at least one non-zero
	 * entry in ring[0..min(entries, 4)-1]. If the guest ring head is empty
	 * (or unreadable), skip the 512 MiB BAR1 scan completely.
	 */
	n_head = min_t(u32, entries, (u32)ARRAY_SIZE(head));
	if (!n_head || verbatim_read_guest_ring(lane, 0, n_head, head)) {
		lane->userd_scan_at = jiffies;
		lane->userd_scan_pokes = pokes_now;
		lane->userd_scan_tries++;
		return false;
	}
	for (k = 0; k < n_head; k++) {
		if (head[k].e0 || head[k].e1) {
			head_nonzero = true;
			break;
		}
	}
	if (!head_nonzero) {
		lane->userd_scan_at = jiffies;
		lane->userd_scan_pokes = pokes_now;
		lane->userd_scan_tries++;
		return false;
	}

	/* Step 2: BAR1 alias scan (0x200 stride), strictly PDB-validated. */
	lane->userd_scan_at = jiffies;
	lane->userd_scan_pokes = pokes_now;
	lane->userd_scan_tries++;
	found_bar1 = verbatim_scan_bar1_userd_locked(lane, ~0ULL, false, 0,
						     &best_off, &best_put,
						     &best_get, &best_score,
						     &best_fz);
	/* Stamp AFTER scan finishes so scan time never eats into cooldown. */
	lane->userd_scan_at = jiffies;
	if (!found_bar1) {
		lane->userd_bar1_misses++;
		if (READ_ONCE(gsp_phys_verbatim_gl) == 2u &&
		    !lane->userd_diag_logged &&
		    lane->userd_bar1_misses >= GSP_VERBATIM_USERD_DIAG_TRIES) {
			verbatim_log_userd_miss_locked(lane);
			lane->userd_scan_at = jiffies;
		}
		return false;
	}

	upgraded = lane->ring_frontier_active;
	lane->guest_userd_pa = best_off;
	lane->guest_userd_as = GSP_VERBATIM_AP_FB;
	/* Publish preceding stores before advancing shared index/flag */
	smp_wmb();
	WRITE_ONCE(lane->guest_userd_latched, true);
	if (!upgraded) {
		lane->guest_get = 0;
		lane->guest_submitted = 0;
	} else {
		lane->ring_frontier_active = false;
		gsp_sema_service_guest_write(vgpu,
			lane->guest_userd_pa + GSP_VERBATIM_USERD_GPGET_OFF,
			lane->guest_userd_as, &lane->guest_get,
			sizeof(lane->guest_get));
		dma_wmb();
	}
	lane->userd_initial_put = best_put;
	lane->userd_last_put = best_put;
	lane->userd_put_advanced = upgraded;
	lane->userd_last_adv_at = jiffies;
	lane->userd_latched_pokes = pokes_now;
	pr_info("vgsp-verbatim: latched BAR1 USERD slot=%u hc=0x%x hChan=0x%x bar1_off=0x%llx (wire=0x%llx) put=%u get=%u score=%d fz=%u tries=%u%s\n",
		lane->slot, lane->h_client, lane->h_channel, best_off,
		lane->guest_userd_wire_pa, best_put, best_get, best_score,
		best_fz ? 1u : 0u, lane->userd_scan_tries,
		upgraded ? " (upgraded from ring-frontier)" : "");
	return true;
}

/*
 * ============================================================
 * Lazy Host VAS + Host Lane Bring-Up (under L1 verbatim_lock)
 * ============================================================
 */

static int verbatim_lane_ensure_hw_locked(struct gsp_verbatim_lane *lane)
{
	struct gsp_verbatim_vas *vas;
	struct gsp_phys_hw_lane_cfg cfg;
	int ret;

	if (lane->state == VERBATIM_LANE_READY)
		return 0;
	if (lane->state != VERBATIM_LANE_PROMOTED)
		return -EINVAL;
	if (!gsp_phys_hw_verbatim_ready())
		return -EAGAIN;

	vas = lane->vas;
	if (!vas) {
		vas = verbatim_vas_find_locked(lane->vgpu, lane->h_client,
					       lane->h_vaspace);
		if (!vas && lane->h_vaspace && lane->vgpu->is_wddm_guest)
			vas = verbatim_vas_find_locked(lane->vgpu, 0,
						       lane->h_vaspace);
		/*
		 * Resolve the lane's own VAS PDB from sema-service BEFORE any
		 * WDDM 0xff000870 KMD fallback so a per-process WDDM lane
		 * whose alias is missing or late never gets hijacked onto the
		 * KMD system VAS (which also maps the shared 0x120xxxxxx VA
		 * window).
		 */
		if ((!vas || !vas->guest_pdb_pa) && lane->h_vaspace &&
		    lane->guest_gpfifo_va) {
			u64 pdb = 0;
			u32 entries = 0;
			bool vidmem = false;

			if (gsp_sema_service_vaspace_pdb_for_va(lane->vgpu,
								lane->h_vaspace,
								lane->guest_gpfifo_va,
								&pdb, &entries,
								&vidmem) &&
			    pdb) {
				if (lane->vgpu->is_wddm_guest)
					vas = verbatim_vas_find_by_pdb_locked(lane->vgpu,
									      pdb,
									      vidmem);
				if (!vas)
					vas = verbatim_vas_upsert_locked(lane->vgpu,
									 lane->h_client,
									 lane->h_vaspace,
									 pdb,
									 entries,
									 vidmem);
			}
		}
		/*
		 * Windows WDDM: client 0xc1d00002 registers both its populated
		 * KMD system VAS (0xff000870) and an initially-empty 0xff000850
		 * VAS. Verify that the candidate VAS actually maps this
		 * channel's GPFIFO VA; if not, probe 0xff000870 so KMD
		 * channels bind to the exact populated PDB (and defer cleanly
		 * if not mapped yet).
		 */
		if (lane->vgpu->is_wddm_guest && lane->guest_gpfifo_va) {
			u64 chk_pa = 0;
			u32 chk_ap = 0;
			struct gsp_verbatim_vas *kmd_v =
				verbatim_vas_find_direct_locked(
					lane->vgpu, 0, 0xff000870u);
			bool mapped = vas && vas->guest_pdb_pa &&
				      verbatim_guest_walk_va(
					      lane->vgpu, vas->guest_pdb_pa,
					      vas->guest_pdb_entries,
					      vas->guest_pdb_vidmem,
					      lane->guest_gpfifo_va,
					      &chk_pa, &chk_ap) == 0;

			if (!mapped && kmd_v && kmd_v != vas &&
			    kmd_v->guest_pdb_pa &&
			    verbatim_guest_walk_va(
				    lane->vgpu, kmd_v->guest_pdb_pa,
				    kmd_v->guest_pdb_entries,
				    kmd_v->guest_pdb_vidmem,
				    lane->guest_gpfifo_va,
				    &chk_pa, &chk_ap) == 0) {
				vas = kmd_v;
				mapped = true;
			}
			if (!mapped) {
				u64 r0 = 0, kr0 = 0;
				int rrc = -ENOENT, krrc = -ENOENT;

				if (vas && vas->guest_pdb_pa)
					rrc = gsp_sema_service_guest_read(
						lane->vgpu, vas->guest_pdb_pa,
						vas->guest_pdb_vidmem ?
							GSP_VERBATIM_AP_FB :
							GSP_VERBATIM_AP_SYS,
						&r0, sizeof(r0));
				if (kmd_v && kmd_v->guest_pdb_pa)
					krrc = gsp_sema_service_guest_read(
						lane->vgpu, kmd_v->guest_pdb_pa,
						kmd_v->guest_pdb_vidmem ?
							GSP_VERBATIM_AP_FB :
							GSP_VERBATIM_AP_SYS,
						&kr0, sizeof(kr0));
				pr_info_ratelimited("vgsp-verbatim: WDDM ensure_hw defer slot=%u hc=0x%x hChan=0x%x hVas=0x%x gpfifo=0x%llx own=(0x%x pdb=0x%llx rc=%d r0=0x%llx) kmd=(pdb=0x%llx rc=%d r0=0x%llx)\n",
						    lane->slot, lane->h_client,
						    lane->h_channel,
						    lane->h_vaspace,
						    lane->guest_gpfifo_va,
						    vas ? vas->h_vaspace : 0u,
						    vas ? vas->guest_pdb_pa : 0ULL,
						    rrc, r0,
						    kmd_v ? kmd_v->guest_pdb_pa : 0ULL,
						    krrc, kr0);
				return -EAGAIN;
			}
		}
		if (!vas || !vas->guest_pdb_pa)
			return -EAGAIN;
	}

	if (lane->hw_slot == GSP_VERBATIM_HW_SLOT_NONE) {
		u32 hw_max = lane->is_ce ? GSP_VERBATIM_HW_CE_MAX :
					   GSP_VERBATIM_HW_GR_MAX;
		unsigned long *bm = lane->is_ce ? verbatim_ce_hw_slots :
						  verbatim_gr_hw_slots;
		u32 hslot;

		if (READ_ONCE(gsp_phys_verbatim_tenant_quota)) {
			u32 nv = verbatim_active_vgpu_count_locked(lane->vgpu);

			if (nv > 1u) {
				u32 quota = max_t(u32, 8u, hw_max / nv);
				u32 used = verbatim_vgpu_hw_lanes_locked(
						lane->vgpu, lane->is_ce);

				if (used >= quota) {
					pr_warn_ratelimited("vgsp-verbatim: tenant %s HW lane quota reached (%u/%u across %u vGPUs); deferring slot=%u hc=0x%x hChan=0x%x\n",
							    lane->is_ce ? "CE" : "GR",
							    used, quota, nv,
							    lane->slot,
							    lane->h_client,
							    lane->h_channel);
					return -ENOSPC;
				}
			}
		}

		hslot = find_first_zero_bit(bm, hw_max);
		if (hslot >= hw_max) {
			pr_warn_ratelimited("vgsp-verbatim: physical %s HW slots full (%u); deferring slot=%u hc=0x%x hChan=0x%x\n",
					    lane->is_ce ? "CE" : "GR", hw_max,
					    lane->slot, lane->h_client,
					    lane->h_channel);
			return -ENOSPC;
		}
		set_bit(hslot, bm);
		lane->hw_slot = hslot;
	}

	mutex_lock(&vas->mirror_lock);
	if (lane->va_slot == GSP_VERBATIM_HW_SLOT_NONE) {
		u32 va_max = lane->is_ce ? GSP_VERBATIM_CE_VA_SLOTS :
					   GSP_VERBATIM_GR_VA_SLOTS;
		unsigned long *vbm = lane->is_ce ? vas->ce_va_slots :
						   vas->gr_va_slots;
		u32 vaslot = find_first_zero_bit(vbm, va_max);

		if (vaslot >= va_max) {
			mutex_unlock(&vas->mirror_lock);
			if (lane->is_ce && lane->hw_slot < GSP_VERBATIM_HW_CE_MAX)
				clear_bit(lane->hw_slot, verbatim_ce_hw_slots);
			else if (!lane->is_ce &&
				 lane->hw_slot < GSP_VERBATIM_HW_GR_MAX)
				clear_bit(lane->hw_slot, verbatim_gr_hw_slots);
			lane->hw_slot = GSP_VERBATIM_HW_SLOT_NONE;
			pr_warn_ratelimited("vgsp-verbatim: per-VAS %s VA slices full (%u) for hVas=0x%x\n",
					    lane->is_ce ? "CE" : "GR", va_max,
					    vas->h_vaspace);
			return -ENOSPC;
		}
		set_bit(vaslot, vbm);
		lane->va_slot = vaslot;
	}
	if (!vas->hw_vas.active) {
		u32 vslot = find_first_zero_bit(verbatim_vas_slots,
						GSP_VERBATIM_MAX_VAS);

		if (vslot >= GSP_VERBATIM_MAX_VAS) {
			if (lane->is_ce && lane->va_slot < GSP_VERBATIM_CE_VA_SLOTS)
				clear_bit(lane->va_slot, vas->ce_va_slots);
			else if (!lane->is_ce &&
				 lane->va_slot < GSP_VERBATIM_GR_VA_SLOTS)
				clear_bit(lane->va_slot, vas->gr_va_slots);
			lane->va_slot = GSP_VERBATIM_HW_SLOT_NONE;
			mutex_unlock(&vas->mirror_lock);
			if (lane->is_ce && lane->hw_slot < GSP_VERBATIM_HW_CE_MAX)
				clear_bit(lane->hw_slot, verbatim_ce_hw_slots);
			else if (!lane->is_ce &&
				 lane->hw_slot < GSP_VERBATIM_HW_GR_MAX)
				clear_bit(lane->hw_slot, verbatim_gr_hw_slots);
			lane->hw_slot = GSP_VERBATIM_HW_SLOT_NONE;
			return -ENOSPC;
		}
		if (verbatim_scratch_alloc(vas)) {
			if (lane->is_ce && lane->va_slot < GSP_VERBATIM_CE_VA_SLOTS)
				clear_bit(lane->va_slot, vas->ce_va_slots);
			else if (!lane->is_ce &&
				 lane->va_slot < GSP_VERBATIM_GR_VA_SLOTS)
				clear_bit(lane->va_slot, vas->gr_va_slots);
			lane->va_slot = GSP_VERBATIM_HW_SLOT_NONE;
			mutex_unlock(&vas->mirror_lock);
			return -ENOMEM;
		}
		ret = gsp_phys_hw_vas_create(vslot, &vas->hw_vas);
		if (ret) {
			verbatim_scratch_free(vas);
			if (lane->is_ce && lane->va_slot < GSP_VERBATIM_CE_VA_SLOTS)
				clear_bit(lane->va_slot, vas->ce_va_slots);
			else if (!lane->is_ce &&
				 lane->va_slot < GSP_VERBATIM_GR_VA_SLOTS)
				clear_bit(lane->va_slot, vas->gr_va_slots);
			lane->va_slot = GSP_VERBATIM_HW_SLOT_NONE;
			mutex_unlock(&vas->mirror_lock);
			return ret;
		}
		set_bit(vslot, verbatim_vas_slots);
	}
	vas->lane_refs++;
	mutex_unlock(&vas->mirror_lock);
	if (!lane->vas) {
		kref_get(&vas->ref);
		lane->vas = vas;
	}

	memset(&cfg, 0, sizeof(cfg));
	cfg.lane_slot = lane->hw_slot;
	cfg.va_slot = lane->va_slot;
	cfg.h_vas = vas->hw_vas.h_vas;
	cfg.child_mask = lane->child_mask;
	cfg.ce_engine_type = lane->ce_engine_type;
	cfg.gp_fifo_entries = GSP_VERBATIM_RING_ENT;
	cfg.user_auth = true;

	/*
	 * Share the host TSG & ContextShare for sibling guest GR0 channels
	 * belonging to the same guest (hClient, hTsg, hCtxShare, hVas) — e.g.
	 * CUDA's 8-channel stream pool (0x5c000019..0x5c000037). All streams
	 * then inherit the GR context state (local memory windows, etc.) that
	 * libcuda programs once on stream 0, preventing SKEDCHECK05 faults on
	 * secondary streams.
	 */
	if (!lane->is_ce && lane->h_tsg && lane->h_ctxshare) {
		u32 oi;

		for (oi = 0; oi < GSP_VERBATIM_MAX_GR_LANES; oi++) {
			const struct gsp_verbatim_lane *o = &verbatim_lanes[oi];

			if (o == lane || o->state != VERBATIM_LANE_READY ||
			    o->is_ce || o->hw.shared_tsg || !o->hw.h_tsg ||
			    !o->hw.h_ctxshare)
				continue;
			if (o->vgpu == lane->vgpu &&
			    o->h_client == lane->h_client &&
			    o->h_tsg == lane->h_tsg &&
			    o->h_ctxshare == lane->h_ctxshare &&
			    o->h_vaspace == lane->h_vaspace) {
				cfg.shared_h_tsg = o->hw.h_tsg;
				cfg.shared_h_ctxshare = o->hw.h_ctxshare;
				break;
			}
		}
	}

	ret = lane->is_ce ? gsp_phys_hw_ce_lane_build(&cfg, &lane->hw) :
			    gsp_phys_hw_lane_build(&cfg, &lane->hw);
	if (ret) {
		pr_err("vgsp-verbatim: host %s lane build failed slot=%u hw_slot=%u eng=%u hc=0x%x hChan=0x%x ret=%d\n",
		       lane->is_ce ? "CE" : "GR", lane->slot, lane->hw_slot,
		       lane->is_ce ? lane->ce_engine_type :
				     lane->raw_engine_type,
		       lane->h_client, lane->h_channel, ret);
		mutex_lock(&vas->mirror_lock);
		if (lane->va_slot != GSP_VERBATIM_HW_SLOT_NONE) {
			if (lane->is_ce && lane->va_slot < GSP_VERBATIM_CE_VA_SLOTS)
				clear_bit(lane->va_slot, vas->ce_va_slots);
			else if (!lane->is_ce &&
				 lane->va_slot < GSP_VERBATIM_GR_VA_SLOTS)
				clear_bit(lane->va_slot, vas->gr_va_slots);
			lane->va_slot = GSP_VERBATIM_HW_SLOT_NONE;
		}
		if (vas->lane_refs > 0)
			vas->lane_refs--;
		if (vas->lane_refs == 0)
			verbatim_vas_mirror_teardown_locked(vas);
		mutex_unlock(&vas->mirror_lock);
		lane->vas = NULL;
		kref_put(&vas->ref, verbatim_vas_release);
		if (lane->hw_slot != GSP_VERBATIM_HW_SLOT_NONE) {
			if (lane->is_ce && lane->hw_slot < GSP_VERBATIM_HW_CE_MAX)
				clear_bit(lane->hw_slot, verbatim_ce_hw_slots);
			else if (!lane->is_ce &&
				 lane->hw_slot < GSP_VERBATIM_HW_GR_MAX)
				clear_bit(lane->hw_slot, verbatim_gr_hw_slots);
			lane->hw_slot = GSP_VERBATIM_HW_SLOT_NONE;
		}
		lane->state = VERBATIM_LANE_FAULTED;
		return ret;
	}

	/* Perform initial VAS mirror sync if not already mirrored for a sibling. */
	{
		u64 ggen_before = (u64)atomic64_read(&lane->vgpu->gddr6_state_gen);

		mutex_lock(&vas->mirror_lock);
		if (vas->nwins == 0)
			ret = verbatim_full_mirror_locked(vas, "promote", lane);
		else
			ret = 0;
		mutex_unlock(&vas->mirror_lock);
		if (!lane->vgpu->is_gb10b &&
		    (u64)atomic64_read(&lane->vgpu->gddr6_state_gen) != ggen_before)
			verbatim_fb_reconcile_all_vas_locked(lane->vgpu);
	}
	if (ret)
		pr_warn("vgsp-verbatim: initial sync_vas slot=%u returned %d (will retry pre-submit)\n",
			lane->slot, ret);

	lane->host_put = 0;
	lane->host_get_cached = 0;
	lane->tail_seq = 0;
	lane->guest_submitted = lane->guest_get;
	lane->pipe_head = 0;
	lane->pipe_tail = 0;
	lane->pipe_cnt = 0;
	WRITE_ONCE(lane->burst_active, false);
	verbatim_lane_set_inflight(lane, false);
	lane->pb_run_left = 0;
	lane->pb_run_unknown = false;
	WRITE_ONCE(lane->tail_deferred, false);
	lane->tail_defer_log = 0;
	lane->tail_scan_log = 0;
	lane->ce_cov_pending = false;
	lane->ready_since = jiffies;
	lane->userd_bar1_misses = 0;
	lane->userd_scan_pokes = lane->promote_pokes;
	lane->userd_diag_logged = false;
	lane->ring_frontier_active = false;
	lane->ring_frontier_logged = false;
	lane->ring_frontier_put = 0;
	if (verbatim_lane_is_mode2_dev_gr(lane) && !lane->ring_shadow &&
	    lane->guest_gpfifo_entries &&
	    lane->guest_gpfifo_entries <= 65536u) {
		lane->ring_shadow = kvcalloc(lane->guest_gpfifo_entries,
					     sizeof(*lane->ring_shadow),
					     GFP_KERNEL);
		if (lane->ring_shadow)
			lane->ring_shadow_entries = lane->guest_gpfifo_entries;
	}
	WRITE_ONCE(lane->last_activity_ns, ktime_get_ns());
	WRITE_ONCE(lane->state, VERBATIM_LANE_READY);
	return 0;
}

/*
 * ============================================================
 * Pump Tick (called from svc_pump_channels on gsp-sema-svc)
 * ============================================================
 */

/*
 * PERF: one wall-clock breakdown per tail-bearing batch at DONE or at
 * the completion watchdog. prep_us covers everything from guest SUBMIT
 * detection to the host ring write, submit_us the ring write itself,
 * wait_us the completion/watchdog wait and total_us the whole batch.
 */
static void verbatim_perf_log(const struct gsp_verbatim_lane *lane, u64 now_ns)
{
	u64 prep_us = (lane->perf_first_write_ns - lane->perf_start_ns) /
		      1000u;
	u64 submit_us = (lane->perf_last_write_ns -
			 lane->perf_first_write_ns) / 1000u;
	u64 wait_us = (now_ns - lane->perf_last_write_ns) / 1000u;
	u64 total_us = (now_ns - lane->perf_start_ns) / 1000u;
	u32 dbg = READ_ONCE(gsp_phys_verbatim_debug);

	if (!dbg)
		return;
	if (dbg == 1u && lane->inflight_seq > 64u && wait_us < 50000u &&
	    (lane->inflight_seq & 63u) != 0u)
		return;

	pr_info("vgsp-verbatim: PERF %s seq=%u n=%u tail=%u guest=%llu->%llu host_put=%llu prep_us=%llu submit_us=%llu wait_us=%llu total_us=%llu\n",
		lane->is_ce ? "CE" : "GR", lane->inflight_seq, lane->perf_n,
		lane->perf_tail,
		(unsigned long long)lane->perf_guest_start,
		(unsigned long long)lane->inflight_guest_end,
		(unsigned long long)lane->perf_host_put,
		(unsigned long long)prep_us,
		(unsigned long long)submit_us,
		(unsigned long long)wait_us,
		(unsigned long long)total_us);
}

bool gsp_phys_verbatim_tick(struct nv_vgpu_device *vgpu, u32 h_client,
			    u32 h_channel)
{
	struct gsp_verbatim_lane *lane;
	struct gsp_phys_fault_info fi;
	bool active_work = false;
	bool do_wake_event = false;
	bool do_nonstall_irq = false;
	bool nonstall_is_ce = false;
	bool do_drain = false;
	u32 nonstall_ce_eng = 0;
	u32 wake_client = 0;
	u32 wake_chan = 0;
	u32 wake_gr3d = 0;
	u32 guest_put = 0;
	int ret;

	if (!vgpu || !h_channel || !atomic_read(&verbatim_active_lanes))
		return false;

	mutex_lock(&verbatim_lock);
	lane = verbatim_lane_find_locked(vgpu, h_client, h_channel);
	if (!lane || lane->state == VERBATIM_LANE_FREE ||
	    lane->state == VERBATIM_LANE_FAULTED) {
		mutex_unlock(&verbatim_lock);
		return false;
	}

	if (lane->state == VERBATIM_LANE_PROMOTED) {
		/*
		 * True lazy HW-slot allocation for CUDA pools: libcuda
		 * pre-allocates 8 GR0 + 12 CE pool channels per context while
		 * only kicking active streams. Peek wire GP_PUT (10 ns) and
		 * skip building a physical host HW lane until GP_PUT != 0.
		 */
		if (lane->lazy_on_kick && lane->guest_userd_wire_pa) {
			u32 wput = 0;

			if (verbatim_lane_userd_read32(lane,
					lane->guest_userd_wire_pa,
					lane->guest_userd_wire_as,
					GSP_VERBATIM_USERD_GPPUT_OFF,
					&wput) ||
			    wput == 0 || wput >= lane->guest_gpfifo_entries) {
				mutex_unlock(&verbatim_lock);
				return false;
			}
			if (READ_ONCE(gsp_phys_verbatim_debug) >= 1u)
				pr_info_ratelimited("vgsp-verbatim: lazy_on_kick wake slot=%u hc=0x%x hChan=0x%x wput=%u\n",
						    lane->slot, lane->h_client,
						    lane->h_channel, wput);
		}
		ret = verbatim_lane_ensure_hw_locked(lane);
		if (ret) {
			mutex_unlock(&verbatim_lock);
			return false;
		}
	}

	/* Latch BAR1-aliased USERD on first activity (or upgrade from frontier). */
	if (!lane->guest_userd_latched && !lane->inflight &&
	    !lane->burst_active)
		verbatim_latch_userd_locked(lane);

	if (lane->guest_userd_latched) {
		/* Read current guest GP_PUT. */
		if (verbatim_lane_userd_read32(lane,
					       lane->guest_userd_pa,
					       lane->guest_userd_as,
					       GSP_VERBATIM_USERD_GPPUT_OFF,
					       &guest_put)) {
			mutex_unlock(&verbatim_lock);
			return lane->inflight || lane->burst_active;
		}
		if (guest_put >= lane->guest_gpfifo_entries) {
			mutex_unlock(&verbatim_lock);
			return lane->inflight || lane->burst_active;
		}

		/*
		 * Track live GP_PUT advancement; if an initial BAR1 latch stays
		 * frozen at put == get for 3 s while the guest is ringing
		 * doorbells, probe BAR1 for an advancing alternative slot before
		 * giving up on the latch.
		 */
		if (guest_put != lane->userd_last_put) {
			if (guest_put != lane->userd_initial_put)
				lane->userd_put_advanced = true;
			lane->userd_last_put = guest_put;
			lane->userd_last_adv_at = jiffies;
			WRITE_ONCE(lane->last_activity_ns, ktime_get_ns());
			lane->userd_latched_pokes =
				atomic64_read(&verbatim_doorbell_pokes);
		} else if (!lane->inflight && !lane->burst_active &&
			   !(vgpu->is_wddm_guest &&
			     lane->guest_userd_as == GSP_VERBATIM_AP_SYS) &&
			   !(nv_vgpu_bar1_mmu_active(vgpu) &&
			     lane->guest_userd_pa == lane->guest_userd_wire_pa) &&
			   guest_put == lane->guest_get &&
			   !lane->userd_put_advanced &&
			   lane->userd_relatch_count < GSP_VERBATIM_USERD_RELATCH_MAX &&
			   time_after(jiffies,
				      lane->userd_last_adv_at +
				      msecs_to_jiffies(GSP_VERBATIM_USERD_RELATCH_MS))) {
			u64 pokes_now = atomic64_read(&verbatim_doorbell_pokes);

			if (pokes_now > lane->userd_latched_pokes &&
			    !verbatim_any_inflight_locked(vgpu)) {
				u64 alt_off = 0;
				u32 alt_put = 0, alt_get = 0;
				int alt_score = -1;
				bool alt_fz = false;

				if (verbatim_scan_bar1_userd_locked(lane,
						lane->guest_userd_as == GSP_VERBATIM_AP_FB ?
							lane->guest_userd_pa : ~0ULL,
						true, lane->guest_get,
						&alt_off, &alt_put, &alt_get,
						&alt_score, &alt_fz)) {
					if (lane->guest_userd_as == GSP_VERBATIM_AP_FB &&
					    lane->userd_reject_n <
						GSP_VERBATIM_USERD_REJECT_MAX)
						lane->userd_reject_offs[lane->userd_reject_n++] =
							lane->guest_userd_pa;
					pr_warn("vgsp-verbatim: USERD no-advance re-latch slot=%u hc=0x%x hChan=0x%x old=0x%llx/as=%u -> bar1=0x%llx put=%u->%u get=%u score=%d fz=%u (try %u/%u)\n",
						lane->slot, lane->h_client,
						lane->h_channel,
						lane->guest_userd_pa,
						lane->guest_userd_as, alt_off,
						guest_put, alt_put, alt_get,
						alt_score, alt_fz ? 1u : 0u,
						lane->userd_relatch_count + 1u,
						GSP_VERBATIM_USERD_RELATCH_MAX);
					verbatim_lane_unpin_userd_locked(lane);
					lane->guest_userd_pa = alt_off;
					lane->guest_userd_as = GSP_VERBATIM_AP_FB;
					lane->userd_relatch_count++;
					lane->userd_initial_put = alt_put;
					lane->userd_last_put = alt_put;
					lane->userd_put_advanced = true;
					lane->userd_last_adv_at = jiffies;
					lane->userd_latched_pokes = pokes_now;
					gsp_sema_service_guest_write(vgpu,
						lane->guest_userd_pa +
						GSP_VERBATIM_USERD_GPGET_OFF,
						lane->guest_userd_as,
						&lane->guest_get,
						sizeof(lane->guest_get));
					dma_wmb();
					guest_put = alt_put;
				} else {
					lane->userd_last_adv_at = jiffies;
					lane->userd_latched_pokes = pokes_now;
				}
			}
		}
	} else if (verbatim_lane_is_mode2_dev_gr(lane)) {
		/*
		 * Fix B: zero-stall ring-frontier fallback for mode=2
		 * Device-parented GR0 channels while real USERD has not
		 * latched yet. Uses ring_shadow to distinguish newly written
		 * entries across ring wrap, while verbatim_latch_userd_locked()
		 * continues probing between batches to upgrade seamlessly.
		 */
		if (lane->inflight) {
			guest_put = lane->ring_frontier_put;
		} else if (lane->burst_active) {
			if (lane->tail_deferred) {
				lane->ring_frontier_put =
					verbatim_probe_ring_frontier_locked(
						lane, lane->burst_target_put);
				guest_put = lane->ring_frontier_put;
			} else {
				guest_put = lane->burst_target_put;
			}
		} else {
			u64 pokes_now = atomic64_read(&verbatim_doorbell_pokes);
			bool allow_frontier =
				lane->ring_frontier_active ||
				(lane->userd_scan_tries >= 1u &&
				 pokes_now > lane->promote_pokes) ||
				time_after_eq(jiffies,
					lane->ready_since +
					msecs_to_jiffies(
						GSP_VERBATIM_FRONTIER_GRACE_MS));

			if (!allow_frontier) {
				mutex_unlock(&verbatim_lock);
				return false;
			}
			guest_put = verbatim_probe_ring_frontier_locked(
					lane, lane->guest_get);
			if (guest_put == lane->guest_get) {
				mutex_unlock(&verbatim_lock);
				return false;
			}
			lane->ring_frontier_active = true;
			lane->ring_frontier_put = guest_put;
			WRITE_ONCE(lane->last_activity_ns, ktime_get_ns());
			if (!lane->ring_frontier_logged) {
				lane->ring_frontier_logged = true;
				pr_info("vgsp-verbatim: RING-FRONTIER fallback active slot=%u hc=0x%x hChan=0x%x guest=%u->%u (USERD unlatched after %u tries pokes=%llu->%llu)\n",
					lane->slot, lane->h_client,
					lane->h_channel, lane->guest_get,
					guest_put, lane->userd_scan_tries,
					(unsigned long long)lane->promote_pokes,
					(unsigned long long)pokes_now);
			}
		}
	} else {
		mutex_unlock(&verbatim_lock);
		return false;
	}

	/* Step 1: Lockless completion poll / watchdog if any batch is in flight. */
	if (lane->inflight) {
		u32 sem_val = READ_ONCE(*(u32 *)lane->hw.c[GSP_PHYS_HW_C_SEM].va);
		u32 hmask = lane->hw.gp_fifo_entries - 1u;
		bool completed = false;
		u32 gget = lane->guest_get;
		u64 now_ns = 0;

		dma_rmb();
		if (!vgpu->is_gb10b)
			lane->host_get_cached = READ_ONCE(*(u32 *)((u8 *)lane->hw.c[GSP_PHYS_HW_C_USERD].va +
								   GSP_VERBATIM_USERD_GPGET_OFF)) & hmask;

		if (lane->pipe_cnt > 0) {
			while (lane->pipe_cnt > 0) {
				struct gsp_verbatim_pipe_ent *pe =
					&lane->pipe_q[lane->pipe_head];

				if ((s32)(sem_val - pe->seq) < 0)
					break;
				if (vgpu->is_gb10b)
					lane->host_get_cached = pe->host_end & hmask;
				gget = pe->guest_end;
				lane->pipe_head = (lane->pipe_head + 1u) %
						  GSP_VERBATIM_PIPE_MAX;
				lane->pipe_cnt--;
				completed = true;
			}
			if (completed) {
				lane->guest_get = gget;
				if (lane->pipe_cnt > 0) {
					struct gsp_verbatim_pipe_ent *nx =
						&lane->pipe_q[lane->pipe_head];

					lane->inflight_seq = nx->seq;
					lane->inflight_guest_end = nx->guest_end;
					lane->inflight_since = jiffies;
					lane->inflight_since_ns = ktime_get_ns();
				} else {
					verbatim_lane_set_inflight(lane, false);
				}
			}
		} else if ((s32)(sem_val - lane->inflight_seq) >= 0) {
			gget = lane->inflight_guest_end;
			if (vgpu->is_gb10b)
				lane->host_get_cached = lane->host_put & hmask;
			lane->guest_get = gget;
			verbatim_lane_set_inflight(lane, false);
			completed = true;
		}

		if (completed) {
			now_ns = ktime_get_ns();
			WRITE_ONCE(lane->last_activity_ns, now_ns);
			if (lane->guest_userd_latched) {
				verbatim_lane_userd_write32(lane,
					lane->guest_userd_pa,
					lane->guest_userd_as,
					GSP_VERBATIM_USERD_GPGET_OFF,
					gget);
				dma_wmb();
			}
			if (lane->is_ce) {
				gsp_sema_service_verbatim_ce_witness(vgpu,
					lane->h_channel, lane->slot, 1u,
					NULL, 0);
				verbatim_ce_coverage_post_locked(lane);
			}

			if (vgpu->is_gb10b || vgpu->is_wddm_guest) {
				do_nonstall_irq = true;
				nonstall_is_ce = lane->is_ce;
				nonstall_ce_eng = lane->ce_engine_type;
			}
			/*
			 * Coalesce completion wake events (and host status
			 * ring drain) so high-rate CUDA / vLLM batches cannot
			 * overflow the 63-slot guest GSP-RM status ring or
			 * thrash the host booter lock on every kernel finish.
			 * On GB10B, direct hardware non-stall IRQs wake CUDA
			 * Event(blocking=True)/stream sync locklessly; only
			 * post RM events for lanes that may have 3D/Xorg
			 * notifyIndex==0 completion listeners (Pass 1/2/3 skips
			 * non-zero error notifiers).
			 */
			if (time_after_eq(jiffies,
					  lane->last_event_at +
					  msecs_to_jiffies(vgpu->is_gb10b ?
							   10 : 4))) {
				do_wake_event = true;
				do_drain = true;
				wake_client = lane->h_client;
				wake_chan = lane->h_channel;
				wake_gr3d = lane->h_gr3d;
				lane->last_event_at = jiffies;
			} else if (!vgpu->is_gb10b) {
				do_drain = true;
			}
			active_work = true;

			if (READ_ONCE(gsp_phys_verbatim_debug) >= 1u &&
			    lane->dbg1_log < GSP_VERBATIM_DBG1_CAP) {
				lane->dbg1_log++;
				pr_info("vgsp-verbatim: DONE %s slot=%u eng=%u seq=%u guest_get=%u guest_put=%u host_get=%u host_put=%u\n",
					lane->is_ce ? "CE" : "GR", lane->slot,
					lane->is_ce ? lane->ce_engine_type :
						      lane->raw_engine_type,
					lane->inflight_seq, lane->guest_get,
					guest_put, lane->host_get_cached,
					lane->host_put);
			}
			verbatim_perf_log(lane, now_ns);
			verbatim_wddm_sem_audit(lane);
		} else {
			u32 tmo_ms = clamp_t(u32,
				READ_ONCE(gsp_phys_verbatim_timeout_ms),
				500u, 1800000u);

			if (time_after(jiffies,
				       lane->inflight_since +
				       msecs_to_jiffies(tmo_ms))) {
				u64 now_ns = ktime_get_ns();

				memset(&fi, 0, sizeof(fi));
				gsp_phys_hw_lane_fault_diag(&lane->hw, &fi);
				pr_err("vgsp-verbatim: WATCHDOG TIMEOUT slot=%u hc=0x%x hChan=0x%x gcid=%u host_tok=0x%x seq=%u sem=0x%08x guest=%u/%u host=%u/%u after %u ms (xid=0x%x err=\"%s\")\n",
				       lane->slot, lane->h_client,
				       lane->h_channel, lane->guest_cid,
				       lane->hw.token, lane->inflight_seq,
				       sem_val, lane->guest_get, guest_put,
				       lane->host_get_cached, lane->host_put,
				       tmo_ms, fi.valid ? fi.except_type : 0u,
				       fi.valid ? fi.err : "none");
				verbatim_perf_log(lane, now_ns);
				if (lane->perf_n && lane->batch_buf) {
					u32 last[GSP_VERBATIM_TAIL_SCAN_DW];
					u32 wndw = 0, wi;
					int wr;

					for (wi = 0; wi < lane->perf_n; wi++)
						wndw += (lane->batch_buf[wi].e1 >> 10) &
							0x1fffffu;
					wr = verbatim_read_batch_tail(lane,
							lane->batch_buf,
							lane->perf_n, last);
					if (!wr)
						pr_err("vgsp-verbatim: TAIL-SCAN watchdog seq=%u n=%u ndw=%u last=%08x,%08x,%08x,%08x,%08x,%08x,%08x,%08x\n",
						       lane->inflight_seq,
						       lane->perf_n, wndw,
						       last[0], last[1],
						       last[2], last[3],
						       last[4], last[5],
						       last[6], last[7]);
					if (lane->perf_n && lane->vas) {
						u64 fva = ((u64)(lane->batch_buf[0].e1 & 0xffu) << 32) |
							  (u64)(lane->batch_buf[0].e0 & ~3u);
						u32 fdw = (lane->batch_buf[0].e1 >> 10) & 0x1fffffu;
						u32 head[24] = { };
						u32 want_dw = min_t(u32, fdw, 24u);

						if (want_dw && !verbatim_read_guest_va(
								lane, fva, head,
								want_dw * 4u)) {
							u32 uget = 0, uput = 0, csem = 0, gsem = 0;

							if (lane->hw.c[GSP_PHYS_HW_C_USERD].va) {
								uget = get_unaligned_le32((u8 *)lane->hw.c[GSP_PHYS_HW_C_USERD].va + 0x88);
								uput = get_unaligned_le32((u8 *)lane->hw.c[GSP_PHYS_HW_C_USERD].va + 0x8c);
							}
							verbatim_read_guest_va(lane, 0x201a0ff70ULL, &csem, 4);
							verbatim_read_guest_va(lane, 0x201a0fff0ULL, &gsem, 4);
							pr_err("vgsp-verbatim: HEAD-SCAN watchdog seq=%u va=0x%llx dw=%u userd=%u/%u csem=0x%x gsem=0x%x [0..7]=%08x,%08x,%08x,%08x,%08x,%08x,%08x,%08x [8..15]=%08x,%08x,%08x,%08x,%08x,%08x,%08x,%08x [16..23]=%08x,%08x,%08x,%08x,%08x,%08x,%08x,%08x\n",
							       lane->inflight_seq, fva, fdw,
							       uget, uput, csem, gsem,
							       head[0], head[1], head[2], head[3],
							       head[4], head[5], head[6], head[7],
							       head[8], head[9], head[10], head[11],
							       head[12], head[13], head[14], head[15],
							       head[16], head[17], head[18], head[19],
							       head[20], head[21], head[22], head[23]);
							if (lane->is_ce && fdw >= 12u && head[6] == 0x20028102u) {
								u64 dva = ((u64)head[7] << 32) | (u64)head[8];
								struct gsp_verbatim_win *dw = NULL, *tw;
								u32 pde = (u32)(dva >> 21);

								mutex_lock(&lane->vas->mirror_lock);
								hash_for_each_possible(lane->vas->win_ht, tw, node, pde) {
									if (tw->pde_index == pde) {
										dw = tw;
										break;
									}
								}
								if (dw)
									pr_err("vgsp-verbatim: CE-DST va=0x%llx pde=%u inst=%u shape=%u gpte0=0x%016llx hpte0=0x%016llx pt_va0=0x%016llx hpte511=0x%016llx\n",
									       dva, pde, dw->installed, dw->fast_shape,
									       dw->guest_pte[0],
									       le64_to_cpu(dw->host_pte[0]),
									       dw->pt.va ? get_unaligned_le64(dw->pt.va) : 0ULL,
									       le64_to_cpu(dw->host_pte[511]));
								else
									pr_err("vgsp-verbatim: CE-DST va=0x%llx pde=%u NOT IN win_ht!\n",
									       dva, pde);
								mutex_unlock(&lane->vas->mirror_lock);
							}
						}
					}
				}
				/*
				 * GRWD bit 1: the PBDMA dump cannot show the
				 * FE's own semaphore latch. Read it and, when
				 * the engine is waiting on an acquire that is
				 * provably behind (poison or <= 1 MiB delta),
				 * author the acquire's payload through the
				 * verified release resolver. A word already at
				 * or past the payload is never touched. On a
				 * successful read-back the lane is left alive
				 * with a fresh timeout so the flush tail can
				 * retire; otherwise the legacy fault path runs.
				 */
				if ((READ_ONCE(gsp_phys_verbatim_grwd) &
				     GSP_VERBATIM_GRWD_SEM_HEAL) &&
				    !lane->is_ce && lane->vas &&
				    lane->vas->guest_pdb_pa &&
				    lane->grwd_heals <
					GSP_VERBATIM_GRWD_HEAL_MAX) {
					u32 sa = 0, sb = 0, sc = 0, sd = 0;
					u32 cur = 0, back = 0, sap = 0;
					u64 sva, spa = 0;
					bool ge, ambig = false;
					int hrc;
					u32 oi;

					gsp_phys_hw_fe_sem_read(&sa, &sb,
								&sc, &sd);
					sva = ((u64)(sa & 0xffu) << 32) | sb;
					ge = !!(sd & BIT(16));
					if ((sd & 3u) == 1u && sva) {
						pr_info("vgsp-verbatim: GRWD-SEM slot=%u hc=0x%x hChan=0x%x va=0x%llx pay=%u op=%u cmp_ge=%u awaken=%u pipe=%u struct_one=%u\n",
							lane->slot, lane->h_client,
							lane->h_channel,
							(unsigned long long)sva,
							sc, sd & 3u, ge ? 1u : 0u,
							(sd >> 20) & 1u,
							(sd >> 12) & 0xfu,
							(sd >> 28) & 1u);
						/*
						 * Resolve strictly through this
						 * lane's own guest PDB so a
						 * multi-lane mode=2 setup never
						 * reads/writes another lane's
						 * VAS, and refuse if another
						 * inflight GR lane also maps
						 * the same VA.
						 */
						hrc = verbatim_guest_walk_va(
							lane->vgpu,
							lane->vas->guest_pdb_pa,
							lane->vas->guest_pdb_entries,
							lane->vas->guest_pdb_vidmem,
							sva, &spa, &sap);
						for (oi = 0; !hrc && oi < GSP_VERBATIM_MAX_GR_LANES; oi++) {
							struct gsp_verbatim_lane *o = &verbatim_lanes[oi];
							u64 opa = 0;
							u32 oap = 0;

							if (o == lane ||
							    o->state != VERBATIM_LANE_READY ||
							    o->is_ce || !o->inflight ||
							    !o->vas ||
							    o->vas == lane->vas ||
							    !o->vas->guest_pdb_pa)
								continue;
							if (!verbatim_guest_walk_va(
								o->vgpu,
								o->vas->guest_pdb_pa,
								o->vas->guest_pdb_entries,
								o->vas->guest_pdb_vidmem,
								sva, &opa, &oap)) {
								ambig = true;
								break;
							}
						}
						if (!hrc && !ambig)
							hrc = gsp_sema_service_guest_read(
								lane->vgpu, spa,
								sap, &cur,
								sizeof(cur));
						if (!hrc && !ambig &&
						    verbatim_sem_authorable(
							cur, sc, ge)) {
							lane->grwd_heals++;
							hrc = gsp_sema_service_guest_write(
								lane->vgpu, spa,
								sap, &sc,
								sizeof(sc));
							if (!hrc) {
								dma_wmb();
								hrc = gsp_sema_service_guest_read(
									lane->vgpu,
									spa, sap,
									&back,
									sizeof(back));
							}
							pr_info("vgsp-verbatim: GRWD-HEAL slot=%u hc=0x%x hChan=0x%x va=0x%llx pa=0x%llx ap=%u pay=%u cur=%u rc=%d back=%u ev=%s\n",
								lane->slot,
								lane->h_client,
								lane->h_channel,
								(unsigned long long)sva,
								(unsigned long long)spa,
								sap, sc, cur,
								hrc, back,
								(!hrc &&
								 back == sc) ?
								 "written" :
								 "skip");
							if (!hrc && back == sc) {
								lane->inflight_since =
									jiffies;
								lane->inflight_since_ns =
									ktime_get_ns();
								active_work = true;
								mutex_unlock(
								  &verbatim_lock);
								goto post_unlock;
							}
						} else {
							pr_info("vgsp-verbatim: GRWD-HEAL slot=%u hc=0x%x hChan=0x%x va=0x%llx pay=%u cur=%u rc=%d ambig=%u ev=skip (not authorable)\n",
								lane->slot,
								lane->h_client,
								lane->h_channel,
								(unsigned long long)sva,
								sc, cur, hrc,
								ambig ? 1u : 0u);
						}
					} else {
						pr_info("vgsp-verbatim: GRWD-SEM slot=%u hc=0x%x hChan=0x%x va=0x%llx pay=%u op=%u ev=none (no latched acquire)\n",
							lane->slot, lane->h_client,
							lane->h_channel,
							(unsigned long long)sva,
							sc, sd & 3u);
					}
				}
#ifdef CONFIG_VFIO_VGSP_EXP_KV_ISOLATION
				kv_lane_lost(lane);
#endif
				WRITE_ONCE(lane->state, VERBATIM_LANE_FAULTED);
				verbatim_lane_set_inflight(lane, false);
				WRITE_ONCE(lane->burst_active, false);
				lane->ring_frontier_active = false;
				lane->ce_cov_pending = false;
				do_wake_event = true;
				wake_client = lane->h_client;
				wake_chan = lane->h_channel;
				wake_gr3d = lane->h_gr3d;
				mutex_unlock(&verbatim_lock);
				goto post_unlock;
			}
			if (!gsp_phys_verbatim_thread_running())
				active_work = true;
			/*
			 * Mid-batch non-stall IRQ pulse on GB10B: CUDA Graphs
			 * containing cuGraphAddHostNode (e.g. NCCL proxy graph
			 * launch) and cudaLaunchHostFunc emit a mid-batch
			 * NON_STALL_INTERRUPT and pause on a host-written
			 * semaphore before the batch tail completes. Rate-limit
			 * globally per vGPU to <=1 IRQ per 5 ms (never floods
			 * guest vCPU 0 when many streams are inflight at once).
			 */
			if (vgpu->is_gb10b || vgpu->is_wddm_guest) {
				u64 mid_ns = ktime_get_ns();

				if (mid_ns - lane->last_mid_irq_ns >= 5000000ULL &&
				    mid_ns - vgpu->verbatim_last_mid_irq_ns >= 5000000ULL) {
					lane->last_mid_irq_ns = mid_ns;
					vgpu->verbatim_last_mid_irq_ns = mid_ns;
					do_nonstall_irq = true;
					nonstall_is_ce = lane->is_ce;
					nonstall_ce_eng = lane->ce_engine_type;
				}
			}
			if (!(vgpu->is_gb10b && READ_ONCE(gsp_phys_verb_pipeline) &&
			      lane->pipe_cnt < min_t(u32, GSP_VERBATIM_PIPE_MAX,
						     gsp_phys_hw_gb10b_tail_slots()) &&
			      lane->vas && !READ_ONCE(lane->vas->unmap_deferred) &&
			      (lane->burst_active || guest_put != lane->guest_submitted))) {
				mutex_unlock(&verbatim_lock);
				goto post_unlock;
			}
		}
	}

	/*
	 * Step 2: Submit the guest's committed GP_PUT burst.
	 *
	 * Never inject the 18-dword flush tail mid-burst: an open multi-entry
	 * guest method packet (e.g. inline data spanning consecutive GPFIFO
	 * entries) would swallow our tail dwords as method payload. Only
	 * append the flush tail when chunk_end == burst_target_put (the
	 * guest-committed GP_PUT boundary). With a 4096-entry host ring,
	 * bursts up to 4094 entries submit atomically in one shot; larger
	 * bursts stream intermediate chunks with append_tail=false and poll
	 * host GP_GET for ring space until the final chunk closes with a tail.
	 * The M1 tail guard below additionally withholds the tail while the
	 * final method run is still open even at a GP_PUT boundary.
	 */
	{
		bool use_pipe = vgpu->is_gb10b &&
				READ_ONCE(gsp_phys_verb_pipeline);
		u32 pipe_lim = min_t(u32, GSP_VERBATIM_PIPE_MAX,
				     gsp_phys_hw_gb10b_tail_slots());
		u32 cur_sub = use_pipe ? lane->guest_submitted : lane->guest_get;
		bool can_sub = !lane->inflight ||
			       (use_pipe &&
				lane->pipe_cnt < pipe_lim &&
				lane->vas &&
				!READ_ONCE(lane->vas->unmap_deferred));

	if (can_sub &&
	    (lane->burst_active || guest_put != cur_sub)) {
		u32 entries = lane->guest_gpfifo_entries;
		u32 hmask = lane->hw.gp_fifo_entries - 1u;
		/*
		 * Blackwell (CA6F) removed GPGet from USERD (0x00..0x8b is
		 * reserved/zero); track host_get_cached from hardware tail
		 * semaphore completions instead of reading USERD + 0x88.
		 */
		u32 hget = vgpu->is_gb10b ?
			   (lane->host_get_cached & hmask) :
			   (READ_ONCE(*(u32 *)((u8 *)lane->hw.c[GSP_PHYS_HW_C_USERD].va +
					       GSP_VERBATIM_USERD_GPGET_OFF)) & hmask);
		u32 hfree = (hget - lane->host_put - 1u) & hmask;
		u32 ring_cap = min_t(u32, GSP_VERBATIM_BATCH_MAX,
				     lane->hw.gp_fifo_entries - 2u);
		u32 rem, n = 0, n_orig, chunk_end, i, seq = 0;
		u32 tail_seq_now = 0, scan_left = 0;
		int scan_err = 0;
		bool append_tail = false, tail_decided = false, scan_ok = false;
		bool want_tail_log = false;
		u64 perf_start_ns = ktime_get_ns();
		u64 perf_first_ns = 0, perf_last_ns = 0;

		if (!lane->burst_active) {
			u32 deb_ms = READ_ONCE(gsp_phys_verb_mirror_debounce_ms);
			u64 ggen_before = (u64)atomic64_read(&vgpu->gddr6_state_gen);
			bool skip_mirror = false;

			/* Pre-submission incremental VAS mirror sync. */
			mutex_lock(&lane->vas->mirror_lock);
			if (!vgpu->is_wddm_guest &&
			    lane->batches_submitted > 0 &&
			    lane->vas->nwins > 0 && lane->vas->last_sync_ns &&
			    !READ_ONCE(lane->vas->unmap_deferred) &&
			    !READ_ONCE(lane->vas->promote_pending)) {
				bool inv_pending = false;

				if (vgpu->gsp_comm_ctx) {
					struct gsp_emu_context *ectx =
						vgpu->gsp_comm_ctx;

					if ((gsp_emu_shadow_read32(ectx,
						GSP_EMU_REG_MMU_INVALIDATE) &
					     GSP_EMU_MMU_INVALIDATE_TRIGGER) ||
					    (gsp_emu_shadow_read32(ectx,
						GSP_EMU_REG_MMU_INVALIDATE_WIN) &
					     GSP_EMU_MMU_INVALIDATE_TRIGGER))
						inv_pending = true;
				}
				if (!inv_pending) {
				u64 delta = perf_start_ns >=
					    lane->vas->last_sync_ns ?
					    (perf_start_ns -
					     lane->vas->last_sync_ns) : 0;

				if (deb_ms &&
				    delta < (u64)deb_ms * 1000000ULL) {
					skip_mirror = true;
				} else if (!vgpu->is_gb10b &&
					   READ_ONCE(gsp_phys_verb_pte_smart) &&
					   lane->vas->synced_pte_gen ==
					   (u64)atomic64_read(&verbatim_pte_gen) &&
					   delta < 100000000ULL) {
					u64 dirty_ns = READ_ONCE(verbatim_pte_dirty_ns);
					u64 settle_ns = (u64)READ_ONCE(
						gsp_phys_verb_pte_settle_ms) *
						1000000ULL;

					if (!dirty_ns ||
					    lane->vas->last_sync_start_ns >=
					    dirty_ns + settle_ns)
						skip_mirror = true;
				}
				}
			}
			if (!skip_mirror) {
				verbatim_vas_rebase_if_stale(lane);
				ret = verbatim_full_mirror_locked(lane->vas,
								  "pre-submit",
								  lane);
			} else {
				if (!vgpu->is_gb10b)
					verbatim_fb_reconcile_one_vas_locked(
						lane->vas);
				ret = 0;
			}
			if (!ret && !skip_mirror &&
			    !vgpu->is_wddm_guest && !vgpu->is_gb10b &&
			    READ_ONCE(lane->vas->unmap_deferred)) {
				/*
				 * A 2 MiB huge window or live PTE slot in this
				 * VAS had a pending remap/unmap deferred while
				 * a sibling lane was inflight. Hold this
				 * submission until the inflight lane drains so
				 * the GPU never writes through a stale PTE into
				 * a freed/reused guest page. Only keep tight
				 * polling if a sibling is actually inflight.
				 */
				bool sib_inflight =
					atomic_read(&lane->vas->inflight_lanes) > 0;

				mutex_unlock(&lane->vas->mirror_lock);
				if (!vgpu->is_gb10b &&
				    (u64)atomic64_read(&vgpu->gddr6_state_gen) !=
				    ggen_before)
					verbatim_fb_reconcile_all_vas_locked(vgpu);
				active_work = sib_inflight;
				mutex_unlock(&verbatim_lock);
				if (!sib_inflight)
					usleep_range(500, 1000);
				goto post_unlock;
			}
			mutex_unlock(&lane->vas->mirror_lock);
			if (!vgpu->is_gb10b &&
			    (u64)atomic64_read(&vgpu->gddr6_state_gen) !=
			    ggen_before)
				verbatim_fb_reconcile_all_vas_locked(vgpu);
			if (ret) {
				pr_warn_ratelimited("vgsp-verbatim: pre-submit sync_vas failed slot=%u ret=%d\n",
						    lane->slot, ret);
				active_work = true;
				mutex_unlock(&verbatim_lock);
				goto post_unlock;
			}
			WRITE_ONCE(lane->burst_active, true);
			lane->burst_target_put = guest_put;
			lane->burst_cursor = cur_sub;
			lane->burst_since = jiffies;
			lane->pb_run_left = 0;
			lane->pb_run_unknown = false;
			WRITE_ONCE(lane->tail_deferred, false);
		} else if (lane->tail_deferred &&
			   guest_put != lane->burst_target_put) {
			/*
			 * Tail guard: the guest committed more of the open
			 * method run. Extend the burst to the new boundary;
			 * the rem/scan below decides whether the run now
			 * closes at a method boundary.
			 */
			lane->burst_target_put = guest_put;
			lane->tail_deferred_since = jiffies;
		}
		if (!vgpu->is_gb10b && gsp_phys_gddr6_enabled() &&
		    READ_ONCE(lane->vas->synced_gddr6_gen) !=
		    (u64)atomic64_read(&vgpu->gddr6_state_gen)) {
			mutex_lock(&lane->vas->mirror_lock);
			verbatim_fb_reconcile_one_vas_locked(lane->vas);
			mutex_unlock(&lane->vas->mirror_lock);
		}

		rem = (lane->burst_target_put >= lane->burst_cursor) ?
		      (lane->burst_target_put - lane->burst_cursor) :
		      (entries - lane->burst_cursor + lane->burst_target_put);
		if (!rem) {
			u32 tmo_ms = clamp_t(u32,
				READ_ONCE(gsp_phys_verbatim_timeout_ms),
				500u, 1800000u);

			if (lane->tail_deferred &&
			    time_before(jiffies,
					lane->tail_deferred_since +
					msecs_to_jiffies(tmo_ms))) {
				/*
				 * The open method run has not been continued
				 * yet. Nothing to replay; the guest's next
				 * doorbell re-runs this tick. Keep the burst
				 * (and the guest cursor) where they are.
				 */
				active_work = false;
				mutex_unlock(&verbatim_lock);
				goto post_unlock;
			}
			if (lane->tail_deferred) {
				/*
				 * No continuation arrived within the
				 * watchdog window: the guest's open method
				 * run is not being continued (it is blocked
				 * on this lane). Fault the lane now instead
				 * of appending a tail that would itself be
				 * swallowed and add a second watchdog wait.
				 */
				pr_err("vgsp-verbatim: TAIL-DEFER-TIMEOUT slot=%u hc=0x%x hChan=0x%x guest=%u put=%u after %u ms (open method run never continued; faulting the lane)\n",
				       lane->slot, lane->h_client,
				       lane->h_channel, lane->burst_cursor,
				       lane->burst_target_put, tmo_ms);
#ifdef CONFIG_VFIO_VGSP_EXP_KV_ISOLATION
				kv_lane_lost(lane);
#endif
				WRITE_ONCE(lane->state, VERBATIM_LANE_FAULTED);
				WRITE_ONCE(lane->burst_active, false);
				verbatim_lane_set_inflight(lane, false);
				WRITE_ONCE(lane->tail_deferred, false);
				lane->ring_frontier_active = false;
				lane->ce_cov_pending = false;
				lane->pb_run_left = 0;
				lane->pb_run_unknown = false;
				do_wake_event = true;
				wake_client = lane->h_client;
				wake_chan = lane->h_channel;
				wake_gr3d = lane->h_gr3d;
				mutex_unlock(&verbatim_lock);
				goto post_unlock;
			}
			/*
			 * no-tail A/B: the burst has no synthetic flush
			 * tail, so no SEM release marks completion. Publish
			 * the guest-committed GP_PUT boundary as consumed
			 * (and wake the client) instead; the guest's own
			 * in-pushbuffer fences order the real work.
			 */
			if (READ_ONCE(gsp_phys_verbatim_no_tail)) {
				u32 gget = lane->burst_target_put;

				lane->guest_get = gget;
				lane->guest_submitted = gget;
				lane->burst_cursor = gget;
				if (lane->guest_userd_latched) {
					verbatim_lane_userd_write32(lane,
						lane->guest_userd_pa,
						lane->guest_userd_as,
						GSP_VERBATIM_USERD_GPGET_OFF,
						gget);
					dma_wmb();
				}
				do_drain = true;
				do_wake_event = true;
				wake_client = lane->h_client;
				wake_chan = lane->h_channel;
				wake_gr3d = lane->h_gr3d;
			}
			WRITE_ONCE(lane->burst_active, false);
			mutex_unlock(&verbatim_lock);
			goto post_unlock;
		} else if (rem <= ring_cap && hfree >= rem + 1u) {
			n = rem;
			append_tail = true;
		} else if (vgpu->is_gb10b && rem >= 1u && hfree >= 2u) {
			/*
			 * Blackwell has no hardware USERD.GPGet; always close
			 * multi-chunk bursts with a tail semaphore so
			 * host_get_cached advances cleanly across ring wraps.
			 */
			n = min_t(u32, rem, min_t(u32, ring_cap, hfree - 1u));
			append_tail = true;
		} else if (vgpu->is_wddm_guest && rem >= 2u && hfree >= 2u) {
			/*
			 * Reserve 1 host GPFIFO slot so verbatim_wddm_gpfifo_selfmod_cut()
			 * can safely promote append_tail=true without exceeding hfree.
			 */
			n = min_t(u32, rem - 1u, min_t(u32, ring_cap, hfree - 1u));
			append_tail = false;
		} else if (!vgpu->is_wddm_guest && rem >= 2u && hfree >= 1u) {
			n = min_t(u32, rem - 1u, min_t(u32, ring_cap, hfree));
			append_tail = false;
		} else {
			u32 tmo_ms = clamp_t(u32,
				READ_ONCE(gsp_phys_verbatim_timeout_ms),
				500u, 1800000u);

			lane->host_get_cached = hget;
			if (time_after(jiffies,
				       lane->burst_since +
				       msecs_to_jiffies(tmo_ms))) {
				memset(&fi, 0, sizeof(fi));
				gsp_phys_hw_lane_fault_diag(&lane->hw, &fi);
				pr_err("vgsp-verbatim: WATCHDOG TIMEOUT (ring stall) slot=%u hc=0x%x hChan=0x%x gcid=%u host_tok=0x%x guest=%u..%u/%u host=%u/%u after %u ms (xid=0x%x err=\"%s\")\n",
				       lane->slot, lane->h_client,
				       lane->h_channel, lane->guest_cid,
				       lane->hw.token, lane->guest_get,
				       lane->burst_cursor,
				       lane->burst_target_put, hget,
				       lane->host_put, tmo_ms,
				       fi.valid ? fi.except_type : 0u,
				       fi.valid ? fi.err : "none");
#ifdef CONFIG_VFIO_VGSP_EXP_KV_ISOLATION
				kv_lane_lost(lane);
#endif
				WRITE_ONCE(lane->state, VERBATIM_LANE_FAULTED);
				WRITE_ONCE(lane->burst_active, false);
				lane->ring_frontier_active = false;
				lane->ce_cov_pending = false;
				do_wake_event = true;
				wake_client = lane->h_client;
				wake_chan = lane->h_channel;
				wake_gr3d = lane->h_gr3d;
				mutex_unlock(&verbatim_lock);
				goto post_unlock;
			}
			if (!gsp_phys_verbatim_thread_running())
				active_work = true;
			mutex_unlock(&verbatim_lock);
			goto post_unlock;
		}

		ret = verbatim_read_guest_ring(lane, lane->burst_cursor, n,
					       lane->batch_buf);
		if (ret) {
			pr_warn_ratelimited("vgsp-verbatim: guest ring read failed slot=%u cur=%u rem=%u ret=%d\n",
					    lane->slot, lane->burst_cursor,
					    rem, ret);
			WRITE_ONCE(lane->burst_active, false);
			mutex_unlock(&verbatim_lock);
			goto post_unlock;
		}

		/*
		 * For intermediate chunks (append_tail == false), prefer
		 * trimming back to a LEVEL=MAIN boundary if the chunk ended
		 * on a BIT(9) LEVEL=SUBROUTINE entry.
		 */
		if (!append_tail && n > 1u &&
		    (lane->batch_buf[n - 1u].e1 & BIT(9))) {
			u32 trim = n;

			while (trim > 1u &&
			       (lane->batch_buf[trim - 1u].e1 & BIT(9)))
				trim--;
			if (!(lane->batch_buf[trim - 1u].e1 & BIT(9)))
				n = trim;
		}

		/*
		 * WDDM self-modifying GPFIFO split & open-method boundary guard:
		 * cut right after any inline CE/I2M/GR LAUNCH_DMA targeting this
		 * channel's own GPFIFO ring and retire with a tail fence so the
		 * patched entries are re-read fresh from the guest ring on the
		 * next tick. If USERD.GP_PUT was sampled mid-packet with an open
		 * method run still awaiting its continuation GPFIFO entry (e.g.
		 * LOAD_INLINE_DATA header in GP[k], inline payload in GP[k+1]),
		 * never append our synthetic flush tail inside the open run:
		 * submit only the closed prefix when one exists, or briefly
		 * defer until the guest commits the continuation entry.
		 */
		if (vgpu->is_wddm_guest && n >= 1u) {
			bool selfmod_hit = false;
			u32 open_left = 0, last_closed = n;
			u32 cut = verbatim_wddm_gpfifo_selfmod_cut(
					lane, lane->batch_buf, n, &selfmod_hit,
					&open_left, &last_closed);

			if (open_left) {
				if (last_closed > 0u) {
					n = last_closed;
					append_tail = true;
					use_pipe = false;
					lane->open_pb_wait_since = 0;
				} else if (append_tail) {
					if (!lane->open_pb_wait_since)
						lane->open_pb_wait_since =
							jiffies;
					if (time_before(jiffies,
							lane->open_pb_wait_since +
							msecs_to_jiffies(2000))) {
						pr_info_ratelimited("vgsp-verbatim: deferring open-method WDDM submit slot=%u hc=0x%x hChan=0x%x n=%u left=%u cur=%u put=%u\n",
								    lane->slot,
								    lane->h_client,
								    lane->h_channel,
								    n, open_left,
								    lane->burst_cursor,
								    lane->burst_target_put);
						WRITE_ONCE(lane->burst_active,
							   false);
						active_work = true;
						mutex_unlock(&verbatim_lock);
						usleep_range(100, 300);
						goto post_unlock;
					}
					pr_warn_ratelimited("vgsp-verbatim: WDDM open-method submit slot=%u hc=0x%x hChan=0x%x left=%u still open after 2000 ms; submitting anyway\n",
							    lane->slot,
							    lane->h_client,
							    lane->h_channel,
							    open_left);
					lane->open_pb_wait_since = 0;
				}
			} else {
				lane->open_pb_wait_since = 0;
				if (cut < n || selfmod_hit) {
					n = cut;
					append_tail = true;
					use_pipe = false;
				}
			}
		}

		/*
		 * GRWD bit 0: the guest's frame-end subchannel-6 MEM_OP_D
		 * L2 invalidate entry has no host-software-method handler on
		 * the physical USER lane; replayed verbatim it parks the
		 * PBDMA and the flush tail behind it never retires (one
		 * watchdog + teardown per frame). Drop only the exact pure
		 * entry. The guest cursor/GP_GET accounting still advances
		 * over it (chunk_end below uses n_orig), so the guest sees
		 * the same consumed position it wrote.
		 */
		n_orig = n;
		if (n && (READ_ONCE(gsp_phys_verbatim_grwd) &
			  GSP_VERBATIM_GRWD_DROP_MEMOP_D) && !lane->is_ce) {
			u32 src, dst = 0;

			for (src = 0; src < n; src++) {
				u32 m0 = 0, m1 = 0;

				if (verbatim_entry_is_memop_d_inval(lane,
						&lane->batch_buf[src],
						&m0, &m1)) {
					if (lane->grwd_drop_log <
					    GSP_VERBATIM_DBG1_CAP) {
						lane->grwd_drop_log++;
						pr_info("vgsp-verbatim: GRWD-MEMOP-DROP slot=%u hc=0x%x hChan=0x%x idx=%u e0=%08x e1=%08x m0=%08x m1=%08x (subch-6 L2 invalidate entry not replayed)\n",
							lane->slot,
							lane->h_client,
							lane->h_channel,
							(lane->burst_cursor + src) %
								entries,
							lane->batch_buf[src].e0,
							lane->batch_buf[src].e1,
							m0, m1);
					}
					continue;
				}
				if (dst != src)
					lane->batch_buf[dst] =
						lane->batch_buf[src];
				dst++;
			}
			if (dst) {
				n = dst;
			} else {
				pr_warn_ratelimited("vgsp-verbatim: GRWD-MEMOP-DROP slot=%u all %u entries matched; keeping batch\n",
						    lane->slot, n_orig);
			}
		}

		/* Pre-submit PB address sanity & zero-length opcode audit. */
		for (i = 0; i < n; i++) {
			u32 e0 = lane->batch_buf[i].e0;
			u32 e1 = lane->batch_buf[i].e1;
			u32 len_dw = (e1 >> 10) & 0x1fffffu;

			if (len_dw == 0) {
				u32 op = e1 & 0xffu;

				if (op == 1u)
					pr_warn_ratelimited("vgsp-verbatim: guest ILLEGAL zero-len GPFIFO op at slot=%u idx=%u (e0=%08x e1=%08x)\n",
							    lane->slot,
							    (lane->burst_cursor + i) % entries,
							    e0, e1);
			} else {
				u64 pb_va = ((u64)(e1 & 0xffu) << 32) |
					    (u64)(e0 & ~3u);

				if ((pb_va >= GSP_VERBATIM_RSVD_VA_LO &&
				     pb_va < GSP_VERBATIM_RSVD_VA_HI) ||
				    (pb_va >= GSP_VERBATIM_RSVD_EXT_VA_LO &&
				     pb_va < GSP_VERBATIM_RSVD_EXT_VA_HI)) {
					pr_err("vgsp-verbatim: REFUSING guest PB VA 0x%llx inside host reserved VA hole slot=%u hc=0x%x hChan=0x%x gcid=%u host_tok=0x%x (e0=%08x e1=%08x)\n",
					       pb_va, lane->slot,
					       lane->h_client, lane->h_channel,
					       lane->guest_cid, lane->hw.token,
					       e0, e1);
#ifdef CONFIG_VFIO_VGSP_EXP_KV_ISOLATION
					kv_lane_lost(lane);
#endif
					WRITE_ONCE(lane->state, VERBATIM_LANE_FAULTED);
					WRITE_ONCE(lane->burst_active, false);
					lane->ring_frontier_active = false;
					lane->ce_cov_pending = false;
					do_wake_event = true;
					wake_client = lane->h_client;
					wake_chan = lane->h_channel;
					wake_gr3d = lane->h_gr3d;
					mutex_unlock(&verbatim_lock);
					goto post_unlock;
				}
			}

			if (READ_ONCE(gsp_phys_verbatim_debug) >= 2u &&
			    lane->dbg2_log < GSP_VERBATIM_DBG2_CAP) {
				u64 pb_va = ((u64)(e1 & 0xffu) << 32) |
					    (u64)(e0 & ~3u);
				u32 dw[16];
				u32 show = min_t(u32, len_dw, 16u);

				lane->dbg2_log++;
				pr_info("vgsp-verbatim: GP[%u] slot=%u e0=%08x e1=%08x pb=0x%llx len=%u lvl=%u sync=%u\n",
					(lane->burst_cursor + i) % entries,
					lane->slot, e0, e1, pb_va,
					len_dw, !!(e1 & BIT(9)),
					!!(e1 & BIT(31)));
				if (show &&
				    !verbatim_read_guest_va(lane, pb_va, dw,
							    show * 4u)) {
					pr_info("vgsp-verbatim:   pb[0..%u]: %08x %08x %08x %08x %08x %08x %08x %08x | %08x %08x %08x %08x %08x %08x %08x %08x\n",
						show - 1u,
						show > 0 ? dw[0] : 0,
						show > 1 ? dw[1] : 0,
						show > 2 ? dw[2] : 0,
						show > 3 ? dw[3] : 0,
						show > 4 ? dw[4] : 0,
						show > 5 ? dw[5] : 0,
						show > 6 ? dw[6] : 0,
						show > 7 ? dw[7] : 0,
						show > 8 ? dw[8] : 0,
						show > 9 ? dw[9] : 0,
						show > 10 ? dw[10] : 0,
						show > 11 ? dw[11] : 0,
						show > 12 ? dw[12] : 0,
						show > 13 ? dw[13] : 0,
						show > 14 ? dw[14] : 0,
						show > 15 ? dw[15] : 0);
				}
			}
		}

		/*
		 * Pre-submit pushbuffer-VA readiness gate: verify every
		 * non-empty GPFIFO entry's pushbuffer start page is already
		 * valid in the mirrored host VAS before ringing the physical
		 * GPU doorbell. During fast CUDA context creation the guest
		 * driver can kick a freshly created sibling channel milliseconds
		 * before its UVM CE writes the pushbuffer's guest PDE/PTE into
		 * bars[1]; deferring briefly (bounded 2 s) lets UVM CE land the
		 * PTE cleanly and prevents FAULT_PDE on the physical GPU.
		 */
		{
			u64 miss_va = 0;

			mutex_lock(&lane->vas->mirror_lock);
			for (i = 0; i < n; i++) {
				u32 e0 = lane->batch_buf[i].e0;
				u32 e1 = lane->batch_buf[i].e1;
				u32 len_dw = (e1 >> 10) & 0x1fffffu;
				u64 pb_va;
				struct gsp_verbatim_win *pw;

				if (!len_dw)
					continue;
				pb_va = ((u64)(e1 & 0xffu) << 32) |
					(u64)(e0 & ~3u);
				pw = verbatim_vas_find_win(lane->vas,
							   (u32)(pb_va >> 21));
				if (!pw || !pw->installed ||
				    !(le64_to_cpu(pw->host_pte[(pb_va >> 12) & 0x1ffu]) &
				      1ULL)) {
					miss_va = pb_va;
					break;
				}
			}
			mutex_unlock(&lane->vas->mirror_lock);

			if (miss_va) {
				if (!lane->pb_wait_since)
					lane->pb_wait_since = jiffies;
				if (time_before(jiffies,
						lane->pb_wait_since +
						msecs_to_jiffies(10000))) {
					pr_info_ratelimited("vgsp-verbatim: deferring submit slot=%u hc=0x%x hChan=0x%x: PB VA 0x%llx not mapped in VAS yet\n",
							    lane->slot,
							    lane->h_client,
							    lane->h_channel,
							    miss_va);
					WRITE_ONCE(lane->burst_active, false);
					lane->vas->last_sync_ns = 0;
					mutex_unlock(&verbatim_lock);
					usleep_range(500, 1000);
					goto post_unlock;
				}
				pr_warn_ratelimited("vgsp-verbatim: PB VA 0x%llx still unmapped on slot=%u after 10000 ms; submitting anyway\n",
						    miss_va, lane->slot);
			}
			lane->pb_wait_since = 0;
		}

		chunk_end = (lane->burst_cursor + n_orig) % entries;

		/*
		 * M1 tail guard: carry the guest method-run decoder across
		 * the chunks of this burst and refuse to append the flush
		 * tail while the last run is still open. The guest commits
		 * the continuation on a later GP_PUT; this burst then stays
		 * active and the tail is appended once a commit ends on a
		 * method boundary. A scan failure/budget overrun marks the
		 * rest of the burst legacy so the tail decision is unchanged.
		 */
		tail_decided = append_tail;
		if (append_tail && READ_ONCE(gsp_phys_verbatim_no_tail))
			append_tail = false;
		if ((READ_ONCE(gsp_phys_verbatim_tail_guard) &
		     GSP_VERBATIM_TAIL_GUARD_OPEN_METHOD) &&
		    !lane->pb_run_unknown) {
			u32 left = lane->pb_run_left;

			ret = verbatim_pb_run_scan(lane, lane->batch_buf, n,
						   &left);
			if (ret) {
				lane->pb_run_unknown = true;
				pr_warn_ratelimited("vgsp-verbatim: TAIL-GUARD-SCAN slot=%u hc=0x%x hChan=0x%x n=%u ret=%d (tail decision stays legacy for this burst)\n",
						    lane->slot, lane->h_client,
						    lane->h_channel, n, ret);
			} else {
				scan_left = left;
				scan_ok = true;
				if (append_tail && left) {
					append_tail = false;
					if (!lane->tail_deferred) {
						WRITE_ONCE(lane->tail_deferred,
							   true);
						lane->tail_deferred_since =
							jiffies;
					}
					if (lane->tail_defer_log <
					    GSP_VERBATIM_DBG1_CAP) {
						lane->tail_defer_log++;
						pr_info("vgsp-verbatim: TAIL-DEFER slot=%u hc=0x%x hChan=0x%x n=%u left=%u guest=%u->%u (open method run; flush tail withheld until the guest commits the continuation)\n",
							lane->slot,
							lane->h_client,
							lane->h_channel, n,
							left, lane->guest_get,
							chunk_end);
					}
				}
				lane->pb_run_left = left;
			}
		}

		/*
		 * PERF/TAIL-SCAN: decide here whether to emit the tail-scan
		 * log, and emit the pr_info lines AFTER gsp_phys_hw_ring_submit
		 * so synchronous console flushes never delay the GPU doorbell
		 * or inflate prep_us. Routine closed-boundary batches cap at
		 * GSP_VERBATIM_DBG1_CAP unless debug >= 2; open/error/watchdog
		 * batches always log.
		 */
		if (tail_decided) {
			tail_seq_now = lane->tail_seq + 1u;
			if (!tail_seq_now)
				tail_seq_now = 1u;
			want_tail_log =
				lane->tail_scan_log < GSP_VERBATIM_DBG1_CAP ||
				!append_tail || scan_left || scan_err ||
				READ_ONCE(gsp_phys_verbatim_debug) >= 2u;
			if (want_tail_log && !scan_ok) {
				u32 dleft = lane->pb_run_left;

				scan_err = verbatim_pb_run_scan(lane,
						lane->batch_buf, n, &dleft);
				if (!scan_err) {
					scan_left = dleft;
					scan_ok = true;
				}
			}
		}
		if (append_tail) {
			if (lane->tail_deferred &&
			    lane->tail_defer_log < GSP_VERBATIM_DBG1_CAP) {
				lane->tail_defer_log++;
				pr_info("vgsp-verbatim: TAIL-DEFER-CLEAR slot=%u hc=0x%x hChan=0x%x guest=%u->%u (method run closed; flush tail appended)\n",
					lane->slot, lane->h_client,
					lane->h_channel, lane->guest_get,
					chunk_end);
			}
			lane->pb_run_left = 0;
			lane->pb_run_unknown = false;
			WRITE_ONCE(lane->tail_deferred, false);
			seq = ++lane->tail_seq;
			if (!seq)
				seq = ++lane->tail_seq;
		}

		/*
		 * M1 witness: hash the source/destination pages of a virtual
		 * BL->PITCH copy before the batch reaches the engine. The
		 * completion edge hashes them again; together they name which
		 * operand the hardware read or wrote incorrectly.
		 */
		if (lane->is_ce && append_tail) {
			struct gsp_verb_witness_ent went[8];
			u32 wn = 0, wi;

			for (wi = 0; wi < n && wn < ARRAY_SIZE(went); wi++) {
				u32 e0 = lane->batch_buf[wi].e0;
				u32 e1 = lane->batch_buf[wi].e1;
				u32 len_dw = (e1 >> 10) & 0x1fffffu;

				if (!len_dw)
					continue;
				went[wn].va = ((u64)(e1 & 0xffu) << 32) |
					      (u64)(e0 & ~3u);
				went[wn].len = len_dw * 4u;
				wn++;
			}
			if (wn)
				gsp_sema_service_verbatim_ce_witness(vgpu,
					lane->h_channel, lane->slot, 0u,
					went, wn);
		}

		/*
		 * M1 CE coverage: name the most recent decoded copy in this
		 * batch and whether its src/dst 2 MiB windows are installed
		 * in the shared host VAS mirror.  A missing window is the
		 * silent-zero signature of ALLOW_ZERO_ADDRESS.
		 */
		if (lane->is_ce && append_tail &&
		    READ_ONCE(gsp_phys_verb_full_mirror) &&
		    lane->ce_cov_log < GSP_VERBATIM_CE_COV_CAP) {
			u64 cov_src = 0, cov_dst = 0;
			u32 cov_bytes = 0, cov_dma = 0;
			bool cov_have = false;

			for (i = 0; i < n; i++) {
				if (verbatim_ce_decode_entry(lane,
						&lane->batch_buf[i],
						&cov_src, &cov_dst,
						&cov_bytes, &cov_dma))
					cov_have = true;
			}
			if (cov_have)
				verbatim_ce_coverage_locked(lane, cov_src,
							    cov_dst,
							    cov_bytes,
							    cov_dma);
		}

		{
			struct gsp_phys_gp_entry *wddm_stripped = NULL;
			struct gsp_phys_gp_entry *patched = NULL;
			const struct gsp_phys_gp_entry *submit_ents = lane->batch_buf;
			u32 submit_n = n;
			u32 max_out = (lane->hw.gp_fifo_entries > 4u) ?
				      (lane->hw.gp_fifo_entries -
				       (append_tail ? 2u : 1u)) : n;
			u32 free_lim = hfree > (append_tail ? 1u : 0u) ?
				       (hfree - (append_tail ? 1u : 0u)) : 0u;

			if (max_out > free_lim)
				max_out = free_lim;

			wddm_stripped = verbatim_strip_wddm_sw_methods(
				lane, submit_ents, submit_n, max_out,
				&submit_n);
			if (wddm_stripped)
				submit_ents = wddm_stripped;

			patched = verbatim_patch_2d_zeta_clear(lane,
							       submit_ents,
							       submit_n, max_out,
							       &submit_n);
			if (patched)
				submit_ents = patched;

			perf_first_ns = ktime_get_ns();
			if (submit_n == 0 && !append_tail)
				ret = 0;
#ifdef CONFIG_VFIO_VGSP_EXP_KV_ISOLATION
			else if (lane->vas && lane->vas->kv && !kv_allow_submit(lane))
				ret = -EACCES;
#endif
			else {
				ret = gsp_phys_hw_ring_submit(&lane->hw,
							      submit_ents,
							      submit_n,
							      &lane->host_put,
							      seq, append_tail);
#ifdef CONFIG_VFIO_VGSP_EXP_KV_ISOLATION
				if (lane->vas && lane->vas->kv) {
					if (ret || lane->vas->kv->submissions == U32_MAX)
						WRITE_ONCE(lane->vas->kv->invalid, true);
					else
						lane->vas->kv->submissions++;
				}
#endif
			}
			perf_last_ns = ktime_get_ns();
			kvfree(patched);
			kvfree(wddm_stripped);
		}
		if (ret) {
			lane->ce_cov_pending = false;
			pr_warn_ratelimited("vgsp-verbatim: ring_submit failed slot=%u ret=%d\n",
					    lane->slot, ret);
			mutex_unlock(&verbatim_lock);
			goto post_unlock;
		}

		if (!lane->guest_userd_latched && lane->ring_shadow)
			verbatim_ring_shadow_record_locked(lane,
				lane->burst_cursor, n_orig, n);
		lane->entries_submitted += n;
		lane->perf_start_ns = perf_start_ns;
		lane->perf_first_write_ns = perf_first_ns;
		lane->perf_last_write_ns = perf_last_ns;
		lane->perf_n = n;
		lane->perf_tail = append_tail ? 1u : 0u;
		lane->perf_guest_start = append_tail ? lane->guest_get :
					 ((chunk_end + entries - n_orig) %
					  entries);
		lane->perf_host_put = lane->host_put;
		active_work = true;
		WRITE_ONCE(lane->last_activity_ns, perf_last_ns);
		if (!lane->inflight)
			lane->last_mid_irq_ns = perf_last_ns;
		if (append_tail) {
			WRITE_ONCE(lane->burst_active, false);
			lane->guest_submitted = chunk_end;
			if (use_pipe) {
				struct gsp_verbatim_pipe_ent *pe =
					&lane->pipe_q[lane->pipe_tail];

				pe->seq = seq;
				pe->guest_end = chunk_end;
				pe->host_end = lane->host_put;
				lane->pipe_tail = (lane->pipe_tail + 1u) %
						  GSP_VERBATIM_PIPE_MAX;
				lane->pipe_cnt++;
				if (lane->pipe_cnt == 1u) {
					verbatim_lane_set_inflight(lane, true);
					lane->inflight_seq = seq;
					lane->inflight_guest_end = chunk_end;
					lane->inflight_since = jiffies;
					lane->inflight_since_ns = ktime_get_ns();
				}
			} else {
				verbatim_lane_set_inflight(lane, true);
				lane->inflight_seq = seq;
				lane->inflight_guest_end = chunk_end;
				lane->inflight_since = jiffies;
				lane->inflight_since_ns = ktime_get_ns();
			}
			lane->batches_submitted++;
		} else {
			lane->burst_cursor = chunk_end;
			lane->burst_since = jiffies;
		}

		if (want_tail_log) {
			u32 ndw = 0;

			if (append_tail && !scan_left && !scan_err)
				lane->tail_scan_log++;
			for (i = 0; i < n; i++)
				ndw += (lane->batch_buf[i].e1 >> 10) &
					0x1fffffu;
			pr_info("vgsp-verbatim: PERF-TAIL seq=%u chunk_end=%llu target_put=%llu n_ents=%u left=%u guard=%u append_tail=%u\n",
				tail_seq_now,
				(unsigned long long)chunk_end,
				(unsigned long long)lane->burst_target_put,
				n, scan_left,
				!!(READ_ONCE(gsp_phys_verbatim_tail_guard) &
				   GSP_VERBATIM_TAIL_GUARD_OPEN_METHOD),
				append_tail ? 1u : 0u);
			if (scan_ok) {
				u32 last[GSP_VERBATIM_TAIL_SCAN_DW];
				int r = verbatim_read_batch_tail(lane,
						lane->batch_buf, n, last);

				if (!r)
					pr_info("vgsp-verbatim: TAIL-SCAN seq=%u chunk_end=%llu target=%llu left=%u ndw=%u last=%08x,%08x,%08x,%08x,%08x,%08x,%08x,%08x\n",
						tail_seq_now,
						(unsigned long long)chunk_end,
						(unsigned long long)lane->burst_target_put,
						scan_left, ndw,
						last[0], last[1], last[2],
						last[3], last[4], last[5],
						last[6], last[7]);
				else
					pr_info("vgsp-verbatim: TAIL-SCAN seq=%u chunk_end=%llu target=%llu left=%u err=%d\n",
						tail_seq_now,
						(unsigned long long)chunk_end,
						(unsigned long long)lane->burst_target_put,
						scan_left, r);
			} else {
				pr_info("vgsp-verbatim: TAIL-SCAN seq=%u chunk_end=%llu target=%llu left=%u err=%d\n",
					tail_seq_now,
					(unsigned long long)chunk_end,
					(unsigned long long)lane->burst_target_put,
					scan_left, scan_err);
			}
		}

		if (READ_ONCE(gsp_phys_verbatim_debug) >= 1u &&
		    lane->dbg1_log < GSP_VERBATIM_DBG1_CAP) {
			lane->dbg1_log++;
			pr_info("vgsp-verbatim: SUBMIT %s slot=%u eng=%u batch#%llu seq=%u tail=%u n=%u (rem=%u) guest=%u->%u host_put=%u\n",
				lane->is_ce ? "CE" : "GR", lane->slot,
				lane->is_ce ? lane->ce_engine_type :
					      lane->raw_engine_type,
				lane->batches_submitted, seq,
				append_tail ? 1u : 0u, n, rem,
				append_tail ? lane->guest_get :
					      ((chunk_end + entries - n_orig) %
					       entries),
				chunk_end, lane->host_put);
		}
	}
	}

	mutex_unlock(&verbatim_lock);

post_unlock:
	/*
	 * Disjoint from L1/L2: wake only the owning client's event (never
	 * shotgun-broadcasting to other clients, and never injecting host
	 * physical chid into guest OS_ERROR_LOG / global subdevice RC).
	 */
	if (do_nonstall_irq && vgpu->gsp_comm_ctx) {
		u32 vec = U32_MAX;

		if (!nonstall_is_ce) {
			vec = READ_ONCE(vgpu->nonstall_vec_gr0);
		} else {
			u32 ce_idx = (nonstall_ce_eng >= 9u) ?
				     (nonstall_ce_eng - 9u) : 0u;

			if (ce_idx < ARRAY_SIZE(vgpu->nonstall_vec_ce))
				vec = READ_ONCE(vgpu->nonstall_vec_ce[ce_idx]);
			if (vec == U32_MAX)
				vec = READ_ONCE(vgpu->nonstall_vec_ce_any);
		}
		if (vec != U32_MAX)
			gsp_emu_raise_nonstall_irq(vgpu->gsp_comm_ctx, vec);
	}
	if (do_wake_event && wake_chan)
		gsp_rm_post_channel_event_client_force_alt(vgpu, wake_client,
							   wake_chan,
							   wake_gr3d);
	if (do_drain)
		gsp_phys_status_drain_tick();

	return active_work;
}

bool gsp_phys_verbatim_tick_all(struct nv_vgpu_device *vgpu)
{
	/* Called exclusively on the single gsp-sema-svc kthread. */
	static u32 prio_clients[GSP_VERBATIM_MAX_LANES];
	static u32 prio_chans[GSP_VERBATIM_MAX_LANES];
	static u32 rest_clients[GSP_VERBATIM_MAX_LANES];
	static u32 rest_chans[GSP_VERBATIM_MAX_LANES];
	u32 i, n_prio = 0, n_rest = 0;
	bool any = false;
	bool stalled_inflight = false;

	if (!vgpu || !atomic_read(&verbatim_active_lanes))
		return false;

	/*
	 * Pass 1 prioritizes inflight, burst-active, and USERD-latched lanes
	 * so an unlatched channel can never delay completion detection of an
	 * inflight GR batch inside the 5 ms fast-poll loop. Pass 2 ticks
	 * remaining PROMOTED or unlatched READY lanes while no lane is
	 * inflight, OR once an inflight lane has waited >= 20 ms (breaking
	 * cross-queue Vulkan semaphore waits on a newly-promoted/unlatched
	 * sibling compute or transfer lane without slowing normal <10 ms
	 * GL frames).
	 */
	mutex_lock(&verbatim_lock);
	for (i = 0; i < GSP_VERBATIM_MAX_LANES; i++) {
		const struct gsp_verbatim_lane *l = &verbatim_lanes[i];

		if ((l->state != VERBATIM_LANE_READY &&
		     l->state != VERBATIM_LANE_PROMOTED) ||
		    l->vgpu != vgpu || !l->h_channel)
			continue;
		if (l->state == VERBATIM_LANE_READY &&
		    (l->inflight || l->burst_active || l->guest_userd_latched)) {
			prio_clients[n_prio] = l->h_client;
			prio_chans[n_prio] = l->h_channel;
			n_prio++;
			if (l->inflight &&
			    time_after(jiffies,
				       l->inflight_since + msecs_to_jiffies(20)))
				stalled_inflight = true;
		} else {
			rest_clients[n_rest] = l->h_client;
			rest_chans[n_rest] = l->h_channel;
			n_rest++;
		}
	}
	mutex_unlock(&verbatim_lock);

	for (i = 0; i < n_prio; i++) {
		if (gsp_phys_verbatim_tick(vgpu, prio_clients[i],
					   prio_chans[i]))
			any = true;
	}

	if (n_rest && (!gsp_phys_verbatim_has_inflight(vgpu) ||
		       stalled_inflight)) {
		for (i = 0; i < n_rest; i++) {
			if (!stalled_inflight &&
			    gsp_phys_verbatim_has_inflight(vgpu))
				break;
			if (gsp_phys_verbatim_tick(vgpu, rest_clients[i],
						   rest_chans[i]))
				any = true;
		}
	}
	return any;
}

/*
 * ============================================================
 * Dedicated Low-Latency Verbatim Polling Kthread
 * ============================================================
 */

static int verbatim_kthread_fn(void *data)
{
	struct nv_vgpu_device *vgpus[32];
	u64 spin_until_ns = 0;
	u32 rr_start = 0;

	(void)data;
	pr_info("vgsp-verbatim: dedicated polling kthread started\n");

	while (!atomic_read(&verbatim_kthread_stop) && !kthread_should_stop()) {
		u32 i, g, n_vgpus = 0;
		bool pumped = false, any_inflight = false, any_busy = false;
		s64 last_pokes;

		if (!atomic_read(&verbatim_active_lanes)) {
			wait_event_interruptible_timeout(
				verbatim_wq,
				atomic_read(&verbatim_kthread_stop) ||
				kthread_should_stop() ||
				atomic_read(&verbatim_active_lanes) > 0,
				msecs_to_jiffies(20));
			spin_until_ns = 0;
			continue;
		}

		last_pokes = atomic64_read(&verbatim_doorbell_pokes);

		down_read(&verbatim_vgpu_rwsem);
		mutex_lock(&verbatim_lock);
		for (i = 0; i < GSP_VERBATIM_MAX_LANES; i++) {
			struct nv_vgpu_device *v = verbatim_lanes[i].vgpu;
			bool dup = false;

			if ((verbatim_lanes[i].state != VERBATIM_LANE_READY &&
			     verbatim_lanes[i].state != VERBATIM_LANE_PROMOTED) ||
			    !v || atomic_read(&v->vfio_closing) ||
			    atomic_read(&v->vfio_dev_open_count) <= 0)
				continue;
			for (g = 0; g < n_vgpus; g++) {
				if (vgpus[g] == v) {
					dup = true;
					break;
				}
			}
			if (!dup && n_vgpus < ARRAY_SIZE(vgpus))
				vgpus[n_vgpus++] = v;
		}
		mutex_unlock(&verbatim_lock);

		for (g = 0; g < n_vgpus; g++) {
			struct nv_vgpu_device *v = vgpus[(rr_start + g) % n_vgpus];

			if (gsp_phys_verbatim_tick_all(v))
				pumped = true;
			if (gsp_phys_verbatim_has_inflight(v))
				any_inflight = true;
			if (gsp_phys_verbatim_busy_ms(v, 50u))
				any_busy = true;
		}
		if (n_vgpus > 1u)
			rr_start++;
		up_read(&verbatim_vgpu_rwsem);

		if (pumped) {
			spin_until_ns = ktime_get_ns() + 100000ULL;
			cond_resched();
			continue;
		}

		if (any_inflight) {
			if (ktime_get_ns() < spin_until_ns)
				cpu_relax();
			else if (any_busy)
				usleep_range(25, 50);
			else
				usleep_range(400, 700);
			continue;
		}

		if (any_busy) {
			if (atomic64_read(&verbatim_doorbell_pokes) != last_pokes) {
				spin_until_ns = ktime_get_ns() + 100000ULL;
				continue;
			}
			if (ktime_get_ns() < spin_until_ns) {
				cpu_relax();
				continue;
			}
			usleep_range(40, 80);
			continue;
		}

		wait_event_interruptible_timeout(
			verbatim_wq,
			atomic_read(&verbatim_kthread_stop) ||
			kthread_should_stop() ||
			atomic64_read(&verbatim_doorbell_pokes) != last_pokes,
			msecs_to_jiffies(20));
		if (atomic64_read(&verbatim_doorbell_pokes) != last_pokes)
			spin_until_ns = ktime_get_ns() + 100000ULL;
		else
			spin_until_ns = 0;
	}

	pr_info("vgsp-verbatim: dedicated polling kthread stopped\n");
	return 0;
}

static void verbatim_thread_ensure(void)
{
	struct task_struct *t;

	if (!READ_ONCE(gsp_phys_verbatim_thread))
		return;
	if (atomic_read(&verbatim_kthread_live)) {
		wake_up_interruptible(&verbatim_wq);
		return;
	}

	mutex_lock(&verbatim_thread_lock);
	if (!verbatim_kthread && READ_ONCE(gsp_phys_verbatim_thread)) {
		atomic_set(&verbatim_kthread_stop, 0);
		t = kthread_run(verbatim_kthread_fn, NULL, "gsp-verbatim");
		if (IS_ERR(t)) {
			pr_warn("vgsp-verbatim: failed to start kthread (%ld); falling back to gsp-sema-svc\n",
				PTR_ERR(t));
		} else {
			verbatim_kthread = t;
			atomic_set(&verbatim_kthread_live, 1);
			wake_up_interruptible(&verbatim_wq);
		}
	}
	mutex_unlock(&verbatim_thread_lock);
}

static void verbatim_thread_stop(void)
{
	struct task_struct *t = NULL;

	mutex_lock(&verbatim_thread_lock);
	if (verbatim_kthread) {
		t = verbatim_kthread;
		verbatim_kthread = NULL;
		atomic_set(&verbatim_kthread_live, 0);
		atomic_set(&verbatim_kthread_stop, 1);
	}
	mutex_unlock(&verbatim_thread_lock);

	if (t) {
		wake_up_interruptible(&verbatim_wq);
		kthread_stop(t);
	}
}

/*
 * ============================================================
 * Teardown & Quiesce (Mdev Close / Physical Release)
 * ============================================================
 */

/*
 * VFIO dma_unmap callback (called by iommufd when QEMU unmaps a guest IOVA
 * range, e.g. via virtio-iommu on GB10B). Immediately replace any mirrored
 * host PTEs backing [iova, iova + length) with Blackwell sparse PTEs, flush
 * the physical GPU TLB, and release our vfio_pin_pages() + SMMU DMA mappings
 * so iommufd's iopt_unmap_iova_range() completes cleanly without leaking
 * pinned areas or causing subsequent -EEXIST map failures.
 */
void gsp_phys_verbatim_dma_unmap(struct nv_vgpu_device *vgpu, u64 iova,
				 u64 length)
{
	struct gsp_verbatim_vas *vas;
	u64 end;
	u32 data_unpinned = 0, pt_unpinned = 0, lane_unpinned = 0;
	bool check_data = true, check_pt = true, check_lane = true;

	if (!vgpu || !vgpu->is_gb10b || !length ||
	    atomic_read(&verbatim_gb10b_pinned_pages) <= 0)
		return;

	end = (iova + length < iova) ? ~0ULL : (iova + length);

	/*
	 * Fast O(1) rejection for the 99% case where QEMU unmaps a guest DMA
	 * range that verbatim never pinned (e.g. guest RM RPC buffers or pages
	 * already unpinned on VAS teardown), avoiding verbatim_lock contention
	 * and O(windows) scans on every 4K/64K dma_unmap. Keep PT-page pins
	 * segregated under GSP_VERBATIM_AP_PT and lane USERD/GPFIFO pins under
	 * GSP_VERBATIM_AP_LANE so freeing a 4 KiB page never scans 50k windows.
	 */
	if (end - iova <= (2ULL << 20)) {
		check_data = verbatim_page_own_range_any_ap(
			vgpu, iova, end, GSP_VERBATIM_AP_SYS);
		check_pt = verbatim_page_own_range_any_ap(
			vgpu, iova, end, GSP_VERBATIM_AP_PT);
		check_lane = verbatim_page_own_range_any_ap(
			vgpu, iova, end, GSP_VERBATIM_AP_LANE);
		if (!check_data && !check_pt && !check_lane)
			return;
	}

	mutex_lock(&verbatim_lock);
	if (check_lane) {
		u32 li;

		for (li = 0; li < GSP_VERBATIM_MAX_LANES; li++) {
			struct gsp_verbatim_lane *l = &verbatim_lanes[li];

			if (l->state == VERBATIM_LANE_FREE || l->vgpu != vgpu)
				continue;
			lane_unpinned += verbatim_lane_unpin_range_locked(
				l, iova, end);
		}
	}
	if (!check_data && !check_pt) {
		mutex_unlock(&verbatim_lock);
		return;
	}
	list_for_each_entry(vas, &verbatim_vas_list, list) {
		struct gsp_verbatim_unpin_vec unpins = {};
		struct gsp_verbatim_win *w;
		u32 bkt, s;
		bool vas_dirty = false;

		if (vas->vgpu != vgpu)
			continue;

		mutex_lock(&vas->mirror_lock);
		if (check_pt) {
			u32 ptu = verbatim_pt_cache_unmap_locked(vas, iova, end);

			if (ptu)
				verbatim_pd0_snap_inval_all_locked(vas);
			pt_unpinned += ptu;
		}
		if (!check_data) {
			mutex_unlock(&vas->mirror_lock);
			continue;
		}
		hash_for_each(vas->win_ht, bkt, w, node) {
			bool win_dirty = false;

			if (!w->pinned_pa_max || end <= w->pinned_pa_min ||
			    iova >= w->pinned_pa_max)
				continue;
#ifdef CONFIG_VFIO_VGSP_EXP_KV_ISOLATION
			if (vas->kv)
				kv_dma_unmap_locked(vas, w, iova, end);
#endif

			if (w->gb10b_huge) {
				u32 hits = 0, live = 0;

				for (s = 0; s < 512u; s++) {
					if (!w->pinned[s])
						continue;
					live++;
					if (w->pinned_pa[s] >= iova &&
					    w->pinned_pa[s] < end)
						hits++;
				}
				if (hits) {
					u32 unp = 0;

					if (hits < live &&
					    !verbatim_gb10b_split_huge_win_locked(
						    vas, w, iova, end, &unp)) {
						data_unpinned += unp;
						vas->last_sync_ns = 0;
					} else {
						data_unpinned +=
							verbatim_gb10b_demote_huge_win_locked(
								vas, w, true);
						vas->last_sync_ns = 0;
					}
				}
				continue;
			}

			if (w->gb10b_batch_pinned) {
				bool hit = false;

				for (s = 0; s < 512u; s++) {
					if (!w->pinned[s] ||
					    w->pinned_pa[s] < iova ||
					    w->pinned_pa[s] >= end)
						continue;
					w->host_pte[s] = cpu_to_le64(0x8ULL);
					hit = true;
				}
				if (hit) {
					verbatim_pd0_snap_inval_locked(
						vas, w->pde_index >> 8);
					if (w->installed && w->pt.va)
						memcpy(w->pt.va, w->host_pte,
						       sizeof(w->host_pte));
					dma_wmb();
					if (vas->hw_vas.active &&
					    vas->hw_vas.h_vas)
						gsp_phys_hw_tlb_invalidate(
							vas->hw_vas.h_vas);
					data_unpinned +=
						verbatim_gb10b_unmap_4k_batch_pinned(
							vgpu, w, iova, end);
					w->fast_shape = 0u;
					w->pte_hash = 0;
					vas->last_sync_ns = 0;
				}
				continue;
			}

			for (s = 0; s < 512u; s++) {
				if (!w->pinned[s])
					continue;
				if (w->pinned_pa[s] < iova ||
				    w->pinned_pa[s] >= end)
					continue;
				verbatim_unpin_push(vas, &unpins,
						    w->pinned[s],
						    w->pinned_dma[s],
						    w->pinned_pa[s],
						    w->pinned_ap[s]);
				w->pinned[s] = NULL;
				w->pinned_dma[s] = 0;
				w->pinned_pa[s] = 0;
				w->pinned_ap[s] = 0;
				w->guest_pte[s] = 0;
				w->host_pte[s] = cpu_to_le64(0x8ULL);
				win_dirty = true;
			}
			if (win_dirty) {
				verbatim_pd0_snap_inval_locked(vas,
							       w->pde_index >> 8);
				if (w->installed && w->pt.va)
					memcpy(w->pt.va, w->host_pte,
					       sizeof(w->host_pte));
				w->fast_shape = 0u;
				w->pte_hash = 0;
				vas_dirty = true;
			}
		}
		if (vas_dirty) {
			dma_wmb();
			if (vas->hw_vas.active && vas->hw_vas.h_vas)
				gsp_phys_hw_tlb_invalidate(vas->hw_vas.h_vas);
			vas->last_sync_ns = 0;
			data_unpinned += unpins.n;
			verbatim_unpin_flush(vgpu, &unpins);
		}
		verbatim_unpin_free(&unpins);
		mutex_unlock(&vas->mirror_lock);
	}
	mutex_unlock(&verbatim_lock);

	if (data_unpinned) {
		gsp_phys_verbatim_note_pte_dirty();
		pr_info_ratelimited("vgsp-verbatim: dma_unmap iova=0x%llx len=0x%llx unpinned=%u (pt=%u)\n",
				    iova, length, data_unpinned, pt_unpinned);
	}
}

void gsp_phys_verbatim_vgpu_cleanup(struct nv_vgpu_device *vgpu)
{
	struct gsp_verbatim_vas *vas, *vtmp;
	u32 i;

	if (!vgpu)
		return;
	if (!atomic_read(&verbatim_state_refs) &&
	    !READ_ONCE(vgpu->gddr6_blk) && !READ_ONCE(vgpu->gddr6_slice_valid))
		return;

	down_write(&verbatim_vgpu_rwsem);
	mutex_lock(&verbatim_lock);
	for (i = 0; i < GSP_VERBATIM_MAX_CANDS; i++) {
		if (verbatim_cands[i].used && verbatim_cands[i].vgpu == vgpu) {
			verbatim_cand_exempt_clear(i);
			memset(&verbatim_cands[i], 0, sizeof(verbatim_cands[i]));
			atomic_dec(&verbatim_state_refs);
		}
	}
	for (i = 0; i < GSP_VERBATIM_MAX_LANES; i++) {
		if (verbatim_lanes[i].state != VERBATIM_LANE_FREE &&
		    verbatim_lanes[i].vgpu == vgpu)
			verbatim_lane_teardown_locked(&verbatim_lanes[i]);
	}
	list_for_each_entry_safe(vas, vtmp, &verbatim_vas_list, list) {
		if (vas->vgpu != vgpu)
			continue;
		vas->dead = true;
		list_del_init(&vas->list);
		verbatim_vas_count--;
		mutex_lock(&vas->mirror_lock);
		verbatim_vas_mirror_teardown_locked(vas);
		mutex_unlock(&vas->mirror_lock);
		kref_put(&vas->ref, verbatim_vas_release);
	}
	for (i = 0; i < GSP_VERBATIM_MAX_VAS_ALIASES; i++) {
		if (verbatim_vas_aliases[i].vgpu == vgpu)
			memset(&verbatim_vas_aliases[i], 0,
			       sizeof(verbatim_vas_aliases[i]));
	}
	/* Release ONLY this tenant's GDDR6 slice (with CE zero-scrub) & tables. */
	mutex_lock(&verbatim_gddr6_lock);
	verbatim_gddr6_vgpu_release_l2b(vgpu);
	mutex_unlock(&verbatim_gddr6_lock);
	mutex_unlock(&verbatim_lock);
	up_write(&verbatim_vgpu_rwsem);

	verbatim_page_own_purge_vgpu(vgpu);
}

void gsp_phys_verbatim_quiesce_all(void)
{
	struct gsp_verbatim_vas *vas, *vtmp;
	struct nv_vgpu_device *seen[32];
	u32 i, j, n_seen = 0;

	verbatim_thread_stop();

	if (!atomic_read(&verbatim_state_refs))
		return;

	mutex_lock(&verbatim_lock);
	for (i = 0; i < GSP_VERBATIM_MAX_CANDS; i++) {
		if (verbatim_cands[i].used) {
			verbatim_cand_exempt_clear(i);
			memset(&verbatim_cands[i], 0, sizeof(verbatim_cands[i]));
			atomic_dec(&verbatim_state_refs);
		}
	}
	for (i = 0; i < GSP_VERBATIM_MAX_LANES; i++) {
		if (verbatim_lanes[i].state != VERBATIM_LANE_FREE) {
			struct nv_vgpu_device *v = verbatim_lanes[i].vgpu;
			bool dup = false;

			for (j = 0; j < n_seen; j++) {
				if (seen[j] == v) {
					dup = true;
					break;
				}
			}
			if (v && !dup && n_seen < ARRAY_SIZE(seen))
				seen[n_seen++] = v;
			verbatim_lane_teardown_locked(&verbatim_lanes[i]);
		}
	}
	list_for_each_entry_safe(vas, vtmp, &verbatim_vas_list, list) {
		struct nv_vgpu_device *v = vas->vgpu;
		bool dup = false;

		for (j = 0; j < n_seen; j++) {
			if (seen[j] == v) {
				dup = true;
				break;
			}
		}
		if (v && !dup && n_seen < ARRAY_SIZE(seen))
			seen[n_seen++] = v;
		vas->dead = true;
		list_del_init(&vas->list);
		verbatim_vas_count--;
		mutex_lock(&vas->mirror_lock);
		verbatim_vas_mirror_teardown_locked(vas);
		mutex_unlock(&vas->mirror_lock);
		kref_put(&vas->ref, verbatim_vas_release);
	}
	memset(verbatim_vas_aliases, 0, sizeof(verbatim_vas_aliases));
	verbatim_vas_alias_cursor = 0;
	mutex_lock(&verbatim_gddr6_lock);
	for (j = 0; j < n_seen; j++)
		verbatim_gddr6_vgpu_release_l2b(seen[j]);
	mutex_unlock(&verbatim_gddr6_lock);
	mutex_unlock(&verbatim_lock);

	verbatim_page_own_purge_vgpu(NULL);
}
