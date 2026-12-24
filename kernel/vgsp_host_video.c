// SPDX-License-Identifier: GPL-2.0
/*
 * vgsp_host_video.c - Experimental bare-metal host video output on vgsp.ko
 *
 * Dual-gated (CONFIG_VFIO_VGSP_EXP_HOST_VIDEO + vgsp_exp_host_video=1):
 * exposes a virtual vGSP PCI device (dedicated software PCI domain, e.g.
 * 8000:00:00.0) so an unmodified stock host nvidia.ko + nvidia-modeset.ko +
 * nvidia-drm.ko stack can bind on bare metal while vgsp.ko owns the physical
 * GPU and simultaneously serves KVM/VFIO guest VMs.
 *
 * Key architecture:
 *   1. Software PCI host bridge (mainline drivers/pci/controller/vmd.c style)
 *      with parent = &phys_pdev->dev, software MSI IRQ domain
 *      (pci_msi_create_irq_domain + irq_work -> generic_handle_irq), an
 *      unclaimed 16 MiB PCI MMIO aperture for BAR0, and non-overlapping child
 *      slices of the real physical GPU's BAR1 and BAR3.
 *   2. Hybrid 4-KiB vmap_pfn() BAR0 mapping + atomic O(1) kretprobe/kprobe
 *      redirector on ioremap/iounmap:
 *        - [0x610000, 0x700000) (NV_PDISP + NV_UDISP): mapped directly to
 *          real physical GPU BAR0 for zero-trap native HDMI/DP/eDP output.
 *        - All other BAR0 pages: mapped to the host client's isolated
 *          bar0_shadow RAM so stock nvidia.ko can never disturb physical
 *          GSP-RM, SEC2, PMC, PFB/WPR2, or guest VMs.
 *        - On x86_64 with CONFIG_MMIOTRACE, register_kmmio_probe() traps the
 *          5 active control windows (GSP, SEC2, VF INTR/MMU, UFLUSH, USERMODE)
 *          for exact read-refresh and immediate write/trigger wakeup.
 *   3. Direct host physical RAM accessor (vgsp_host_mem_rw) bypassing VFIO.
 *   4. Physical display GSP-RM RPC forwarder translating host display allocs
 *      and controls (NV0073, NVC570/C670/C970, NVC57D/E, NV2080_CTRL_CMD_DISP)
 *      to the real physical GSP-RM with per-client handle mapping and strict
 *      host-VRAM bounds checking.
 */

#define pr_fmt(fmt) "vgsp-host-video: " fmt

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <linux/mm.h>
#include <linux/highmem.h>
#include <linux/pci.h>
#include <linux/ioport.h>
#include <linux/io.h>
#include <linux/irq.h>
#include <linux/irqdomain.h>
#include <linux/msi.h>
#ifdef VGSP_HAVE_MSI_PARENT_LIB
#include <linux/irqchip/irq-msi-lib.h>
#endif
#include <linux/irq_work.h>
#include <linux/kprobes.h>
#include <linux/spinlock.h>
#include <linux/mutex.h>
#include <linux/debugfs.h>
#include <linux/seq_file.h>
#include <linux/ktime.h>
#include <linux/dma-map-ops.h>
#include <linux/iommu.h>
#include <linux/smp.h>
#include <linux/bitops.h>
#include <linux/jiffies.h>
#include <linux/workqueue.h>

#ifdef CONFIG_X86
#include <asm/pci.h>
#include <asm/ptrace.h>
#include <asm/pgtable.h>
#include <asm/tlbflush.h>
#elif defined(CONFIG_ARM64)
#include <linux/pci-ecam.h>
#endif

static inline u16 vgsp_get_le16(const u8 *p)
{
	__le16 v;

	memcpy(&v, p, sizeof(v));
	return le16_to_cpu(v);
}

static inline u32 vgsp_get_le32(const u8 *p)
{
	__le32 v;

	memcpy(&v, p, sizeof(v));
	return le32_to_cpu(v);
}

static inline u64 vgsp_get_le64(const u8 *p)
{
	__le64 v;

	memcpy(&v, p, sizeof(v));
	return le64_to_cpu(v);
}

static inline void vgsp_put_le16(u16 val, u8 *p)
{
	__le16 v = cpu_to_le16(val);

	memcpy(p, &v, sizeof(v));
}

static inline void vgsp_put_le32(u32 val, u8 *p)
{
	__le32 v = cpu_to_le32(val);

	memcpy(p, &v, sizeof(v));
}

static inline void vgsp_put_le64(u64 val, u8 *p)
{
	__le64 v = cpu_to_le64(val);

	memcpy(p, &v, sizeof(v));
}

#include "nvidia-vgpu-vfio.h"
#include "bar_emulation.h"
#include "gsp_emulation.h"
#include "gsp_rm_emulation.h"
#include "gsp_rm_tu104.h"
#include "gsp_sema_service.h"
#include "gsp_phys_gpu.h"
#include "gsp_phys_booter.h"
#include "gsp_phys_verbatim.h"
#include "vgsp_host_video.h"

/* Runtime opt-in gates (off by default at module load; built-in by default). */
static bool vgsp_host_video_param;
module_param_named(vgsp_host_video, vgsp_host_video_param, bool, 0444);
MODULE_PARM_DESC(vgsp_host_video,
		 "Expose a host virtual vGSP PCI device for stock nvidia.ko video/CUDA/GL/VK output (default 0, runtime opt-in)");

static bool vgsp_exp_host_video_param;
module_param_named(vgsp_exp_host_video, vgsp_exp_host_video_param, bool, 0444);
MODULE_PARM_DESC(vgsp_exp_host_video,
		 "Deprecated compatibility alias for vgsp_host_video (default 0)");

static unsigned int vgsp_host_vram_mb = 2048;
module_param(vgsp_host_vram_mb, uint, 0444);
MODULE_PARM_DESC(vgsp_host_vram_mb,
		 "Host vGSP VRAM partition size in MiB (default 2048)");

static unsigned int vgsp_exp_host_vram_mb;
module_param(vgsp_exp_host_vram_mb, uint, 0444);
MODULE_PARM_DESC(vgsp_exp_host_vram_mb,
		 "Deprecated compatibility alias for vgsp_host_vram_mb (0 = use vgsp_host_vram_mb)");

static bool vgsp_host_disp_passthrough = true;
module_param(vgsp_host_disp_passthrough, bool, 0444);
MODULE_PARM_DESC(vgsp_host_disp_passthrough,
		 "Pass physical NV_PDISP/NV_UDISP and display GSP-RM RPCs through to host nvidia.ko (default 1)");

static bool vgsp_exp_host_disp_passthrough = true;
module_param(vgsp_exp_host_disp_passthrough, bool, 0444);
MODULE_PARM_DESC(vgsp_exp_host_disp_passthrough,
		 "Deprecated compatibility alias for vgsp_host_disp_passthrough (default 1)");

static inline bool vgsp_host_disp_pt_active(void)
{
	return vgsp_host_disp_passthrough && vgsp_exp_host_disp_passthrough;
}

static inline unsigned int vgsp_host_vram_mb_effective(void)
{
	return vgsp_exp_host_vram_mb ? vgsp_exp_host_vram_mb :
				       vgsp_host_vram_mb;
}

/* BAR0 display engine direct-passthrough window: NV_PDISP + NV_UDISP. */
#define VGSP_HOST_PDISP_BASE		0x610000U
#define VGSP_HOST_PDISP_END		0x700000U
#define VGSP_HOST_BAR0_DEFAULT_SIZE	0x01000000U	/* 16 MiB (64 MiB on GB10B) */

/* Virtual PCI domain base (avoid collisions with ACPI domains 0..0x7fff). */
#define VGSP_HOST_PCI_DOMAIN_BASE	0x8000

/* Active ioremap redirect tracking table (fixed atomic-safe slots). */
#define VGSP_HOST_MAX_IOREMAPS		64

/* Per-client display handle translation table (host handle <-> phys GSP handle). */
#define VGSP_HOST_DISP_MAX_HANDLES	64
#define VGSP_HOST_DISP_MAX_CHANS	16
#define VGSP_HOST_MAX_SCANOUT_BUFS	32
#define VGSP_HOST_SCANOUT_STRIPE_SHIFT	18U	/* 256 KiB per stripe */
#define VGSP_HOST_SCANOUT_STRIPE_SIZE	(1U << VGSP_HOST_SCANOUT_STRIPE_SHIFT)
#define VGSP_HOST_SCANOUT_MAX_STRIPES	256U	/* up to 64 MiB per surface */

struct vgsp_host_scanout_buf {
	bool valid;
	bool inited;
	u16 unchanged_streak;
	u64 base;
	u64 size;
	u32 n_stripes;
	u64 *stripe_hash;
};

/* BAR0 NV_UDISP channel control offsets (DISP v04.00..v05.xx). */
#define VGSP_HOST_UDISP_CORE_BASE	0x680000U
#define VGSP_HOST_UDISP_WIN_BASE	0x690000U
#define VGSP_HOST_UDISP_REG_GET		0x004U

/* NV_UDISP DMA method offsets (core C57D / window C57E). */
#define VGSP_HOST_DISP_M_UPDATE		0x200U
#define VGSP_HOST_DISP_M_CORE_DMA	0x208U
#define VGSP_HOST_DISP_M_CORE_CTRL	0x20cU
#define VGSP_HOST_DISP_M_WIN_DMA	0x21cU
#define VGSP_HOST_DISP_M_WIN_CTRL	0x220U

/* NV_PDISP RM interrupt status/enable/clear registers (DISP v03.00..v04.01). */
#define VGSP_HOST_PDISP_EVT_HEAD_BASE	0x611800U
#define VGSP_HOST_PDISP_EVT_HEAD_END	0x611820U
#define VGSP_HOST_PDISP_EVT_AWAKEN_WIN	0x611858U
#define VGSP_HOST_PDISP_EVT_AWAKEN_OTH	0x61185cU
#define VGSP_HOST_PDISP_STAT_HEAD_BASE	0x611c00U
#define VGSP_HOST_PDISP_STAT_CTRL_DISP	0x611c30U
#define VGSP_HOST_PDISP_EN_HEAD_BASE	0x611d80U
#define VGSP_HOST_PDISP_EN_HEAD_END	0x611da0U
#define VGSP_HOST_PDISP_INTR_DISPATCH	0x611ec0U
#define VGSP_HOST_PDISP_HEAD_INTR_MASK	0x00000066U /* LAST_DATA|VBLANK|RG_LINE_A/B */
#define VGSP_HOST_PDISP_CTRL_INTR_MASK	0x00000300U /* AWAKEN|WIN_SEM */
#define VGSP_HOST_DISP_INTR_VECTOR	154U	/* MC_ENGINE_IDX_DISP stall (TU104) */

/* NV_PDISP active window status & armed Context-DMA base/limit registers. */
#define VGSP_HOST_PDISP_CHNSTATUS_WIN	0x610664U
#define VGSP_HOST_UDISP_WIN_ARMED_BASE	0x674200U
#define VGSP_HOST_UDISP_WIN_ARMED_STRIDE 0x400U
#define VGSP_HOST_UDISP_WIN_ARMED_FB0	0x040U
#define VGSP_HOST_UDISP_WIN_ARMED_LIM0	0x060U

struct vgsp_host_disp_chan {
	bool valid;
	bool is_core;
	u32 gen;
	u32 hclass;
	u32 instance;
	u32 host_client;
	u32 host_handle;
	u32 ctl_off;
	u64 pb_pa;
	u32 pb_addr_space;
	u32 pb_limit;
	u32 last_get;
	u32 notif_handle;
	u32 notif_ctrl;
	bool awaken_pending;
	bool awaken_has_pa;
	u64 awaken_pa;
	u32 awaken_target;
	unsigned long awaken_armed_jiffies;
	u64 notif_base_pa;
	bool notif_is_vidmem;
	bool notif_last_inited;
	u64 notif_poll_ns;
	u64 notif_group_pa;
	u32 notif_finished_mask;
	bool notif_group_valid;
	u64 notif_group_ns;
	bool post_retry;
	u8 post_retries;
	unsigned long post_retry_at;
};

struct vgsp_host_ioremap_slot {
	bool in_use;
	void __iomem *hybrid_vaddr;
	void __iomem *orig_vaddr;
	resource_size_t phys_addr;
	unsigned long size;
};

struct vgsp_host_disp_handle {
	bool in_use;
	bool shared_phys;
	u32 host_client;
	u32 host_parent;
	u32 host_handle;
	u32 class_id;
	u32 phys_client;
	u32 phys_parent;
	u32 phys_handle;
};

struct vgsp_host_video_dev {
	bool active;
	struct pci_dev *phys_pdev;
	struct nv_vgpu_device *vgpu;

	/* Software PCI host bridge & virtual child device. */
#ifdef CONFIG_X86
	struct pci_sysdata sysdata;
#elif defined(CONFIG_ARM64)
	struct pci_config_window cfg_win;
#endif
	int domain_nr;
	struct pci_bus *vbus;
	struct pci_dev *vpdev;
	struct resource busn_res;
	struct resource vbar0_res;
	struct resource vbar1_res;
	struct resource vbar3_res;
	bool vbar0_allocated;
	bool vbar1_valid;
	bool vbar3_valid;

	/* Virtual PCI configuration space (4 KiB PCIe). */
	spinlock_t cfg_lock;
	u8 cfg[4096];

	/* Software MSI IRQ domain & hardirq-safe injection. */
	struct irq_domain *msi_domain;
	unsigned int msi_virq;
	bool msi_enabled;
	struct irq_work irq_work;
	atomic64_t irq_injections;

	/*
	 * Split BAR0 mappings:
	 *   - bar0_shadow: host-client isolated RAM shadow (bctx->bar0_shadow),
	 *     cache-coherent with gsp_emu on both x86_64 and arm64.
	 *   - pdisp_iomap: direct real-hardware ioremap of physical BAR0
	 *     [0x610000, 0x700000) (NV_PDISP + NV_UDISP) for zero-trap
	 *     native HDMI/DP/eDP output.
	 */
	void __iomem *hybrid_bar0;
	void __iomem *pdisp_iomap;
	bool hybrid_bar0_is_vmap;
	bool hybrid_bar0_pdisp_patched;
	resource_size_t vbar0_size;
	resource_size_t phys_bar0_start;
	resource_size_t phys_bar0_len;

	/* Atomic-safe ioremap/iounmap and userspace mmap PFN redirect probes. */
	spinlock_t map_lock;
	struct vgsp_host_ioremap_slot maps[VGSP_HOST_MAX_IOREMAPS];
	struct kretprobe ioremap_rp;
	struct kprobe iounmap_kp;
	struct kprobe remap_pfn_kp;
	struct kprobe vmf_pfn_kp;
	bool probes_registered;
	bool mmap_probes_registered;
	unsigned long last_vmf_vma;
	unsigned long last_vmf_next_addr;
	atomic64_t ioremap_redirects;
	atomic64_t iounmap_restores;
	atomic64_t mmap_redirects;
	atomic64_t vmf_redirects;

	/* Optional nvidia.ko register-port kretprobes (SEC2 EMEM COT + full-BAR0 PDISP). */
	struct notifier_block mod_nb;
	bool mod_nb_registered;
	struct kretprobe nv_wr32_rp;
	struct kretprobe nv_rd32_rp;
	bool nv_reg_probes_active;
	atomic64_t reg_port_traps;

	/* Physical display GSP-RM handle translation & VRAM partition. */
	struct mutex disp_lock;
	struct vgsp_host_disp_handle disp_handles[VGSP_HOST_DISP_MAX_HANDLES];
	u32 phys_disp_common_client;
	u32 phys_disp_common_handle;
	u32 phys_disp_obj_client;
	u32 phys_disp_obj_handle;
	u32 phys_disp_obj_class;
	u32 phys_disp_sw_client;
	u32 phys_disp_sw_handle;
	u32 next_phys_handle;
	u64 host_vram_pma_base;
	u64 host_vram_size;
	bool vram_slice_allocated;
	atomic64_t disp_alloc_fwd;
	atomic64_t disp_alloc_fallback;
	atomic64_t disp_ctrl_fwd;
	atomic64_t disp_ctrl_fallback;

	/* Debugfs status directory & entry (/sys/kernel/debug/vgsp-host/state). */
	struct dentry *dbg_dir;
	struct dentry *dbg_entry;

	/* Reference tracking for gsp-sema-svc borrowing hdev->vgpu. */
	atomic_t vgpu_users;
	wait_queue_head_t vgpu_users_wq;

	/* Cached BAR2 leaf PTE table offset inside vgpu->bars[3].vaddr. */
	spinlock_t bar2_sync_lock;
	u64 bar2_pte_off;
	u64 bar2_last_sync_ns;
	bool bar2_pte_found;
	bool bar2_state_inited;
	bool bar2_resetting;
	u32 bar2_n_pages;
	u8 *bar2_last_valid;
	u64 *bar2_last_fb_pa;
	u8 *bar2_shadow;
	u32 bar2_diag_logs;
	u32 ioremap_diag_logs;

	/* Mirrored NV_PDISP instance memory (host FB shadow -> physical GDDR6). */
	struct mutex disp_inst_lock;
	u64 disp_inst_fb_pa;
	u64 disp_inst_size;
	u64 disp_inst_last_sync_ns;
	u32 disp_inst_phys_client;
	u8 *disp_inst_last;
	u8 *disp_inst_tx;
	bool disp_inst_active;
	u32 disp_niso_coh_count;
	atomic64_t disp_inst_syncs;

	/* Physical NV_PDISP channel flip-completion event forwarder. */
	spinlock_t disp_chan_lock;
	struct vgsp_host_disp_chan disp_chans[VGSP_HOST_DISP_MAX_CHANS];
	u32 disp_chan_gen;
	u8 *disp_pb_buf;
	u8 *disp_notif_cur;
	u8 *disp_notif_last;
	atomic64_t disp_flip_events;

	/* Host CPU_INTR W1C/W1S authoritative masks & NV_PDISP VBlank IRQ forwarder. */
	u32 intr_leaf_en[16];
	u32 intr_top_en[2];
	bool disp_irq_asserted;
	u64 disp_irq_last_ns;
	atomic64_t disp_vblank_irqs;
	atomic64_t disp_awaken_irqs;

	/* Active PHYSICAL_NVM scanout/cursor surfaces seen in disp inst_mem. */
	struct mutex scanout_lock;
	struct workqueue_struct *scanout_wq;
	struct work_struct scanout_work;
	atomic_t scanout_force;
	struct vgsp_host_scanout_buf scanout_bufs[VGSP_HOST_MAX_SCANOUT_BUFS];
	u64 *scanout_hash_pool;
	u64 scanout_sync_ns;
	atomic64_t scanout_sync_ops;
	atomic64_t scanout_sync_bytes;
	u64 scanout_fb_pa;
	u64 scanout_fb_size;
	struct dentry *dbg_scanout;
};

static DEFINE_MUTEX(vgsp_host_lock);
static DEFINE_SPINLOCK(vgsp_host_vgpu_lock);
static struct vgsp_host_video_dev *g_host_dev;
static struct vgsp_host_video_dev *g_host_vgpu_dev;

struct nv_vgpu_device *vgsp_host_vgpu_try_get(void)
{
	struct nv_vgpu_device *vgpu = NULL;
	unsigned long flags;

	spin_lock_irqsave(&vgsp_host_vgpu_lock, flags);
	if (g_host_vgpu_dev && READ_ONCE(g_host_vgpu_dev->active) &&
	    g_host_vgpu_dev->vgpu &&
	    !atomic_read(&g_host_vgpu_dev->vgpu->vfio_closing) &&
	    atomic_read(&g_host_vgpu_dev->vgpu->vfio_dev_open_count) > 0) {
		atomic_inc(&g_host_vgpu_dev->vgpu_users);
		vgpu = g_host_vgpu_dev->vgpu;
	}
	spin_unlock_irqrestore(&vgsp_host_vgpu_lock, flags);
	return vgpu;
}

/*
 * Merge only bytes changed in bar3_pg (relative to shad_pg) into dst_fb,
 * updating shad_pg to match the bytes observed. Byte-granularity merging
 * prevents two simultaneously mapped BAR2 aliases of the same 4-KiB VIDMEM
 * page (e.g. multiple 256-byte PT_BIG tables or 32-byte NV_PDISP Context-DMAs
 * sub-allocated from one slab page) from clobbering each other's writes.
 */
static bool vgsp_host_merge_bar2_to_fb(u8 *dst_fb, const u8 *bar3_pg,
				       u8 *shad_pg)
{
	const u64 *src64 = (const u64 *)bar3_pg;
	u64 *sh64 = (u64 *)shad_pg;
	bool dirty = false;
	u32 w;

	if (!memcmp(bar3_pg, shad_pg, PAGE_SIZE))
		return false;

	for (w = 0; w < PAGE_SIZE / sizeof(u64); w++) {
		u64 cur = READ_ONCE(src64[w]);
		u64 old = sh64[w];
		u32 off, b;

		if (cur == old)
			continue;

		dirty = true;
		off = w * sizeof(u64);
		for (b = 0; b < sizeof(u64); b++) {
			u8 nv = (u8)(cur >> (b * 8U));
			u8 ov = (u8)(old >> (b * 8U));

			if (nv != ov)
				dst_fb[off + b] = nv;
		}
		sh64[w] = cur;
	}
	return dirty;
}

/*
 * Mirror bytes where fb_pg differs from shad_pg into bar3_pg and shad_pg,
 * without overwriting concurrent CPU writes at unmodified offsets of bar3_pg.
 */
static bool vgsp_host_mirror_fb_to_bar2(u8 *bar3_pg, u8 *shad_pg,
					const u8 *fb_pg)
{
	const u64 *fb64 = (const u64 *)fb_pg;
	u64 *sh64 = (u64 *)shad_pg;
	bool mirrored = false;
	u32 w;

	if (!memcmp(fb_pg, shad_pg, PAGE_SIZE))
		return false;

	for (w = 0; w < PAGE_SIZE / sizeof(u64); w++) {
		u64 fv = fb64[w];
		u64 sv = sh64[w];
		u32 off, b;

		if (fv == sv)
			continue;

		mirrored = true;
		off = w * sizeof(u64);
		for (b = 0; b < sizeof(u64); b++) {
			u8 fvb = (u8)(fv >> (b * 8U));
			u8 svb = (u8)(sv >> (b * 8U));

			if (fvb != svb) {
				bar3_pg[off + b] = fvb;
				shad_pg[off + b] = fvb;
			}
		}
	}
	return mirrored;
}

static inline bool vgsp_host_bar2_pte_vidmem_pa(bool is_bw, u64 e, u64 fb_sz,
						u64 *pa_out)
{
	u64 pa;

	if ((e & 7ULL) != 1ULL)
		return false;
	pa = is_bw ? (e & 0x000000fffffff000ULL) :
		     (((e >> 8) & 0x01ffffffULL) << 12);
	if (pa + 0x1000ULL > fb_sz)
		return false;
	if (pa_out)
		*pa_out = pa;
	return true;
}

static inline bool vgsp_host_bar2_pte_legal(bool is_bw, u64 e, u64 fb_sz,
					    u32 *valid_vid)
{
	if (!e)
		return true;
	if ((e & 7ULL) == 1ULL) {
		if (vgsp_host_bar2_pte_vidmem_pa(is_bw, e, fb_sz, NULL)) {
			(*valid_vid)++;
			return true;
		}
		return false;
	}
	if ((e & 1ULL) &&
	    (((e >> 1) & 3ULL) == 2ULL || ((e >> 1) & 3ULL) == 3ULL))
		return true; /* Valid sysmem PTE is legal in BAR2 */
	if ((e & 1ULL) == 0ULL &&
	    (e & ~(is_bw ? 0xfffULL : 0xffULL)) == 0ULL)
		return true; /* Sparse/cleared PTE slot */
	return false;
}

void vgsp_host_sync_bar2_to_fb(struct nv_vgpu_device *vgpu)
{
	struct vgsp_host_video_dev *hdev;
	unsigned long flags;
	u8 *bar3, *fb;
	u64 bar3_sz, fb_sz, pte_off, pt_bytes;
	u32 n_pages, idx, synced = 0, seeded = 0, mirrored = 0;
	bool first_pass = false;
	bool is_bw;

	if (!vgpu || !vgpu->is_host_client || vgpu->is_gb10b)
		return;
	hdev = vgpu->host_priv;
	if (!hdev || !vgpu->bars[3].vaddr || !vgpu->bars[1].vaddr)
		return;

	is_bw = vgsp_arch_is_blackwell(vgpu->arch);
	bar3 = vgpu->bars[3].vaddr;
	bar3_sz = vgpu->bars[3].size;
	fb = vgpu->bars[1].vaddr;
	fb_sz = nv_vgpu_fb_emul_size(vgpu);
	if (bar3_sz < 0x10000ULL || fb_sz < 0x100000ULL)
		return;

	n_pages = (u32)(bar3_sz >> 12);
	if (hdev->bar2_n_pages && n_pages > hdev->bar2_n_pages)
		n_pages = hdev->bar2_n_pages;
	pt_bytes = max_t(u64, (u64)n_pages * 8ULL, 0x10000ULL);

	spin_lock_irqsave(&hdev->bar2_sync_lock, flags);

	if (READ_ONCE(hdev->bar2_resetting)) {
		spin_unlock_irqrestore(&hdev->bar2_sync_lock, flags);
		return;
	}

	if (!READ_ONCE(hdev->bar2_pte_found)) {
		u64 scan_start = (bar3_sz >= 0x1000000ULL) ?
				 (bar3_sz - 0x20000ULL) : 0ULL;
		u64 off;
		u32 best_score = 0;
		u64 best_off = 0;
		bool best_self = false;
		u32 nz_pages = 0;

		/*
		 * Locate BAR2's self-mapped leaf PTE array at the top of BAR2
		 * (e.g. BAR3+0xfef000 in 16 MiB BAR2 on Turing/Ampere/Ada, or
		 * BAR3+0x1fef000 in 32 MiB BAR2 on Blackwell GB202). Restrict
		 * to the top 128 KiB when BAR3 >= 16 MiB so transient client or
		 * BAR1 page tables in low BAR2 never falsely latch.
		 * VER2 4-KiB VIDMEM PTEs store PA at ((e >> 8) & 0x1ffffff) << 12;
		 * Blackwell VER3 4-KiB VIDMEM PTEs store PA directly in bits [51:12]
		 * (e & 0x000000fffffff000ULL). Prefer candidates whose self-map
		 * entry pt[off >> 12] is itself a valid VIDMEM PTE so page 1 of a
		 * multi-page leaf array can never outscore page 0.
		 */
		for (off = scan_start; off + pt_bytes <= bar3_sz; off += 0x1000ULL) {
			const __le64 *pt = (const __le64 *)(bar3 + off);
			u32 valid_vid = 0, bad = 0, j;
			bool self_ok = false;

			for (j = 0; j < 512; j++) {
				u64 e = le64_to_cpu(pt[j]);

				if (!vgsp_host_bar2_pte_legal(is_bw, e, fb_sz,
							      &valid_vid))
					bad++;
			}
			if (valid_vid > 0 || bad > 0)
				nz_pages++;
			if (valid_vid >= 4 && bad == 0) {
				u32 self_idx = (u32)(off >> 12);

				if (self_idx < n_pages) {
					u64 se = le64_to_cpu(pt[self_idx]);

					self_ok = vgsp_host_bar2_pte_vidmem_pa(is_bw, se,
									       fb_sz, NULL);
				}
				if ((self_ok && !best_self) ||
				    (self_ok == best_self &&
				     valid_vid > best_score)) {
					best_self = self_ok;
					best_score = valid_vid;
					best_off = off;
				}
			}
		}

		if (best_score >= 4) {
			hdev->bar2_pte_off = best_off;
			WRITE_ONCE(hdev->bar2_pte_found, true);
			first_pass = !hdev->bar2_state_inited;
			hdev->bar2_state_inited = true;
			pr_info("latched BAR2 leaf PTE table in BAR3+0x%llx (%u valid VIDMEM PTEs, %s self=%u)\n",
				best_off, best_score,
				is_bw ? "VER3" : "VER2", best_self ? 1u : 0u);
		} else {
			if (nz_pages > 0 && hdev->bar2_diag_logs < 6) {
				u32 shown = 0;

				hdev->bar2_diag_logs++;
				pr_info("BAR2 PTE scan: not found yet (nz_pages=%u best_score=%u %s)\n",
					nz_pages, best_score,
					is_bw ? "VER3" : "VER2");
				for (off = 0; off < bar3_sz && shown < 24; off += 0x1000ULL) {
					const __le64 *q = (const __le64 *)(bar3 + off);

					if (q[0] || q[1] || q[2] || q[3]) {
						pr_info("  BAR3+0x%llx: %016llx %016llx %016llx %016llx\n",
							off, le64_to_cpu(q[0]),
							le64_to_cpu(q[1]),
							le64_to_cpu(q[2]),
							le64_to_cpu(q[3]));
						shown++;
					}
				}
			}
			spin_unlock_irqrestore(&hdev->bar2_sync_lock, flags);
			return;
		}
	}

	pte_off = hdev->bar2_pte_off;
	if (!hdev->bar2_last_valid || !hdev->bar2_last_fb_pa ||
	    !hdev->bar2_shadow) {
		for (idx = 0; idx < n_pages; idx++) {
			u64 e = le64_to_cpu(((const __le64 *)(bar3 + pte_off))[idx]);
			u64 bar2_va = (u64)idx << 12;
			u64 fb_pa = 0;

			if (!vgsp_host_bar2_pte_vidmem_pa(is_bw, e, fb_sz,
							  &fb_pa))
				continue;
			if (bar2_va >= pte_off && bar2_va < pte_off + pt_bytes)
				continue;
			if (memcmp(fb + fb_pa, bar3 + bar2_va, 0x1000) != 0) {
				memcpy(fb + fb_pa, bar3 + bar2_va, 0x1000);
				synced++;
			}
		}
		spin_unlock_irqrestore(&hdev->bar2_sync_lock, flags);
		return;
	}

	/*
	 * Two-pass byte-coherent BAR2 <-> FB shadow state machine:
	 *   Pass 1 merges ONLY changed bytes (vs bar2_shadow[idx]) from every
	 *   active or evicted BAR2 slot into its target fb_pa. Because stock
	 *   nvidia.ko keys virtualBar2 by MEMORY_DESCRIPTOR*, multiple 256-byte
	 *   PT_BIG tables or 32-byte NV_PDISP Context-DMAs sub-allocated from
	 *   one 4-KiB VIDMEM page frequently share fb_pa across distinct BAR2
	 *   slots; whole-page memcpy would clobber sibling aliases.
	 *   Pass 2 then mirrors the merged fb_pa back to every valid BAR2 slot
	 *   (whole-page seed on slot remap; byte-diff mirror on active slots)
	 *   so all aliases observe one coherent VIDMEM page.
	 */
	for (idx = 0; idx < n_pages; idx++) {
		u64 e = le64_to_cpu(((const __le64 *)(bar3 + pte_off))[idx]);
		u64 bar2_va = (u64)idx << 12;
		bool cur_valid = false;
		u64 cur_fb_pa = 0;
		bool old_valid = !!hdev->bar2_last_valid[idx];
		u64 old_fb_pa = hdev->bar2_last_fb_pa[idx];
		u8 *shad = hdev->bar2_shadow + bar2_va;

		/* Do not clobber BAR2's own page-table pages if self-mapped. */
		if (bar2_va >= pte_off && bar2_va < pte_off + pt_bytes)
			continue;

		cur_valid = vgsp_host_bar2_pte_vidmem_pa(is_bw, e, fb_sz,
							 &cur_fb_pa);

		if (!old_valid && !cur_valid)
			continue;

		if (first_pass) {
			if (cur_valid &&
			    vgsp_host_merge_bar2_to_fb(fb + cur_fb_pa,
						       bar3 + bar2_va, shad))
				synced++;
			continue;
		}

		if (old_valid && (!cur_valid || cur_fb_pa != old_fb_pa)) {
			if (vgsp_host_merge_bar2_to_fb(fb + old_fb_pa,
						       bar3 + bar2_va, shad))
				synced++;
		} else if (cur_valid) {
			if (vgsp_host_merge_bar2_to_fb(fb + cur_fb_pa,
						       bar3 + bar2_va, shad))
				synced++;
		}
	}

	for (idx = 0; idx < n_pages; idx++) {
		u64 e = le64_to_cpu(((const __le64 *)(bar3 + pte_off))[idx]);
		u64 bar2_va = (u64)idx << 12;
		bool cur_valid = false;
		u64 cur_fb_pa = 0;
		bool old_valid = !!hdev->bar2_last_valid[idx];
		u64 old_fb_pa = hdev->bar2_last_fb_pa[idx];
		u8 *shad = hdev->bar2_shadow + bar2_va;

		if (bar2_va >= pte_off && bar2_va < pte_off + pt_bytes)
			continue;

		cur_valid = vgsp_host_bar2_pte_vidmem_pa(is_bw, e, fb_sz,
							 &cur_fb_pa);

		if (!old_valid && !cur_valid)
			continue;

		if (cur_valid) {
			if (old_valid && cur_fb_pa != old_fb_pa) {
				memcpy(bar3 + bar2_va, fb + cur_fb_pa,
				       PAGE_SIZE);
				memcpy(shad, fb + cur_fb_pa, PAGE_SIZE);
				seeded++;
			} else if (vgsp_host_mirror_fb_to_bar2(bar3 + bar2_va,
							       shad,
							       fb + cur_fb_pa)) {
				if (!old_valid)
					seeded++;
				else
					mirrored++;
			}
			hdev->bar2_last_valid[idx] = 1;
			hdev->bar2_last_fb_pa[idx] = cur_fb_pa;
		} else {
			hdev->bar2_last_valid[idx] = 0;
			hdev->bar2_last_fb_pa[idx] = 0;
		}
	}

	WRITE_ONCE(hdev->bar2_last_sync_ns, ktime_get_ns());
	spin_unlock_irqrestore(&hdev->bar2_sync_lock, flags);

	if ((synced || seeded || mirrored) && hdev->bar2_diag_logs < 24) {
		hdev->bar2_diag_logs++;
		pr_info("BAR2<->FB sync: flushed=%u seeded=%u mirrored=%u via BAR3+0x%llx\n",
			synced, seeded, mirrored, pte_off);
	}
}

void vgsp_host_sync_bar2_to_fb_periodic(struct nv_vgpu_device *vgpu)
{
	struct vgsp_host_video_dev *hdev;
	u64 now_ns, last_ns;

	if (!vgpu || !vgpu->is_host_client || vgpu->is_gb10b)
		return;
	hdev = vgpu->host_priv;
	if (!hdev)
		return;
	now_ns = ktime_get_ns();
	last_ns = READ_ONCE(hdev->bar2_last_sync_ns);
	if (last_ns && now_ns - last_ns < 2000000ULL)
		return;
	vgsp_host_sync_bar2_to_fb(vgpu);
}

static inline u32 vgsp_disp_hash_v03(u32 h_client, u32 h_ctxdma, u32 chn)
{
	return ((h_ctxdma >> 0) & 0x3ffu) ^
	       ((h_ctxdma >> 10) & 0x3ffu) ^
	       ((h_ctxdma >> 20) & 0x3ffu) ^
	       (((h_client & 0xffu) << 2) | (h_ctxdma >> 30)) ^
	       (((chn & 0xfu) << 6) | ((h_client >> 8) & 0x3fu)) ^
	       ((chn >> 4) & 0x7u);
}

static void vgsp_host_record_scanout_bufs(struct vgsp_host_video_dev *hdev,
					  const u64 *seen_base,
					  const u64 *seen_size, u32 n_seen)
{
	u32 bi, si;

	mutex_lock(&hdev->scanout_lock);
	for (bi = 0; bi < VGSP_HOST_MAX_SCANOUT_BUFS; bi++) {
		bool still_seen = false;

		if (!hdev->scanout_bufs[bi].valid)
			continue;
		for (si = 0; si < n_seen; si++) {
			if (seen_base[si] == hdev->scanout_bufs[bi].base &&
			    seen_size[si] == hdev->scanout_bufs[bi].size) {
				still_seen = true;
				break;
			}
		}
		if (!still_seen) {
			hdev->scanout_bufs[bi].valid = false;
			hdev->scanout_bufs[bi].inited = false;
			hdev->scanout_bufs[bi].unchanged_streak = 0U;
		}
	}

	for (si = 0; si < n_seen; si++) {
		bool present = false;

		for (bi = 0; bi < VGSP_HOST_MAX_SCANOUT_BUFS; bi++) {
			if (hdev->scanout_bufs[bi].valid &&
			    hdev->scanout_bufs[bi].base == seen_base[si] &&
			    hdev->scanout_bufs[bi].size == seen_size[si]) {
				present = true;
				break;
			}
		}
		if (present)
			continue;
		for (bi = 0; bi < VGSP_HOST_MAX_SCANOUT_BUFS; bi++) {
			struct vgsp_host_scanout_buf *sb =
				&hdev->scanout_bufs[bi];

			if (sb->valid)
				continue;
			sb->base = seen_base[si];
			sb->size = seen_size[si];
			sb->n_stripes = (u32)((seen_size[si] +
				VGSP_HOST_SCANOUT_STRIPE_SIZE - 1ULL) >>
				VGSP_HOST_SCANOUT_STRIPE_SHIFT);
			if (sb->n_stripes > VGSP_HOST_SCANOUT_MAX_STRIPES)
				sb->n_stripes = VGSP_HOST_SCANOUT_MAX_STRIPES;
			sb->inited = false;
			sb->unchanged_streak = 0U;
			sb->valid = true;
			break;
		}
	}
	mutex_unlock(&hdev->scanout_lock);
}

static void vgsp_host_add_seen_scanout(u64 *seen_base, u64 *seen_size,
				       u32 *n_seen, u64 base, u64 span)
{
	u32 si, min_i = 0;

	for (si = 0; si < *n_seen; si++) {
		if (seen_base[si] == base && seen_size[si] == span)
			return;
		if (seen_size[si] < seen_size[min_i])
			min_i = si;
	}
	if (*n_seen < VGSP_HOST_MAX_SCANOUT_BUFS) {
		seen_base[*n_seen] = base;
		seen_size[*n_seen] = span;
		(*n_seen)++;
	} else if (span > seen_size[min_i]) {
		seen_base[min_i] = base;
		seen_size[min_i] = span;
	}
}

static bool vgsp_host_is_single_page_niso(u32 w0, u64 base, u64 lim,
					  u64 inst_fb_pa, u64 fb_sz)
{
	u64 span;

	/*
	 * Single-page (<= 4 KiB) PITCH PHYSICAL_NVM Context-DMAs are NV_PDISP
	 * NISO semaphores/notifiers/LUTs. When backed by vgpu->bars[1].vaddr
	 * (below gsp_phys_gddr6_min_off() or BAR1-pinned in host SYSMEM), CPU
	 * and GPU engines share the single 4 KiB host RAM page while physical
	 * NV_PDISP would read/write physical GDDR6 unless redirected to
	 * NV_DMA_TARGET_NODE_PHYSICAL_PCI_COHERENT (target=3).
	 */
	if ((w0 & 0x3U) != 1U || (w0 & BIT(20)) != 0U)
		return false;
	if (lim < base || base == inst_fb_pa)
		return false;
	span = (lim - base) + 256ULL;
	if (span > PAGE_SIZE || base + span > fb_sz)
		return false;
	return (base >> PAGE_SHIFT) == ((base + span - 1ULL) >> PAGE_SHIFT);
}

void vgsp_host_sync_disp_inst_mem(struct nv_vgpu_device *vgpu)
{
	struct vgsp_host_video_dev *hdev;
	u8 *src;
	u64 fb_pa, sz, fb_sz;
	u32 off, fb_ctxdmas = 0, niso_coh_ctxdmas = 0, hash_entries = 0;
	u32 phys_client, pass;
	bool niso_coherent;
	int ret;

	if (!vgpu || !vgpu->is_host_client || vgpu->is_gb10b)
		return;
	hdev = vgpu->host_priv;
	if (!hdev || !READ_ONCE(hdev->disp_inst_active) ||
	    !READ_ONCE(hdev->vram_slice_allocated) || !vgpu->bars[1].vaddr)
		return;

	vgsp_host_sync_bar2_to_fb(vgpu);

	fb_sz = nv_vgpu_fb_emul_size(vgpu);
	niso_coherent = (gsp_phys_dma_domain_identity() == 1);

	for (pass = 0; pass < 2U; pass++) {
		u64 pin_bases[32];
		u32 n_pin = 0, k;
		bool need_pin = false;

		mutex_lock(&hdev->disp_inst_lock);
		if (!hdev->disp_inst_active || !hdev->disp_inst_last ||
		    !hdev->disp_inst_tx || !vgpu->gddr6_slice_valid) {
			mutex_unlock(&hdev->disp_inst_lock);
			return;
		}

		fb_pa = hdev->disp_inst_fb_pa;
		sz = hdev->disp_inst_size;
		phys_client = hdev->disp_inst_phys_client;
		if (fb_pa + sz > fb_sz) {
			mutex_unlock(&hdev->disp_inst_lock);
			return;
		}

		src = (u8 *)vgpu->bars[1].vaddr + fb_pa;
		if (pass == 0U && memcmp(hdev->disp_inst_last, src, sz) == 0) {
			WRITE_ONCE(hdev->disp_inst_last_sync_ns, ktime_get_ns());
			mutex_unlock(&hdev->disp_inst_lock);
			return;
		}

		if (niso_coherent && pass == 0U) {
			for (off = 0x2000U; off + 20U <= sz; off += 32U) {
				const u8 *e = src + off;
				u32 w0 = vgsp_get_le32(e + 0);
				u64 b256, l256, base, lim;

				if ((w0 & 0x3U) != 1U)
					continue;
				b256 = (u64)vgsp_get_le32(e + 4) |
				       ((u64)(vgsp_get_le32(e + 8) & 0x7fU) << 32);
				l256 = (u64)vgsp_get_le32(e + 12) |
				       ((u64)(vgsp_get_le32(e + 16) & 0x7fU) << 32);
				base = b256 << 8;
				lim = l256 << 8;
				if (!vgsp_host_is_single_page_niso(w0, base, lim,
								   fb_pa, fb_sz))
					continue;
				if (gsp_phys_verbatim_fb_needs_sysmem_epoch(
					    vgpu, base, (lim - base) + 256ULL,
					    true, U64_MAX)) {
					if (n_pin < ARRAY_SIZE(pin_bases))
						pin_bases[n_pin++] =
							base & PAGE_MASK;
					need_pin = true;
				}
			}
		}

		if (need_pin) {
			mutex_unlock(&hdev->disp_inst_lock);
			for (k = 0; k < n_pin; k++)
				gsp_phys_verbatim_fb_require_sysmem_epoch(
					vgpu, pin_bases[k], PAGE_SIZE,
					true, U64_MAX);
			continue;
		}
		break;
	}

	memcpy(hdev->disp_inst_last, src, sz);
	memcpy(hdev->disp_inst_tx, src, sz);

	/*
	 * Re-hash NV_UDISP hash-table entries [0x0000..0x2000) (1024 x 8B) from
	 * the host RM client handle to physical GSP-RM's h_internal_client so
	 * real physical NV_PDISP channels (allocated under h_internal_client)
	 * resolve every host Context-DMA handle (notifiers, semaphores, FBs).
	 */
	if (phys_client && sz >= 0x2000ULL) {
		u32 i;

		memset(hdev->disp_inst_tx, 0, 0x2000U);
		for (i = 0; i < 1024U; i++) {
			u32 h_ctx = vgsp_get_le32(src + i * 8U + 0);
			u32 d = vgsp_get_le32(src + i * 8U + 4);
			u32 inst = (d >> 14) & 0x7ffU;
			u32 chn = (d >> 25) & 0x7fU;
			u32 h, p;

			if (!h_ctx || !inst)
				continue;
			h = vgsp_disp_hash_v03(phys_client, h_ctx, chn) & 0x3ffU;
			for (p = 0; p < 1024U; p++) {
				u32 slot = (h + p) & 0x3ffU;

				if (vgsp_get_le32(hdev->disp_inst_tx + slot * 8U) == 0) {
					u32 nd = (phys_client & 0x3fffU) |
						 (inst << 14) | (chn << 25);

					vgsp_put_le32(h_ctx, hdev->disp_inst_tx + slot * 8U);
					vgsp_put_le32(nd, hdev->disp_inst_tx + slot * 8U + 4);
					hash_entries++;
					break;
				}
			}
		}
	}

	/*
	 * Translate NV_UDISP Context-DMA slots in [0x2000..sz):
	 *   word 0 bits 1:0 = NV_DMA_TARGET_NODE (1 = PHYSICAL_NVM / FBMEM)
	 *   words 1..2      = BASE >> 8  (39-bit 256B-aligned FB address)
	 *   words 3..4      = LIMIT >> 8 (39-bit 256B-aligned FB limit)
	 * Single-page (<= 4 KiB) PITCH NISO surfaces (semaphores/notifiers) are
	 * redirected to PHYSICAL_PCI_COHERENT (target=3) pointing directly at
	 * their backing vgpu->bars[1].vaddr host RAM page so physical NV_PDISP,
	 * GPU engines (Reverse PRIME CE), and CPU share one hardware-coherent
	 * page. Multi-page PHYSICAL_NVM surfaces shift by +host_vram_pma_base
	 * inside the host client's isolated physical GDDR6 partition.
	 */
	{
		u64 seen_base[VGSP_HOST_MAX_SCANOUT_BUFS];
		u64 seen_size[VGSP_HOST_MAX_SCANOUT_BUFS];
		u32 n_seen = 0;
		u64 best_base = 0, best_size = 0;
		const u64 max_surf = (u64)VGSP_HOST_SCANOUT_MAX_STRIPES <<
				     VGSP_HOST_SCANOUT_STRIPE_SHIFT;

		for (off = 0x2000U; off + 20U <= sz; off += 32U) {
			u8 *e = hdev->disp_inst_tx + off;
			u32 w0 = vgsp_get_le32(e + 0);
			u64 base256, lim256, base, lim, pbase256, plim256, span;

			if ((w0 & 0x3U) != 1U)
				continue;

			base256 = (u64)vgsp_get_le32(e + 4) |
				  ((u64)(vgsp_get_le32(e + 8) & 0x7fU) << 32);
			lim256 = (u64)vgsp_get_le32(e + 12) |
				 ((u64)(vgsp_get_le32(e + 16) & 0x7fU) << 32);
			base = base256 << 8;
			lim = lim256 << 8;

			if (base >= hdev->host_vram_size ||
			    lim >= hdev->host_vram_size || lim < base)
				continue;

			span = (lim - base) + 256ULL;
			if (niso_coherent &&
			    vgsp_host_is_single_page_niso(w0, base, lim,
							  fb_pa, fb_sz) &&
			    !gsp_phys_verbatim_fb_needs_sysmem(vgpu, base,
							       span, false)) {
				struct page *pg = vmalloc_to_page(
					(u8 *)vgpu->bars[1].vaddr + base);

				if (pg && pfn_valid(page_to_pfn(pg))) {
					u64 hpa_base = (u64)page_to_phys(pg) +
						       (base & ~PAGE_MASK);
					u64 hpa_lim = hpa_base + (lim - base);

					pbase256 = hpa_base >> 8;
					plim256 = hpa_lim >> 8;
					if (plim256 < (1ULL << 39)) {
						vgsp_put_le32((w0 & ~0x3U) | 3U,
							      e + 0);
						vgsp_put_le32(lower_32_bits(pbase256),
							      e + 4);
						vgsp_put_le32(
							(vgsp_get_le32(e + 8) & ~0x7fU) |
							(upper_32_bits(pbase256) & 0x7fU),
							e + 8);
						vgsp_put_le32(lower_32_bits(plim256),
							      e + 12);
						vgsp_put_le32(
							(vgsp_get_le32(e + 16) & ~0x7fU) |
							(upper_32_bits(plim256) & 0x7fU),
							e + 16);
						niso_coh_ctxdmas++;
						continue;
					}
				}
			}

			pbase256 = (hdev->host_vram_pma_base + base) >> 8;
			plim256 = (hdev->host_vram_pma_base + lim) >> 8;

			vgsp_put_le32(lower_32_bits(pbase256), e + 4);
			vgsp_put_le32((vgsp_get_le32(e + 8) & ~0x7fU) |
				      (upper_32_bits(pbase256) & 0x7fU),
				      e + 8);
			vgsp_put_le32(lower_32_bits(plim256), e + 12);
			vgsp_put_le32((vgsp_get_le32(e + 16) & ~0x7fU) |
				      (upper_32_bits(plim256) & 0x7fU),
				      e + 16);
			fb_ctxdmas++;

			if (span < 0x4000ULL || span > max_surf ||
			    base == fb_pa || base + span > hdev->host_vram_size)
				continue;

			vgsp_host_add_seen_scanout(seen_base, seen_size,
						   &n_seen, base, span);
			if (span >= 0x100000ULL && span >= best_size) {
				best_base = base;
				best_size = span;
			}
		}

		if (best_size) {
			WRITE_ONCE(hdev->scanout_fb_pa, best_base);
			WRITE_ONCE(hdev->scanout_fb_size, best_size);
		}
		WRITE_ONCE(hdev->disp_niso_coh_count, niso_coh_ctxdmas);
		vgsp_host_record_scanout_bufs(hdev, seen_base, seen_size,
					      n_seen);
	}

	ret = gsp_phys_gddr6_copy_to_fb(vgpu->gddr6_slice_off,
					vgpu->gddr6_slice_bytes, fb_pa,
					hdev->disp_inst_tx, sz);
	WRITE_ONCE(hdev->disp_inst_last_sync_ns, ktime_get_ns());
	mutex_unlock(&hdev->disp_inst_lock);

	if (!ret) {
		s64 n = atomic64_inc_return(&hdev->disp_inst_syncs);

		if (n <= 16)
			pr_info("disp inst_mem synced #%lld -> phys GDDR6 0x%llx (sz=0x%llx hash=%u fb_ctxdma=%u niso_coh=%u)\n",
				n, hdev->host_vram_pma_base + fb_pa, sz,
				hash_entries, fb_ctxdmas, niso_coh_ctxdmas);
	}
}

void vgsp_host_sync_disp_inst_mem_periodic(struct nv_vgpu_device *vgpu)
{
	struct vgsp_host_video_dev *hdev;
	u64 now_ns, last_ns, fb_pa, sz, fb_sz;
	bool dirty = false;

	if (!vgpu || !vgpu->is_host_client || vgpu->is_gb10b)
		return;
	hdev = vgpu->host_priv;
	if (!hdev || !READ_ONCE(hdev->disp_inst_active) ||
	    !READ_ONCE(hdev->vram_slice_allocated) || !vgpu->bars[1].vaddr)
		return;

	now_ns = ktime_get_ns();
	last_ns = READ_ONCE(hdev->disp_inst_last_sync_ns);
	if (last_ns && now_ns - last_ns < 4000000ULL)
		return;

	vgsp_host_sync_bar2_to_fb_periodic(vgpu);
	if (!mutex_trylock(&hdev->disp_inst_lock))
		return;
	fb_sz = nv_vgpu_fb_emul_size(vgpu);
	fb_pa = hdev->disp_inst_fb_pa;
	sz = hdev->disp_inst_size;
	if (hdev->disp_inst_active && hdev->disp_inst_last &&
	    hdev->disp_inst_tx && vgpu->gddr6_slice_valid &&
	    fb_pa + sz <= fb_sz &&
	    memcmp(hdev->disp_inst_last,
		   (u8 *)vgpu->bars[1].vaddr + fb_pa, sz) != 0)
		dirty = true;
	else
		WRITE_ONCE(hdev->disp_inst_last_sync_ns, now_ns);
	mutex_unlock(&hdev->disp_inst_lock);

	if (dirty)
		vgsp_host_sync_disp_inst_mem(vgpu);
}

static bool vgsp_host_disp_is_core_chan(u32 class_id)
{
	return class_id == 0xc57dU || class_id == 0xc67dU ||
	       class_id == 0xc77dU || class_id == 0xc97dU ||
	       class_id == 0xca7dU || class_id == 0xcb7dU;
}

static bool vgsp_host_disp_is_win_chan(u32 class_id)
{
	return class_id == 0xc57eU || class_id == 0xc67eU ||
	       class_id == 0xc77eU || class_id == 0xc97eU ||
	       class_id == 0xca7eU || class_id == 0xcb7eU;
}

static u32 vgsp_host_disp_ctl_offset(u32 class_id, u32 instance)
{
	if (vgsp_host_disp_is_core_chan(class_id))
		return VGSP_HOST_UDISP_CORE_BASE;
	if (vgsp_host_disp_is_win_chan(class_id) && instance < 32U)
		return VGSP_HOST_UDISP_WIN_BASE + instance * 0x1000U;
	return 0;
}

static void vgsp_host_disp_note_pb(struct vgsp_host_video_dev *hdev,
				   u32 hclass, u32 instance, u64 pa,
				   u64 limit, u32 addr_space, bool valid)
{
	u32 ctl = vgsp_host_disp_ctl_offset(hclass, instance);
	unsigned long flags;
	struct vgsp_host_disp_chan *ch = NULL;
	unsigned int i;

	if (!hdev || !valid || !pa || !ctl)
		return;

	spin_lock_irqsave(&hdev->disp_chan_lock, flags);
	for (i = 0; i < VGSP_HOST_DISP_MAX_CHANS; i++) {
		if (hdev->disp_chans[i].valid &&
		    hdev->disp_chans[i].hclass == hclass &&
		    hdev->disp_chans[i].instance == instance) {
			ch = &hdev->disp_chans[i];
			break;
		}
	}
	if (!ch) {
		for (i = 0; i < VGSP_HOST_DISP_MAX_CHANS; i++) {
			if (!hdev->disp_chans[i].valid) {
				ch = &hdev->disp_chans[i];
				break;
			}
		}
	}
	if (ch) {
		u32 keep_client = ch->valid ? ch->host_client : 0;
		u32 keep_handle = ch->valid ? ch->host_handle : 0;
		u32 gen = ++hdev->disp_chan_gen;

		if (!gen)
			gen = ++hdev->disp_chan_gen;
		memset(ch, 0, sizeof(*ch));
		ch->valid = true;
		ch->is_core = vgsp_host_disp_is_core_chan(hclass);
		ch->gen = gen;
		ch->hclass = hclass;
		ch->instance = instance;
		ch->host_client = keep_client;
		ch->host_handle = keep_handle;
		ch->ctl_off = ctl;
		ch->pb_pa = pa;
		ch->pb_addr_space = addr_space;
		ch->pb_limit = (u32)min_t(u64, limit, 0xfffULL);
	}
	spin_unlock_irqrestore(&hdev->disp_chan_lock, flags);
}

static void vgsp_host_disp_note_alloc(struct vgsp_host_video_dev *hdev,
				      u32 h_client, u32 h_object,
				      u32 class_id, u32 instance)
{
	u32 ctl = vgsp_host_disp_ctl_offset(class_id, instance);
	unsigned long flags;
	struct vgsp_host_disp_chan *ch = NULL;
	unsigned int i;

	if (!hdev || !h_object || !ctl)
		return;

	spin_lock_irqsave(&hdev->disp_chan_lock, flags);
	for (i = 0; i < VGSP_HOST_DISP_MAX_CHANS; i++) {
		if (hdev->disp_chans[i].valid &&
		    hdev->disp_chans[i].hclass == class_id &&
		    hdev->disp_chans[i].instance == instance) {
			ch = &hdev->disp_chans[i];
			break;
		}
	}
	if (!ch) {
		for (i = 0; i < VGSP_HOST_DISP_MAX_CHANS; i++) {
			if (!hdev->disp_chans[i].valid) {
				ch = &hdev->disp_chans[i];
				memset(ch, 0, sizeof(*ch));
				ch->valid = true;
				ch->is_core = vgsp_host_disp_is_core_chan(class_id);
				ch->gen = ++hdev->disp_chan_gen;
				if (!ch->gen)
					ch->gen = ++hdev->disp_chan_gen;
				ch->hclass = class_id;
				ch->instance = instance;
				ch->ctl_off = ctl;
				break;
			}
		}
	}
	if (ch) {
		ch->host_client = h_client;
		ch->host_handle = h_object;
	}
	spin_unlock_irqrestore(&hdev->disp_chan_lock, flags);
}

static void vgsp_host_disp_clear_chans(struct vgsp_host_video_dev *hdev,
				       u32 h_client, u32 h_object)
{
	unsigned long flags;
	unsigned int i;

	if (!hdev)
		return;

	spin_lock_irqsave(&hdev->disp_chan_lock, flags);
	for (i = 0; i < VGSP_HOST_DISP_MAX_CHANS; i++) {
		struct vgsp_host_disp_chan *ch = &hdev->disp_chans[i];

		if (!ch->valid)
			continue;
		if (!h_client ||
		    (ch->host_client == h_client &&
		     (!h_object || ch->host_handle == h_object))) {
			ch->valid = false;
			ch->host_handle = 0;
			ch->awaken_pending = false;
			ch->notif_is_vidmem = false;
			ch->notif_last_inited = false;
			ch->notif_base_pa = 0;
			ch->post_retry = false;
		}
	}
	spin_unlock_irqrestore(&hdev->disp_chan_lock, flags);
}

bool vgsp_host_disp_owns_object(struct nv_vgpu_device *vgpu, u32 h_object)
{
	struct vgsp_host_video_dev *hdev;
	unsigned long flags;
	unsigned int i;
	bool owned = false;

	if (!vgpu || !vgpu->is_host_client || !h_object)
		return false;
	hdev = vgpu->host_priv;
	if (!hdev || !READ_ONCE(hdev->active))
		return false;

	spin_lock_irqsave(&hdev->disp_chan_lock, flags);
	for (i = 0; i < VGSP_HOST_DISP_MAX_CHANS; i++) {
		if (hdev->disp_chans[i].valid &&
		    hdev->disp_chans[i].host_handle == h_object) {
			owned = true;
			break;
		}
	}
	spin_unlock_irqrestore(&hdev->disp_chan_lock, flags);
	return owned;
}

static bool vgsp_host_disp_lookup_ctxdma(struct vgsp_host_video_dev *hdev,
					 u32 handle, u64 *pa_out,
					 u32 *target_out)
{
	bool found = false;
	u32 i;

	if (!hdev || !handle)
		return false;

	mutex_lock(&hdev->disp_inst_lock);
	if (hdev->disp_inst_active && hdev->disp_inst_last &&
	    hdev->disp_inst_size >= 0x2020ULL) {
		const u8 *im = hdev->disp_inst_last;
		const u8 *tx = hdev->disp_inst_tx;
		u64 sz = hdev->disp_inst_size;

		for (i = 0; i < 1024U; i++) {
			u32 obj = vgsp_get_le32(im + i * 8U);
			u32 ctx, inst, ent;
			u32 w0, w1, w2;
			const u8 *ent_src;

			if (obj != handle)
				continue;
			ctx = vgsp_get_le32(im + i * 8U + 4U);
			inst = (ctx >> 14) & 0x7ffU;
			ent = inst * 32U;
			if (ent < 0x2000U || (u64)ent + 20U > sz)
				continue;
			/*
			 * Prefer disp_inst_tx for PCI-coherent entries so
			 * single-page VIDMEM notifiers redirected to target=3
			 * report their coherent host RAM HPA instead of using
			 * the GDDR6->bars[1] copier.
			 */
			ent_src = (tx && (vgsp_get_le32(tx + ent) & 0x3U) >= 2U)
				? (tx + ent) : (im + ent);
			w0 = vgsp_get_le32(ent_src + 0U);
			w1 = vgsp_get_le32(ent_src + 4U);
			w2 = vgsp_get_le32(ent_src + 8U);
			if ((w0 & 0x3U) < 1U || (w0 & 0x3U) > 3U)
				continue;
			*target_out = w0 & 0x3U;
			*pa_out = (((u64)(w2 & 0x7fU) << 32) | (u64)w1) << 8;
			found = true;
			break;
		}
	}
	mutex_unlock(&hdev->disp_inst_lock);
	return found;
}

static void vgsp_host_disp_snoop_method(struct vgsp_host_video_dev *hdev,
					struct vgsp_host_disp_chan *ch,
					u32 addr, u32 val)
{
	u32 m_dma = ch->is_core ? VGSP_HOST_DISP_M_CORE_DMA :
				  VGSP_HOST_DISP_M_WIN_DMA;
	u32 m_ctrl = ch->is_core ? VGSP_HOST_DISP_M_CORE_CTRL :
				   VGSP_HOST_DISP_M_WIN_CTRL;

	if (addr == m_dma) {
		if (val != ch->notif_handle) {
			ch->notif_group_valid = false;
			ch->notif_finished_mask = 0;
		}
		ch->notif_handle = val;
		if (val) {
			u64 pa = 0;
			u32 target = 0;

			if (vgsp_host_disp_lookup_ctxdma(hdev, val, &pa,
							 &target)) {
				if (target == 1U) {
					u64 base = pa & ~0xfffULL;

					if (!ch->notif_is_vidmem ||
					    ch->notif_base_pa != base) {
						ch->notif_base_pa = base;
						ch->notif_is_vidmem = true;
						ch->notif_last_inited = false;
					}
				} else {
					ch->notif_is_vidmem = false;
					ch->notif_base_pa = 0;
					ch->notif_last_inited = false;
				}
			}
		}
		return;
	}
	if (addr == m_ctrl) {
		u32 old_group = ((ch->notif_ctrl >> 4) & 0xffU) & ~3U;
		u32 new_group = ((val >> 4) & 0xffU) & ~3U;

		if (!val || old_group != new_group) {
			ch->notif_group_valid = false;
			ch->notif_finished_mask = 0;
		}
		ch->notif_ctrl = val;
		return;
	}
	if (addr == VGSP_HOST_DISP_M_UPDATE) {
		bool awaken = ch->notif_handle != 0 &&
			      (ch->notif_ctrl & 1U) != 0 &&
			      (!ch->is_core || (ch->notif_ctrl & BIT(12)) != 0);

		if (awaken) {
			u64 pa = 0;
			u32 target = 0;
			u32 off_b = ((ch->notif_ctrl >> 4) & 0xffU) * 16U;

			ch->awaken_pending = true;
			ch->awaken_armed_jiffies = jiffies;
			ch->awaken_has_pa = vgsp_host_disp_lookup_ctxdma(
				hdev, ch->notif_handle, &pa, &target);
			if (ch->awaken_has_pa) {
				ch->awaken_pa = pa + off_b;
				ch->awaken_target = target;
				if (target == 1U) {
					u64 base = pa & ~0xfffULL;

					if (!ch->notif_is_vidmem ||
					    ch->notif_base_pa != base) {
						ch->notif_base_pa = base;
						ch->notif_is_vidmem = true;
						ch->notif_last_inited = false;
					}
				} else {
					ch->notif_is_vidmem = false;
					ch->notif_base_pa = 0;
					ch->notif_last_inited = false;
				}
			}
		}
	}
}

static void vgsp_host_disp_parse_pb(struct vgsp_host_video_dev *hdev,
				    struct vgsp_host_disp_chan *ch,
				    u32 cur_get)
{
	const u8 *pb = hdev->disp_pb_buf;
	u32 off = ch->last_get;
	u32 steps = 0;

	while (off != cur_get && steps++ < 1024U) {
		u32 hdr, op, count, addr, k;

		if ((off & 3U) || off + 4U > 4096U)
			break;
		hdr = vgsp_get_le32(pb + off);
		op = hdr >> 29;
		count = (hdr >> 18) & 0x3ffU;
		addr = ((hdr >> 2) & 0x3fffU) << 2;

		switch (op) {
		case 0U:
		case 5U:
			if (!count || count > 0x400U ||
			    off + 4U + count * 4U > 4096U) {
				off += 4U;
				break;
			}
			for (k = 0; k < count; k++)
				vgsp_host_disp_snoop_method(
					hdev, ch, addr + 4U * k,
					vgsp_get_le32(pb + off + 4U + 4U * k));
			off += 4U + count * 4U;
			break;
		case 2U:
			if (!count || count > 0x400U ||
			    off + 4U + count * 4U > 4096U) {
				off += 4U;
				break;
			}
			for (k = 0; k < count; k++)
				vgsp_host_disp_snoop_method(
					hdev, ch, addr,
					vgsp_get_le32(pb + off + 4U + 4U * k));
			off += 4U + count * 4U;
			break;
		case 1U:
			off = hdr & 0xffcU;
			break;
		default:
			off += 4U;
			break;
		}
	}
}

static u64 vgsp_host_hash_stripe(const u8 *buf, u32 len)
{
	const u64 *p = (const u64 *)buf;
	u32 n = len >> 3;
	u64 h0 = 0x9e3779b97f4a7c15ULL;
	u64 h1 = 0xbf58476d1ce4e5b9ULL;
	u64 h2 = 0x94d049bb133111ebULL;
	u64 h3 = 0x517cc1b727220a95ULL;
	u32 i;

	for (i = 0; i + 4U <= n; i += 4U) {
		h0 = (h0 ^ p[i + 0]) * 0x100000001b3ULL;
		h1 = (h1 ^ p[i + 1]) * 0x100000001b3ULL;
		h2 = (h2 ^ p[i + 2]) * 0x100000001b3ULL;
		h3 = (h3 ^ p[i + 3]) * 0x100000001b3ULL;
	}
	for (; i < n; i++)
		h0 = (h0 ^ p[i]) * 0x100000001b3ULL;

	return h0 ^ rol64(h1, 17) ^ rol64(h2, 31) ^ rol64(h3, 47);
}

static bool vgsp_host_is_notif_buf(struct vgsp_host_video_dev *hdev,
				   u64 base, u64 size)
{
	unsigned long flags;
	unsigned int i;
	bool hit = false;

	spin_lock_irqsave(&hdev->disp_chan_lock, flags);
	for (i = 0; i < VGSP_HOST_DISP_MAX_CHANS; i++) {
		const struct vgsp_host_disp_chan *ch = &hdev->disp_chans[i];

		if (ch->valid && ch->notif_is_vidmem &&
		    ch->notif_base_pa < base + size &&
		    ch->notif_base_pa + PAGE_SIZE > base) {
			hit = true;
			break;
		}
	}
	spin_unlock_irqrestore(&hdev->disp_chan_lock, flags);
	return hit;
}

/*
 * Mirror active host NV_UDISP scanout/cursor surfaces whose authoritative copy
 * resides in vgpu->bars[1].vaddr (offsets below gsp_phys_gddr6_min_off() or
 * CPU-written SYSMEM blocks not yet promoted to GDDR6) into the host client's
 * physical GDDR6 partition via per-stripe 64-bit hash diff + CE DMA.
 *
 * Surfaces already promoted to GDDR6_BLK_GDDR6 (>= min_off) are skipped so
 * GPU-rendered frames stay zero-copy in physical GDDR6, and active VIDMEM
 * NV_PDISP notifier pages are skipped so CPU->FB mirroring never clobbers
 * hardware-written BEGUN/FINISHED flip notifiers.
 */
static void vgsp_host_sync_scanout_to_gddr6(struct nv_vgpu_device *vgpu,
					    bool force)
{
	struct vgsp_host_video_dev *hdev;
	u64 min_off, fb_sz, now_ns;
	u8 *fb;
	unsigned int bi;

	if (!vgpu || !vgpu->is_host_client || vgpu->is_gb10b)
		return;
	hdev = vgpu->host_priv;
	if (!hdev || !READ_ONCE(hdev->active) || !hdev->scanout_hash_pool ||
	    !vgpu->bars[1].vaddr || !READ_ONCE(vgpu->gddr6_slice_valid))
		return;

	now_ns = ktime_get_ns();
	if (READ_ONCE(hdev->scanout_sync_ns)) {
		u64 min_gap = force ? 2000000ULL : 14000000ULL;

		if (now_ns - READ_ONCE(hdev->scanout_sync_ns) < min_gap)
			return;
	}
	WRITE_ONCE(hdev->scanout_sync_ns, now_ns);

	min_off = gsp_phys_gddr6_min_off(vgpu);
	fb_sz = nv_vgpu_fb_emul_size(vgpu);
	fb = (u8 *)vgpu->bars[1].vaddr;

	mutex_lock(&hdev->scanout_lock);
	for (bi = 0; bi < VGSP_HOST_MAX_SCANOUT_BUFS; bi++) {
		struct vgsp_host_scanout_buf *sb = &hdev->scanout_bufs[bi];
		u64 run_off = 0;
		u32 run_len = 0;
		u32 k;
		bool buf_dirty = false;

		if (!sb->valid || !sb->stripe_hash || !sb->n_stripes ||
		    sb->base + sb->size > fb_sz ||
		    vgsp_host_is_notif_buf(hdev, sb->base, sb->size))
			continue;

		/*
		 * Inactive historical scanout surfaces (unchanged for >= 8
		 * sync passes) are re-checked every 8th tick (~128 ms) rather
		 * than hashing all inactive 15 MiB buffers at 60 Hz.
		 */
		if (sb->inited && sb->unchanged_streak >= 8U) {
			sb->unchanged_streak++;
			if ((sb->unchanged_streak & 7U) != 0U)
				continue;
		}

		for (k = 0; k < sb->n_stripes; k++) {
			u64 s_off = sb->base +
				((u64)k << VGSP_HOST_SCANOUT_STRIPE_SHIFT);
			u32 s_len = (u32)min_t(u64,
					       VGSP_HOST_SCANOUT_STRIPE_SIZE,
					       sb->base + sb->size - s_off);
			u64 hash;
			bool in_gddr6 = (s_off + s_len > min_off) &&
				gsp_phys_verbatim_fb_needs_sysmem(vgpu, s_off,
								  s_len, false);

			if (in_gddr6) {
				if (run_len) {
					if (!gsp_phys_gddr6_copy_to_fb(
							vgpu->gddr6_slice_off,
							vgpu->gddr6_slice_bytes,
							run_off, fb + run_off,
							run_len)) {
						atomic64_inc(&hdev->scanout_sync_ops);
						atomic64_add(run_len,
							     &hdev->scanout_sync_bytes);
					}
					run_len = 0;
				}
				continue;
			}

			hash = vgsp_host_hash_stripe(fb + s_off, s_len);
			if (!sb->inited || hash != sb->stripe_hash[k]) {
				buf_dirty = true;
				sb->stripe_hash[k] = hash;
				if (!run_len) {
					run_off = s_off;
					run_len = s_len;
				} else if (run_off + run_len == s_off &&
					   run_len + s_len <= (4096U << 10)) {
					run_len += s_len;
				} else {
					if (!gsp_phys_gddr6_copy_to_fb(
							vgpu->gddr6_slice_off,
							vgpu->gddr6_slice_bytes,
							run_off, fb + run_off,
							run_len)) {
						atomic64_inc(&hdev->scanout_sync_ops);
						atomic64_add(run_len,
							     &hdev->scanout_sync_bytes);
					}
					run_off = s_off;
					run_len = s_len;
				}
			} else if (run_len) {
				if (!gsp_phys_gddr6_copy_to_fb(
						vgpu->gddr6_slice_off,
						vgpu->gddr6_slice_bytes,
						run_off, fb + run_off,
						run_len)) {
					atomic64_inc(&hdev->scanout_sync_ops);
					atomic64_add(run_len,
						     &hdev->scanout_sync_bytes);
				}
				run_len = 0;
			}
		}

		if (run_len) {
			if (!gsp_phys_gddr6_copy_to_fb(
					vgpu->gddr6_slice_off,
					vgpu->gddr6_slice_bytes,
					run_off, fb + run_off, run_len)) {
				atomic64_inc(&hdev->scanout_sync_ops);
				atomic64_add(run_len,
					     &hdev->scanout_sync_bytes);
			}
		}
		if (buf_dirty || !sb->inited)
			sb->unchanged_streak = 0U;
		else if (sb->unchanged_streak < 8U)
			sb->unchanged_streak++;
		sb->inited = true;
	}
	mutex_unlock(&hdev->scanout_lock);
}

static void vgsp_host_scanout_work_fn(struct work_struct *work)
{
	struct vgsp_host_video_dev *hdev =
		container_of(work, struct vgsp_host_video_dev, scanout_work);
	bool force = atomic_xchg(&hdev->scanout_force, 0) != 0;

	if (!READ_ONCE(hdev->active) || !hdev->vgpu)
		return;
	vgsp_host_sync_scanout_to_gddr6(hdev->vgpu, force);
}

static void vgsp_host_schedule_scanout_sync(struct vgsp_host_video_dev *hdev,
					    struct nv_vgpu_device *vgpu,
					    bool force)
{
	u64 now_ns = ktime_get_ns();

	if (!hdev || !READ_ONCE(hdev->active) || !hdev->scanout_hash_pool ||
	    !vgpu->bars[1].vaddr || !READ_ONCE(vgpu->gddr6_slice_valid))
		return;

	if (READ_ONCE(hdev->scanout_sync_ns)) {
		u64 min_gap = force ? 2000000ULL : 14000000ULL;

		if (now_ns - READ_ONCE(hdev->scanout_sync_ns) < min_gap)
			return;
	}
	if (force)
		atomic_set(&hdev->scanout_force, 1);

	if (hdev->scanout_wq)
		queue_work(hdev->scanout_wq, &hdev->scanout_work);
	else
		vgsp_host_sync_scanout_to_gddr6(vgpu, force);
}

static bool vgsp_host_notif_done(bool is_core, u32 nword)
{
	u32 status = nword & 0xc0000000U;

	/*
	 * NV_DISP_NOTIFIER__0_STATUS (bits 31:30):
	 *   0 = NOT_BEGUN (0x00000000)
	 *   1 = BEGUN     (0x40000000)
	 *   2 = FINISHED  (0x80000000)
	 *
	 * Core channel (C57D) completion notifiers transition directly to
	 * STATUS_FINISHED. Window channel (C57E) flip notifiers transition to
	 * STATUS_BEGUN (and raise WRITE_AWAKEN) when the flip latches onto
	 * scanout; the slot only reaches STATUS_FINISHED after a subsequent
	 * flip replaces it, so waiting for STATUS_FINISHED on a window channel
	 * never matches the active flip slot.
	 */
	if (is_core)
		return status == 0x80000000U;
	return status == 0x40000000U || status == 0x80000000U;
}

/*
 * Mirror hardware-written VIDMEM NV_PDISP completion notifiers (e.g. Xorg
 * headSurface / Reverse PRIME 4-slot round-robin notifiers in physical GDDR6)
 * back into vgpu->bars[1].vaddr so userspace sees STATUS_BEGUN/FINISHED on the
 * completed slot before the channel flip event fires.
 */
static bool vgsp_host_poll_vidmem_notif(struct vgsp_host_video_dev *hdev,
					struct nv_vgpu_device *vgpu,
					unsigned int idx,
					struct vgsp_host_disp_chan *ch,
					bool force_poll, bool *changed_out)
{
	u8 *last_pg, *dst_pg;
	bool saw_done = false;
	bool read_ok = false;
	bool copied = false;
	u32 j;

	u64 now_ns = ktime_get_ns();

	if (!ch->awaken_pending && !force_poll &&
	    ch->notif_poll_ns && now_ns - ch->notif_poll_ns < 1000000ULL)
		return false;

	last_pg = hdev->disp_notif_last + idx * PAGE_SIZE;
	dst_pg = (u8 *)vgpu->bars[1].vaddr + ch->notif_base_pa;
	ch->notif_poll_ns = now_ns;
	if (!ch->notif_last_inited) {
		memcpy(last_pg, dst_pg, PAGE_SIZE);
		ch->notif_last_inited = true;
	}
	*changed_out = true;

	if (!gsp_phys_gddr6_copy_from_fb(vgpu->gddr6_slice_off,
					 vgpu->gddr6_slice_bytes,
					 ch->notif_base_pa,
					 hdev->disp_notif_cur, PAGE_SIZE)) {
		read_ok = true;
		for (j = 0; j < PAGE_SIZE; j += 16U) {
			u8 *cs = hdev->disp_notif_cur + j;
			u8 *ls = last_pg + j;

			if (memcmp(cs, ls, 16) == 0)
				continue;
			memcpy(dst_pg + j, cs, 16);
			memcpy(ls, cs, 16);
			copied = true;
			if (vgsp_host_notif_done(ch->is_core,
						 vgsp_get_le32(cs)))
				saw_done = true;
		}
		if (!saw_done && ch->awaken_pending && ch->awaken_has_pa &&
		    ch->awaken_pa >= ch->notif_base_pa &&
		    ch->awaken_pa + 4ULL <= ch->notif_base_pa + PAGE_SIZE) {
			u32 aoff = (u32)(ch->awaken_pa - ch->notif_base_pa);

			if (vgsp_host_notif_done(ch->is_core,
						 vgsp_get_le32(hdev->disp_notif_cur + aoff)))
				saw_done = true;
		}
		if (copied)
			/* Order notifier copy before posting flip event. */
			smp_wmb();
	}

	if (saw_done) {
		ch->awaken_pending = false;
		return true;
	}
	if (ch->awaken_pending && !read_ok &&
	    time_after(jiffies, ch->awaken_armed_jiffies +
				msecs_to_jiffies(40))) {
		ch->awaken_pending = false;
		return true;
	}
	return false;
}

/*
 * Window-channel completion notifier group (four 16-byte slots in one
 * 64-byte group). The EVO window channel marks a slot FINISHED only when
 * the next flip replaces it, and the X driver's headSurface handler scans
 * for FINISHED slots (resetting each one it consumes). Poll the group and
 * report every new FINISHED transition regardless of whether the UPDATE
 * method was parsed in time, so a missed ring wrap can never stall the
 * 60 Hz Reverse PRIME flip loop.
 */
static bool vgsp_host_poll_notif_slots(struct vgsp_host_video_dev *hdev,
				       struct vgsp_host_disp_chan *ch,
				       bool *changed)
{
	u8 slots[64];
	bool fire = false;
	u32 s;

	if (!ch->notif_group_valid) {
		u64 pa = 0;
		u32 target = 0;
		u32 off_b;

		if (!ch->notif_handle || !ch->notif_ctrl)
			return false;
		if (!vgsp_host_disp_lookup_ctxdma(hdev, ch->notif_handle,
						   &pa, &target))
			return false;
		if (target != 2U && target != 3U)
			return false;
		off_b = ((ch->notif_ctrl >> 4) & 0xffU) * 16U;
		ch->notif_group_pa = pa + (off_b & ~0x3fU);
		ch->notif_group_valid = true;
		ch->awaken_has_pa = true;
		ch->awaken_pa = pa + off_b;
		ch->awaken_target = target;
		*changed = true;
	}

	{
		u64 now_ns = ktime_get_ns();

		if (ch->notif_group_ns && now_ns - ch->notif_group_ns < 250000ULL)
			return false;
		ch->notif_group_ns = now_ns;
	}
	*changed = true;

	if (vgsp_host_mem_rw(ch->notif_group_pa, slots, sizeof(slots), false))
		return false;

	for (s = 0; s < 4U; s++) {
		u32 w = vgsp_get_le32(slots + s * 16U);
		u32 status = w & 0xc0000000U;

		if (status == 0x80000000U) {
			if (!(ch->notif_finished_mask & BIT(s))) {
				ch->notif_finished_mask |= BIT(s);
				*changed = true;
				fire = true;
			}
		} else if (status == 0U &&
			   (ch->notif_finished_mask & BIT(s))) {
			ch->notif_finished_mask &= ~BIT(s);
			*changed = true;
		}
	}
	return fire;
}

void vgsp_host_poll_disp_events(struct nv_vgpu_device *vgpu)
{
	struct vgsp_host_video_dev *hdev;
	unsigned int i;
	bool any_update = false;

	if (!vgpu || !vgpu->is_host_client || vgpu->is_gb10b)
		return;
	hdev = vgpu->host_priv;
	if (!hdev || !READ_ONCE(hdev->active) || !hdev->pdisp_iomap ||
	    !hdev->disp_pb_buf)
		return;

	for (i = 0; i < VGSP_HOST_DISP_MAX_CHANS; i++) {
		struct vgsp_host_disp_chan ch;
		unsigned long flags;
		u32 cur_get;
		bool fire_now = false;
		bool changed = false;

		spin_lock_irqsave(&hdev->disp_chan_lock, flags);
		ch = hdev->disp_chans[i];
		spin_unlock_irqrestore(&hdev->disp_chan_lock, flags);

		if (!ch.valid || !ch.host_handle || !ch.pb_pa ||
		    ch.ctl_off < VGSP_HOST_PDISP_BASE ||
		    ch.ctl_off + 0x10U > VGSP_HOST_PDISP_END)
			continue;

		cur_get = readl(hdev->pdisp_iomap +
				(ch.ctl_off - VGSP_HOST_PDISP_BASE) +
				VGSP_HOST_UDISP_REG_GET) & 0xffcU;

		if (cur_get != ch.last_get) {
			int rrc = -EINVAL;

			if (ch.pb_addr_space == 2U /* ADDR_FBMEM */) {
				if (vgpu->bars[1].vaddr &&
				    ch.pb_pa + 4096ULL <= nv_vgpu_fb_emul_size(vgpu)) {
					memcpy(hdev->disp_pb_buf,
					       (u8 *)vgpu->bars[1].vaddr + ch.pb_pa,
					       4096);
					rrc = 0;
				}
			} else {
				rrc = vgsp_host_mem_rw(ch.pb_pa,
						       hdev->disp_pb_buf,
						       4096, false);
			}

			if (!rrc)
				vgsp_host_disp_parse_pb(hdev, &ch, cur_get);
			ch.last_get = cur_get;
			changed = true;
			any_update = true;

			/*
			 * Publish notif_is_vidmem/notif_base_pa immediately so
			 * the scanout sync below cannot clobber the channel's
			 * hardware-written VIDMEM notifier page in GDDR6.
			 */
			spin_lock_irqsave(&hdev->disp_chan_lock, flags);
			if (hdev->disp_chans[i].valid &&
			    hdev->disp_chans[i].gen == ch.gen)
				hdev->disp_chans[i] = ch;
			spin_unlock_irqrestore(&hdev->disp_chan_lock, flags);
		}

		if (ch.notif_is_vidmem && hdev->disp_notif_cur &&
		    hdev->disp_notif_last && vgpu->bars[1].vaddr &&
		    READ_ONCE(vgpu->gddr6_slice_valid) &&
		    ch.notif_base_pa + PAGE_SIZE <= nv_vgpu_fb_emul_size(vgpu)) {
			if (vgsp_host_poll_vidmem_notif(hdev, vgpu, i, &ch,
							changed, &changed))
				fire_now = true;
		} else if (!ch.is_core && ch.notif_handle) {
			if (vgsp_host_poll_notif_slots(hdev, &ch, &changed))
				fire_now = true;
		} else if (ch.awaken_pending) {
			bool ready = false;
			bool read_ok = false;
			u32 nword = 0;

			if (!ch.awaken_has_pa && ch.notif_handle) {
				u64 pa = 0;
				u32 target = 0;
				u32 off_b = ((ch.notif_ctrl >> 4) & 0xffU) * 16U;

				if (vgsp_host_disp_lookup_ctxdma(hdev,
								 ch.notif_handle,
								 &pa, &target)) {
					ch.awaken_has_pa = true;
					ch.awaken_pa = pa + off_b;
					ch.awaken_target = target;
					if (target == 1U) {
						ch.notif_base_pa = pa & ~0xfffULL;
						ch.notif_is_vidmem = true;
						ch.notif_last_inited = false;
					}
					changed = true;
				}
			}

			if (ch.awaken_has_pa &&
			    (ch.awaken_target == 2U || ch.awaken_target == 3U) &&
			    !vgsp_host_mem_rw(ch.awaken_pa, &nword,
					      sizeof(nword), false)) {
				read_ok = true;
				if (vgsp_host_notif_done(ch.is_core, nword))
					ready = true;
			}

			/*
			 * Only apply the fallback timer when the notifier word
			 * could not be read. Firing prematurely while hardware
			 * still shows STATUS_NOT_BEGUN clears awaken_pending
			 * before the real flip latches (e.g. during a >25 ms
			 * 3-OS GPU stall), leaving Xorg permanently waiting for
			 * NVKMS_EVENT_TYPE_FLIP_OCCURRED.
			 */
			if (!ready && !read_ok &&
			    time_after(jiffies, ch.awaken_armed_jiffies +
						msecs_to_jiffies(25)))
				ready = true;

			if (ready) {
				ch.awaken_pending = false;
				fire_now = true;
				changed = true;
			}
		}
		if (!fire_now && ch.post_retry &&
		    time_after_eq(jiffies, ch.post_retry_at)) {
			ch.post_retry = false;
			fire_now = true;
			changed = true;
		}

		if (fire_now) {
			int rc = gsp_rm_post_channel_event_force_strict(
				vgpu, ch.host_handle);

			if (!rc) {
				ch.post_retries = 0;
				atomic64_inc(&hdev->disp_flip_events);
			} else if (ch.post_retries < 5U) {
				ch.post_retries++;
				ch.post_retry = true;
				ch.post_retry_at = jiffies +
						   msecs_to_jiffies(20);
				changed = true;
			}
		}

		if (changed) {
			spin_lock_irqsave(&hdev->disp_chan_lock, flags);
			if (hdev->disp_chans[i].valid &&
			    hdev->disp_chans[i].gen == ch.gen)
				hdev->disp_chans[i] = ch;
			spin_unlock_irqrestore(&hdev->disp_chan_lock, flags);
		}
	}

	/* Coalesced flip / periodic (~60 Hz) dirty-stripe mirror for scanout. */
	vgsp_host_schedule_scanout_sync(hdev, vgpu, any_update);
}

static bool vgsp_host_pdisp_intr_pending(struct vgsp_host_video_dev *hdev,
					 bool *awaken_out)
{
	u32 disp, ctrl, h;
	bool pending = false;

	if (awaken_out)
		*awaken_out = false;
	if (!hdev || !hdev->pdisp_iomap || !READ_ONCE(hdev->active))
		return false;

	disp = readl(hdev->pdisp_iomap +
		     (VGSP_HOST_PDISP_INTR_DISPATCH - VGSP_HOST_PDISP_BASE));
	for (h = 0; h < 4U; h++) {
		u32 en, st;

		if (!(disp & BIT(h)))
			continue;
		en = readl(hdev->pdisp_iomap +
			   (VGSP_HOST_PDISP_EN_HEAD_BASE - VGSP_HOST_PDISP_BASE) +
			   h * 4U);
		st = readl(hdev->pdisp_iomap +
			   (VGSP_HOST_PDISP_STAT_HEAD_BASE - VGSP_HOST_PDISP_BASE) +
			   h * 4U);
		if ((en & st) & VGSP_HOST_PDISP_HEAD_INTR_MASK) {
			pending = true;
			break;
		}
	}

	ctrl = readl(hdev->pdisp_iomap +
		     (VGSP_HOST_PDISP_STAT_CTRL_DISP - VGSP_HOST_PDISP_BASE));
	if (ctrl & VGSP_HOST_PDISP_CTRL_INTR_MASK) {
		pending = true;
		if (awaken_out && (ctrl & BIT(8)))
			*awaken_out = true;
	}

	return pending;
}

static void vgsp_host_disp_clear_leaf_locked(struct vgsp_host_video_dev *hdev,
					     struct nv_vgpu_bar_emul_ctx *bctx)
{
	const u32 disp_vec = VGSP_HOST_DISP_INTR_VECTOR;
	const u32 leaf_idx = disp_vec / 32U;
	const u32 leaf_bit = disp_vec % 32U;
	const u32 subtree = disp_vec / 64U;
	u32 *leaf, *top;

	leaf = (u32 *)((u8 *)bctx->bar0_shadow + GSP_EMU_REG_CPU_INTR_LEAF_BASE);
	top = (u32 *)((u8 *)bctx->bar0_shadow + GSP_EMU_REG_CPU_INTR_TOP_BASE);
	leaf[leaf_idx] &= ~(1U << leaf_bit);
	if (!(leaf[subtree * 2U] | leaf[subtree * 2U + 1U]))
		top[subtree >> 5] &= ~(1U << (subtree & 31U));
	hdev->disp_irq_asserted = false;
	/* Order LEAF/TOP clear before releasing shadow_lock / returning. */
	smp_wmb();
}

void vgsp_host_poll_vblank(struct nv_vgpu_device *vgpu)
{
	struct vgsp_host_video_dev *hdev;
	struct nv_vgpu_bar_emul_ctx *bctx;
	unsigned long flags;
	bool awaken = false;
	bool should_fire = false;
	const u32 disp_vec = VGSP_HOST_DISP_INTR_VECTOR;
	const u32 leaf_idx = disp_vec / 32U;
	const u32 leaf_bit = disp_vec % 32U;
	const u32 subtree = disp_vec / 64U;

	if (!vgpu || !vgpu->is_host_client || vgpu->is_gb10b)
		return;
	hdev = vgpu->host_priv;
	bctx = vgpu->bar_emul_ctx;
	if (!hdev || !bctx || !bctx->bar0_shadow ||
	    !READ_ONCE(hdev->active) || !READ_ONCE(hdev->msi_enabled) ||
	    !hdev->pdisp_iomap ||
	    bctx->bar0_shadow_size < GSP_EMU_REG_CPU_INTR_TOP_BASE + 32U)
		return;

	if (!vgsp_host_pdisp_intr_pending(hdev, &awaken)) {
		if (READ_ONCE(hdev->disp_irq_asserted)) {
			spin_lock_irqsave(&bctx->shadow_lock, flags);
			if (hdev->disp_irq_asserted)
				vgsp_host_disp_clear_leaf_locked(hdev, bctx);
			spin_unlock_irqrestore(&bctx->shadow_lock, flags);
		}
		return;
	}

	spin_lock_irqsave(&bctx->shadow_lock, flags);
	if (hdev->intr_leaf_en[leaf_idx] & (1U << leaf_bit)) {
		u32 *leaf = (u32 *)((u8 *)bctx->bar0_shadow +
				    GSP_EMU_REG_CPU_INTR_LEAF_BASE);
		u32 *top = (u32 *)((u8 *)bctx->bar0_shadow +
				   GSP_EMU_REG_CPU_INTR_TOP_BASE);

		u64 now_ns = ktime_get_ns();

		if (!hdev->disp_irq_asserted ||
		    now_ns - hdev->disp_irq_last_ns >= 8000000ULL) {
			leaf[leaf_idx] |= (1U << leaf_bit);
			top[subtree >> 5] |= (1U << (subtree & 31U));
			hdev->disp_irq_asserted = true;
			hdev->disp_irq_last_ns = now_ns;
			/* Order LEAF/TOP publish before injecting MSI. */
			smp_wmb();
			should_fire = true;
		}
	}
	spin_unlock_irqrestore(&bctx->shadow_lock, flags);

	if (should_fire) {
		atomic64_inc(&hdev->disp_vblank_irqs);
		if (awaken)
			atomic64_inc(&hdev->disp_awaken_irqs);
		vgsp_host_inject_irq(vgpu);
	}
}

void vgsp_host_vgpu_put(struct nv_vgpu_device *vgpu)
{
	struct vgsp_host_video_dev *hdev;

	if (!vgpu || !vgpu->is_host_client)
		return;
	hdev = vgpu->host_priv;
	if (!hdev)
		return;
	if (atomic_dec_and_test(&hdev->vgpu_users))
		wake_up_all(&hdev->vgpu_users_wq);
}

bool vgsp_host_video_enabled(void)
{
	return (vgsp_host_video_param || vgsp_exp_host_video_param) &&
	       gsp_phys_gpu_enabled();
}

bool vgsp_host_disp_passthrough_enabled(void)
{
	return vgsp_host_video_enabled() && vgsp_host_disp_pt_active();
}

resource_size_t vgsp_host_video_bar1_reserve_len(struct pci_dev *phys_pdev)
{
	resource_size_t bar1_len;

	if (!vgsp_exp_host_video_enabled() || !phys_pdev)
		return 0;

	bar1_len = pci_resource_len(phys_pdev, 1);
	if (bar1_len < (32ULL << 20))
		return 0;

	/* Reserve lower half of physical BAR1 (power-of-two, >= 16 MiB) for host. */
	return rounddown_pow_of_two(bar1_len >> 1);
}

/*
 * ============================================================
 * 1. Direct Host Physical RAM Accessor + Physical-GPU DMA Proxy
 * ============================================================
 */

static struct device *vgsp_host_phys_dma_dev(void)
{
	struct vgsp_host_video_dev *hdev = READ_ONCE(g_host_dev);

	return (hdev && hdev->phys_pdev) ? &hdev->phys_pdev->dev : NULL;
}

static void *vgsp_dma_alloc(struct device *dev, size_t size,
			    dma_addr_t *dma_handle, gfp_t gfp,
			    unsigned long attrs)
{
	struct device *pdev = vgsp_host_phys_dma_dev();

	if (!pdev)
		return NULL;
	return dma_alloc_attrs(pdev, size, dma_handle, gfp, attrs);
}

static void vgsp_dma_free(struct device *dev, size_t size, void *vaddr,
			  dma_addr_t dma_handle, unsigned long attrs)
{
	struct device *pdev = vgsp_host_phys_dma_dev();

	if (pdev)
		dma_free_attrs(pdev, size, vaddr, dma_handle, attrs);
}

#ifdef VGSP_HAVE_DMA_MAP_PHYS
static dma_addr_t vgsp_dma_map_phys(struct device *dev, phys_addr_t phys,
				    size_t size, enum dma_data_direction dir,
				    unsigned long attrs)
{
	struct device *pdev = vgsp_host_phys_dma_dev();

	if (!pdev)
		return DMA_MAPPING_ERROR;
	if (!pfn_valid(phys >> PAGE_SHIFT))
		return dma_map_resource(pdev, phys, size, dir, attrs);
	return dma_map_page_attrs(pdev, pfn_to_page(phys >> PAGE_SHIFT),
				  phys & ~PAGE_MASK, size, dir, attrs);
}

static void vgsp_dma_unmap_phys(struct device *dev, dma_addr_t addr,
				size_t size, enum dma_data_direction dir,
				unsigned long attrs)
{
	struct device *pdev = vgsp_host_phys_dma_dev();

	if (pdev)
		dma_unmap_page_attrs(pdev, addr, size, dir, attrs);
}
#else
static dma_addr_t vgsp_dma_map_page(struct device *dev, struct page *page,
				    unsigned long offset, size_t size,
				    enum dma_data_direction dir,
				    unsigned long attrs)
{
	struct device *pdev = vgsp_host_phys_dma_dev();

	if (!pdev)
		return DMA_MAPPING_ERROR;
	return dma_map_page_attrs(pdev, page, offset, size, dir, attrs);
}

static void vgsp_dma_unmap_page(struct device *dev, dma_addr_t addr,
				size_t size, enum dma_data_direction dir,
				unsigned long attrs)
{
	struct device *pdev = vgsp_host_phys_dma_dev();

	if (pdev)
		dma_unmap_page_attrs(pdev, addr, size, dir, attrs);
}
#endif

static int vgsp_dma_map_sg(struct device *dev, struct scatterlist *sg,
			   int nents, enum dma_data_direction dir,
			   unsigned long attrs)
{
	struct device *pdev = vgsp_host_phys_dma_dev();

	if (!pdev)
		return 0;
	return dma_map_sg_attrs(pdev, sg, nents, dir, attrs);
}

static void vgsp_dma_unmap_sg(struct device *dev, struct scatterlist *sg,
			      int nents, enum dma_data_direction dir,
			      unsigned long attrs)
{
	struct device *pdev = vgsp_host_phys_dma_dev();

	if (pdev)
		dma_unmap_sg_attrs(pdev, sg, nents, dir, attrs);
}

static void vgsp_dma_sync_single_for_cpu(struct device *dev, dma_addr_t addr,
					 size_t size,
					 enum dma_data_direction dir)
{
	struct device *pdev = vgsp_host_phys_dma_dev();

	if (pdev)
		dma_sync_single_for_cpu(pdev, addr, size, dir);
}

static void vgsp_dma_sync_single_for_device(struct device *dev, dma_addr_t addr,
					    size_t size,
					    enum dma_data_direction dir)
{
	struct device *pdev = vgsp_host_phys_dma_dev();

	if (pdev)
		dma_sync_single_for_device(pdev, addr, size, dir);
}

static void vgsp_dma_sync_sg_for_cpu(struct device *dev, struct scatterlist *sg,
				     int nents, enum dma_data_direction dir)
{
	struct device *pdev = vgsp_host_phys_dma_dev();

	if (pdev)
		dma_sync_sg_for_cpu(pdev, sg, nents, dir);
}

static void vgsp_dma_sync_sg_for_device(struct device *dev,
					struct scatterlist *sg, int nents,
					enum dma_data_direction dir)
{
	struct device *pdev = vgsp_host_phys_dma_dev();

	if (pdev)
		dma_sync_sg_for_device(pdev, sg, nents, dir);
}

static int vgsp_dma_supported(struct device *dev, u64 mask)
{
	return 1;
}

static const struct dma_map_ops vgsp_host_dma_ops = {
	.alloc			= vgsp_dma_alloc,
	.free			= vgsp_dma_free,
#ifdef VGSP_HAVE_DMA_MAP_PHYS
	.map_phys		= vgsp_dma_map_phys,
	.unmap_phys		= vgsp_dma_unmap_phys,
#else
	.map_page		= vgsp_dma_map_page,
	.unmap_page		= vgsp_dma_unmap_page,
#endif
	.map_sg			= vgsp_dma_map_sg,
	.unmap_sg		= vgsp_dma_unmap_sg,
	.sync_single_for_cpu	= vgsp_dma_sync_single_for_cpu,
	.sync_single_for_device	= vgsp_dma_sync_single_for_device,
	.sync_sg_for_cpu	= vgsp_dma_sync_sg_for_cpu,
	.sync_sg_for_device	= vgsp_dma_sync_sg_for_device,
	.dma_supported		= vgsp_dma_supported,
};

int vgsp_host_mem_rw(u64 iova, void *buf, size_t len, bool write)
{
	struct vgsp_host_video_dev *hdev = READ_ONCE(g_host_dev);
	struct iommu_domain *dom = NULL;
	u8 *dst = buf;
	size_t done = 0;

	if (!buf || !len)
		return 0;

	if (hdev && hdev->phys_pdev) {
		dom = iommu_get_domain_for_dev(&hdev->phys_pdev->dev);
		if (dom && dom->type == IOMMU_DOMAIN_IDENTITY)
			dom = NULL;
	}

	while (done < len) {
		u64 cur = iova + done;
		phys_addr_t phys = dom ? iommu_iova_to_phys(dom, cur) : (phys_addr_t)cur;
		unsigned long pfn;
		size_t page_off;
		size_t chunk;
		struct page *pg;
		void *kaddr;

		if (dom && !phys)
			return -EFAULT;

		pfn = (unsigned long)(phys >> PAGE_SHIFT);
		page_off = (size_t)(phys & ~PAGE_MASK);
		chunk = min_t(size_t, len - done, PAGE_SIZE - page_off);

		if (!pfn_valid(pfn))
			return -EFAULT;

		pg = pfn_to_page(pfn);
		if (PageReserved(pg))
			return -EFAULT;

		kaddr = kmap_local_page(pg);
		if (write)
			memcpy((u8 *)kaddr + page_off, dst + done, chunk);
		else
			memcpy(dst + done, (u8 *)kaddr + page_off, chunk);
		kunmap_local(kaddr);

		done += chunk;
	}

	return 0;
}

int vgsp_host_iova_to_hpa(u64 iova, u64 *hpa_out, struct page **page_out)
{
	struct vgsp_host_video_dev *hdev = READ_ONCE(g_host_dev);
	struct iommu_domain *dom = NULL;
	phys_addr_t phys;
	unsigned long pfn;
	struct page *pg;

	if (!hpa_out || !iova)
		return -EINVAL;

	if (hdev && hdev->phys_pdev) {
		dom = iommu_get_domain_for_dev(&hdev->phys_pdev->dev);
		if (dom && dom->type == IOMMU_DOMAIN_IDENTITY)
			dom = NULL;
	}

	phys = dom ? iommu_iova_to_phys(dom, iova) : (phys_addr_t)iova;
	if (!phys)
		return -ENOENT;

	pfn = (unsigned long)(phys >> PAGE_SHIFT);
	if (!pfn_valid(pfn))
		return -ERANGE;

	pg = pfn_to_page(pfn);
	if (PageReserved(pg))
		return -ERANGE;

	if (page_out) {
		/*
		 * nvidia.ko (__GFP_COMP order-N) and imported i915 PRIME
		 * dma-buf folios store their refcount on compound_head(pg);
		 * put_page(pg) symmetrically drops compound_head(pg).
		 */
		if (!get_page_unless_zero(compound_head(pg)))
			return -ENOENT;
		*page_out = pg;
	}
	*hpa_out = (u64)phys;
	return 0;
}

/*
 * ============================================================
 * 2. Software MSI IRQ Domain & Hardirq-Safe Interrupt Delivery
 * ============================================================
 */

static void vgsp_host_irq_work_fn(struct irq_work *work)
{
	struct vgsp_host_video_dev *hdev =
		container_of(work, struct vgsp_host_video_dev, irq_work);
	unsigned int virq = READ_ONCE(hdev->msi_virq);

	if (READ_ONCE(hdev->active) && READ_ONCE(hdev->msi_enabled) && virq) {
		atomic64_inc(&hdev->irq_injections);
		generic_handle_irq(virq);
	}
}

void vgsp_host_inject_irq(struct nv_vgpu_device *vgpu)
{
	struct vgsp_host_video_dev *hdev;

	if (!vgpu || !vgpu->is_host_client)
		return;

	hdev = vgpu->host_priv;
	if (!hdev || !READ_ONCE(hdev->active) || !READ_ONCE(hdev->msi_enabled))
		return;

	irq_work_queue(&hdev->irq_work);
}

static void vgsp_host_msi_irq_enable(struct irq_data *data)
{
	struct vgsp_host_video_dev *hdev = irq_data_get_irq_chip_data(data);

	if (hdev) {
		WRITE_ONCE(hdev->msi_virq, data->irq);
		WRITE_ONCE(hdev->msi_enabled, true);
	}
}

static void vgsp_host_msi_irq_disable(struct irq_data *data)
{
	struct vgsp_host_video_dev *hdev = irq_data_get_irq_chip_data(data);

	if (hdev)
		WRITE_ONCE(hdev->msi_enabled, false);
}

static void vgsp_host_msi_compose_msg(struct irq_data *data,
				      struct msi_msg *msg)
{
	msg->address_lo = 0xfee00000U;
	msg->address_hi = 0;
	msg->data = data->irq;
}

static int vgsp_host_msi_set_affinity(struct irq_data *data,
				      const struct cpumask *dest, bool force)
{
	return -EINVAL;
}

static void vgsp_host_msi_irq_ack(struct irq_data *data)
{
}

static struct irq_chip vgsp_host_msi_chip = {
	.name			= "VGSP-HOST-MSI",
	.irq_ack		= vgsp_host_msi_irq_ack,
	.irq_enable		= vgsp_host_msi_irq_enable,
	.irq_disable		= vgsp_host_msi_irq_disable,
	.irq_mask		= pci_msi_mask_irq,
	.irq_unmask		= pci_msi_unmask_irq,
	.irq_compose_msi_msg	= vgsp_host_msi_compose_msg,
	.irq_set_affinity	= vgsp_host_msi_set_affinity,
};

#ifdef VGSP_HAVE_MSI_PARENT_LIB
static int vgsp_host_parent_alloc(struct irq_domain *domain, unsigned int virq,
				  unsigned int nr_irqs, void *arg)
{
	struct vgsp_host_video_dev *hdev = domain->host_data;
	unsigned int i;

	for (i = 0; i < nr_irqs; i++) {
		irq_domain_set_info(domain, virq + i, i, &vgsp_host_msi_chip,
				    hdev, handle_simple_irq, hdev, NULL);
	}
	if (hdev && nr_irqs > 0) {
		WRITE_ONCE(hdev->msi_virq, virq);
		WRITE_ONCE(hdev->msi_enabled, true);
	}
	return 0;
}

static void vgsp_host_parent_free(struct irq_domain *domain, unsigned int virq,
				  unsigned int nr_irqs)
{
	struct vgsp_host_video_dev *hdev = domain->host_data;

	if (hdev && READ_ONCE(hdev->msi_virq) >= virq &&
	    READ_ONCE(hdev->msi_virq) < virq + nr_irqs) {
		WRITE_ONCE(hdev->msi_enabled, false);
		WRITE_ONCE(hdev->msi_virq, 0);
	}
}

static const struct irq_domain_ops vgsp_host_msi_parent_dom_ops = {
	.select	= msi_lib_irq_domain_select,
	.alloc	= vgsp_host_parent_alloc,
	.free	= vgsp_host_parent_free,
};

static bool vgsp_host_init_dev_msi_info(struct device *dev,
					struct irq_domain *domain,
					struct irq_domain *real_parent,
					struct msi_domain_info *info)
{
	if (!msi_lib_init_dev_msi_info(dev, domain, real_parent, info))
		return false;

	info->flags |= MSI_FLAG_USE_DEF_DOM_OPS | MSI_FLAG_USE_DEF_CHIP_OPS;
	return true;
}

static const struct msi_parent_ops vgsp_host_msi_parent_ops = {
	.supported_flags	= MSI_GENERIC_FLAGS_MASK |
				  MSI_FLAG_MULTI_PCI_MSI |
				  MSI_FLAG_PCI_MSIX,
	.required_flags		= MSI_FLAG_USE_DEF_DOM_OPS |
				  MSI_FLAG_USE_DEF_CHIP_OPS,
	.bus_select_mask	= MATCH_PCI_MSI,
	.prefix			= "VGSP-HOST-",
	.init_dev_msi_info	= vgsp_host_init_dev_msi_info,
};

static int vgsp_host_create_msi_domain(struct vgsp_host_video_dev *hdev)
{
	struct fwnode_handle *fn;
	struct irq_domain_info info = {
		.size		= 32,
		.ops		= &vgsp_host_msi_parent_dom_ops,
		.host_data	= hdev,
	};

	fn = irq_domain_alloc_named_id_fwnode("VGSP-HOST-MSI", hdev->domain_nr);
	if (!fn)
		return -ENODEV;

	info.fwnode = fn;
	hdev->msi_domain = msi_create_parent_irq_domain(&info,
							&vgsp_host_msi_parent_ops);
	if (!hdev->msi_domain) {
		irq_domain_free_fwnode(fn);
		return -ENODEV;
	}
	return 0;
}
#else
static irq_hw_number_t vgsp_host_msi_get_hwirq(struct msi_domain_info *info,
					       msi_alloc_info_t *arg)
{
	return 0;
}

static int vgsp_host_msi_init(struct irq_domain *domain,
			      struct msi_domain_info *info,
			      unsigned int virq, irq_hw_number_t hwirq,
			      msi_alloc_info_t *arg)
{
	struct vgsp_host_video_dev *hdev = info->data;

	irq_domain_set_info(domain, virq, hwirq, info->chip, hdev,
			    handle_simple_irq, hdev, NULL);
	if (hdev) {
		WRITE_ONCE(hdev->msi_virq, virq);
		WRITE_ONCE(hdev->msi_enabled, true);
	}
	return 0;
}

static void vgsp_host_msi_free(struct irq_domain *domain,
			       struct msi_domain_info *info,
			       unsigned int virq)
{
	struct vgsp_host_video_dev *hdev = info->data;

	if (hdev && READ_ONCE(hdev->msi_virq) == virq) {
		WRITE_ONCE(hdev->msi_enabled, false);
		WRITE_ONCE(hdev->msi_virq, 0);
	}
}

static int vgsp_host_msi_prepare(struct irq_domain *domain, struct device *dev,
				 int nvec, msi_alloc_info_t *arg)
{
	memset(arg, 0, sizeof(*arg));
	return 0;
}

static void vgsp_host_msi_set_desc(msi_alloc_info_t *arg,
				   struct msi_desc *desc)
{
	arg->desc = desc;
}

static struct msi_domain_ops vgsp_host_msi_domain_ops = {
	.get_hwirq	= vgsp_host_msi_get_hwirq,
	.msi_init	= vgsp_host_msi_init,
	.msi_free	= vgsp_host_msi_free,
	.msi_prepare	= vgsp_host_msi_prepare,
	.set_desc	= vgsp_host_msi_set_desc,
};

static struct msi_domain_info vgsp_host_msi_domain_info = {
	.flags		= MSI_FLAG_USE_DEF_DOM_OPS | MSI_FLAG_USE_DEF_CHIP_OPS |
			  MSI_FLAG_PCI_MSIX,
	.ops		= &vgsp_host_msi_domain_ops,
	.chip		= &vgsp_host_msi_chip,
};

static int vgsp_host_create_msi_domain(struct vgsp_host_video_dev *hdev)
{
	struct fwnode_handle *fn;

	fn = irq_domain_alloc_named_id_fwnode("VGSP-HOST-MSI", hdev->domain_nr);
	if (!fn)
		return -ENODEV;

	vgsp_host_msi_domain_info.data = hdev;
	hdev->msi_domain = pci_msi_create_irq_domain(fn,
						     &vgsp_host_msi_domain_info,
						     NULL);
	if (!hdev->msi_domain) {
		irq_domain_free_fwnode(fn);
		return -ENODEV;
	}

	return 0;
}
#endif

static void vgsp_host_destroy_msi_domain(struct vgsp_host_video_dev *hdev)
{
	if (hdev->msi_domain) {
		struct fwnode_handle *fn = hdev->msi_domain->fwnode;

		irq_domain_remove(hdev->msi_domain);
		irq_domain_free_fwnode(fn);
		hdev->msi_domain = NULL;
	}
}

/*
 * ============================================================
 * 3. Virtual PCI Config Space & Software PCI Host Bridge
 * ============================================================
 */

static void vgsp_host_cfg_init(struct vgsp_host_video_dev *hdev)
{
	struct pci_dev *pdev = hdev->phys_pdev;
	u8 *c = hdev->cfg;
	u32 bar0_lo = lower_32_bits(hdev->vbar0_res.start);
	u32 bar1_lo = hdev->vbar1_valid ?
		(lower_32_bits(hdev->vbar1_res.start) |
		 PCI_BASE_ADDRESS_MEM_TYPE_64 | PCI_BASE_ADDRESS_MEM_PREFETCH) : 0;
	u32 bar1_hi = hdev->vbar1_valid ? upper_32_bits(hdev->vbar1_res.start) : 0;
	u32 bar3_lo = hdev->vbar3_valid ?
		(lower_32_bits(hdev->vbar3_res.start) |
		 PCI_BASE_ADDRESS_MEM_TYPE_64 | PCI_BASE_ADDRESS_MEM_PREFETCH) : 0;
	u32 bar3_hi = hdev->vbar3_valid ? upper_32_bits(hdev->vbar3_res.start) : 0;

	memset(c, 0, sizeof(hdev->cfg));
	spin_lock_init(&hdev->cfg_lock);

	/* Standard Type-0 PCI Header (cloned IDs, VGA class 0x030000). */
	vgsp_put_le16(pdev->vendor, c + PCI_VENDOR_ID);
	vgsp_put_le16(pdev->device, c + PCI_DEVICE_ID);
	vgsp_put_le16(PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER,
			   c + PCI_COMMAND);
	vgsp_put_le16(PCI_STATUS_CAP_LIST, c + PCI_STATUS);
	c[PCI_REVISION_ID] = pdev->revision;
	c[PCI_CLASS_PROG] = 0x00;
	c[PCI_CLASS_DEVICE] = 0x00;		/* VGA-compatible controller */
	c[PCI_CLASS_DEVICE + 1] = 0x03;		/* Display controller */
	c[PCI_CACHE_LINE_SIZE] = 0x10;
	c[PCI_HEADER_TYPE] = PCI_HEADER_TYPE_NORMAL;

	/* BAR0 (32-bit non-prefetchable 16 MiB), BAR1/BAR3 (64-bit prefetchable). */
	vgsp_put_le32(bar0_lo, c + PCI_BASE_ADDRESS_0);
	vgsp_put_le32(bar1_lo, c + PCI_BASE_ADDRESS_1);
	vgsp_put_le32(bar1_hi, c + PCI_BASE_ADDRESS_2);
	vgsp_put_le32(bar3_lo, c + PCI_BASE_ADDRESS_3);
	vgsp_put_le32(bar3_hi, c + PCI_BASE_ADDRESS_4);

	vgsp_put_le16(pdev->subsystem_vendor, c + PCI_SUBSYSTEM_VENDOR_ID);
	vgsp_put_le16(pdev->subsystem_device, c + PCI_SUBSYSTEM_ID);
	c[PCI_INTERRUPT_LINE] = 0x0b;
	c[PCI_INTERRUPT_PIN] = 0x01;		/* INTA# */

	if (hdev->vgpu && vgsp_arch_is_blackwell(hdev->vgpu->arch)) {
		u32 msix_tbl = hdev->vgpu->is_gb10b ? 0x00b90000U :
			       GSP_EMU_MSIX_TABLE_OFFSET;
		u32 msix_pba = hdev->vgpu->is_gb10b ? 0x00ba0000U :
			       GSP_EMU_MSIX_PBA_OFFSET;

		/*
		 * Blackwell (dev_xtl_ep_pcfg_gpu.h): PCIe capability MUST sit
		 * at 0x60 so NV_EP_PCFG_GPU_LINK_CAPABILITIES (0x6c) and
		 * LINK_CONTROL_STATUS (0x70) resolve in kbifGetGpuLinkCapabilities.
		 */
		c[PCI_CAPABILITY_LIST] = 0x40;

		/* Capability 0x40: Power Management v3 -> next 0x48 */
		c[0x40] = PCI_CAP_ID_PM;
		c[0x41] = 0x48;
		vgsp_put_le16(0x0003, c + 0x42);

		/* Capability 0x48: MSI (64-bit, 1 vector) -> next 0x60 */
		c[0x48] = PCI_CAP_ID_MSI;
		c[0x49] = 0x60;
		vgsp_put_le16(PCI_MSI_FLAGS_64BIT, c + 0x4a);

		/* Capability 0x60: PCI Express Endpoint v2 -> next 0xb0 */
		c[0x60] = PCI_CAP_ID_EXP;
		c[0x61] = 0xb0;
		vgsp_put_le16(0x0002, c + 0x62);	/* PCIe v2 Endpoint */
		vgsp_put_le32(0x00008022, c + 0x64);	/* DEVCAP */
		vgsp_put_le16(0x2810, c + 0x68);	/* DEVCTL */
		vgsp_put_le32(0x00040503, c + 0x6c);	/* LNKCAP: x16 Gen3 */
		vgsp_put_le16(0x1103, c + 0x72);	/* LNKSTA: x16 Gen3 */

		/* Capability 0xb0: MSI-X (1 vector) */
		c[0xb0] = PCI_CAP_ID_MSIX;
		c[0xb1] = 0x00;
		vgsp_put_le16(0x0000, c + 0xb2);
		vgsp_put_le32(msix_tbl, c + 0xb4);
		vgsp_put_le32(msix_pba, c + 0xb8);
		goto sync_vgpu_cfg;
	}

	c[PCI_CAPABILITY_LIST] = 0x60;

	/* Capability 0x60: Power Management v3 -> next 0x68 */
	c[0x60] = PCI_CAP_ID_PM;
	c[0x61] = 0x68;
	vgsp_put_le16(0x0003, c + 0x62);	/* PM v3 */

	/* Capability 0x68: MSI (64-bit, 1 vector) -> next 0x78 */
	c[0x68] = PCI_CAP_ID_MSI;
	c[0x69] = 0x78;
	vgsp_put_le16(PCI_MSI_FLAGS_64BIT, c + 0x6a);

	/* Capability 0x78: PCI Express Endpoint v2 -> next 0x90 */
	c[0x78] = PCI_CAP_ID_EXP;
	c[0x79] = 0x90;
	vgsp_put_le16(0x0002, c + 0x7a);	/* PCIe v2 Endpoint */
	vgsp_put_le32(0x00008022, c + 0x7c); /* DEVCAP: 512B MPS */
	vgsp_put_le16(0x2810, c + 0x80);	/* DEVCTL */
	vgsp_put_le32(0x00040503, c + 0x84); /* LNKCAP: x16 Gen3 */
	vgsp_put_le16(0x1103, c + 0x8a);	/* LNKSTA: x16 Gen3 */

	/* Capability 0x90: MSI-X (1 vector, table @ BAR0+0x2000, PBA @ BAR0+0x3000) */
	c[0x90] = PCI_CAP_ID_MSIX;
	c[0x91] = 0x00;
	vgsp_put_le16(0x0000, c + 0x92);	/* Table size = N-1 = 0 (1 vector) */
	vgsp_put_le32(GSP_EMU_MSIX_TABLE_OFFSET, c + 0x94); /* BIR=0 */
	vgsp_put_le32(GSP_EMU_MSIX_PBA_OFFSET, c + 0x98);   /* BIR=0 */

sync_vgpu_cfg:
	/* Mirror virtual PCI config space into vgpu->pci_config for NV_EP_PCFGM (BAR0+0x92000). */
	if (hdev->vgpu)
		memcpy(hdev->vgpu->pci_config, hdev->cfg,
		       min(sizeof(hdev->vgpu->pci_config), sizeof(hdev->cfg)));
}

static struct vgsp_host_video_dev *vgsp_host_from_bus(struct pci_bus *bus)
{
	/* Both x86 and arm64 store our host dev cleanly in g_host_dev. */
	if (g_host_dev && g_host_dev->vbus == bus)
		return g_host_dev;
	return g_host_dev;
}

static int vgsp_host_pci_read(struct pci_bus *bus, unsigned int devfn,
			      int where, int size, u32 *val)
{
	struct vgsp_host_video_dev *hdev = vgsp_host_from_bus(bus);
	unsigned long flags;
	u32 v = 0;

	if (!hdev || bus->number != 0 || devfn != 0 ||
	    where < 0 || where + size > (int)sizeof(hdev->cfg)) {
		*val = ~0U;
		return PCIBIOS_DEVICE_NOT_FOUND;
	}

	spin_lock_irqsave(&hdev->cfg_lock, flags);
	switch (size) {
	case 1:
		v = hdev->cfg[where];
		break;
	case 2:
		v = vgsp_get_le16(hdev->cfg + where);
		break;
	case 4:
		v = vgsp_get_le32(hdev->cfg + where);
		break;
	default:
		spin_unlock_irqrestore(&hdev->cfg_lock, flags);
		return PCIBIOS_BAD_REGISTER_NUMBER;
	}
	spin_unlock_irqrestore(&hdev->cfg_lock, flags);

	*val = v;
	return PCIBIOS_SUCCESSFUL;
}

static void vgsp_host_bar_write_probe(struct vgsp_host_video_dev *hdev,
				      int where, u32 val)
{
	u64 size;
	u32 mask, flags_bits;

	switch (where) {
	case PCI_BASE_ADDRESS_0:
		size = resource_size(&hdev->vbar0_res);
		mask = ~(u32)(size - 1);
		vgsp_put_le32(val & mask, hdev->cfg + where);
		return;
	case PCI_BASE_ADDRESS_1:
		if (!hdev->vbar1_valid) {
			vgsp_put_le32(0, hdev->cfg + where);
			return;
		}
		size = resource_size(&hdev->vbar1_res);
		mask = lower_32_bits(~(size - 1));
		flags_bits = PCI_BASE_ADDRESS_MEM_TYPE_64 |
			     PCI_BASE_ADDRESS_MEM_PREFETCH;
		vgsp_put_le32((val & mask) | flags_bits, hdev->cfg + where);
		return;
	case PCI_BASE_ADDRESS_2:
		if (!hdev->vbar1_valid) {
			vgsp_put_le32(0, hdev->cfg + where);
			return;
		}
		size = resource_size(&hdev->vbar1_res);
		mask = upper_32_bits(~(size - 1));
		vgsp_put_le32(val & mask, hdev->cfg + where);
		return;
	case PCI_BASE_ADDRESS_3:
		if (!hdev->vbar3_valid) {
			vgsp_put_le32(0, hdev->cfg + where);
			return;
		}
		size = resource_size(&hdev->vbar3_res);
		mask = lower_32_bits(~(size - 1));
		flags_bits = PCI_BASE_ADDRESS_MEM_TYPE_64 |
			     PCI_BASE_ADDRESS_MEM_PREFETCH;
		vgsp_put_le32((val & mask) | flags_bits, hdev->cfg + where);
		return;
	case PCI_BASE_ADDRESS_4:
		if (!hdev->vbar3_valid) {
			vgsp_put_le32(0, hdev->cfg + where);
			return;
		}
		size = resource_size(&hdev->vbar3_res);
		mask = upper_32_bits(~(size - 1));
		vgsp_put_le32(val & mask, hdev->cfg + where);
		return;
	case PCI_BASE_ADDRESS_5:
	case PCI_ROM_ADDRESS:
		vgsp_put_le32(0, hdev->cfg + where);
		return;
	default:
		break;
	}
}

static int vgsp_host_pci_write(struct pci_bus *bus, unsigned int devfn,
			       int where, int size, u32 val)
{
	struct vgsp_host_video_dev *hdev = vgsp_host_from_bus(bus);
	unsigned long flags;

	if (!hdev || bus->number != 0 || devfn != 0 ||
	    where < 0 || where + size > (int)sizeof(hdev->cfg))
		return PCIBIOS_DEVICE_NOT_FOUND;

	spin_lock_irqsave(&hdev->cfg_lock, flags);
	/* Keep Vendor/Device ID and Class/Rev read-only. */
	if (where < PCI_COMMAND ||
	    (where >= PCI_REVISION_ID && where < PCI_CACHE_LINE_SIZE)) {
		spin_unlock_irqrestore(&hdev->cfg_lock, flags);
		return PCIBIOS_SUCCESSFUL;
	}

	if (size == 4 &&
	    ((where >= PCI_BASE_ADDRESS_0 && where <= PCI_BASE_ADDRESS_5) ||
	     where == PCI_ROM_ADDRESS)) {
		vgsp_host_bar_write_probe(hdev, where, val);
		spin_unlock_irqrestore(&hdev->cfg_lock, flags);
		return PCIBIOS_SUCCESSFUL;
	}

	switch (size) {
	case 1:
		hdev->cfg[where] = (u8)val;
		break;
	case 2:
		vgsp_put_le16((u16)val, hdev->cfg + where);
		break;
	case 4:
		vgsp_put_le32(val, hdev->cfg + where);
		break;
	default:
		spin_unlock_irqrestore(&hdev->cfg_lock, flags);
		return PCIBIOS_BAD_REGISTER_NUMBER;
	}
	spin_unlock_irqrestore(&hdev->cfg_lock, flags);

	return PCIBIOS_SUCCESSFUL;
}

static struct pci_ops vgsp_host_pci_ops = {
	.read	= vgsp_host_pci_read,
	.write	= vgsp_host_pci_write,
};

/*
 * ============================================================
 * 4. Hybrid 4-KiB BAR0 (vmap_pfn) + O(1) ioremap/iounmap Probes
 * ============================================================
 */

#ifdef CONFIG_X86
struct vgsp_host_tlb_range {
	unsigned long start;
	unsigned long end;
};

/*
 * Drop this CPU's translations of the patched pages. __flush_tlb_all() is
 * exported only to KVM on current kernels and flush_tlb_kernel_range() not
 * at all, so modpost refuses both. INVLPG also drops global entries, and the
 * IPI runs on the kernel's own address space, so it covers every CPU's copy
 * of these vmalloc PTEs on any kernel version.
 */
static void vgsp_host_flush_tlb_cpu(void *arg)
{
	const struct vgsp_host_tlb_range *r = arg;
	unsigned long va;

	for (va = r->start; va < r->end; va += PAGE_SIZE)
		asm volatile("invlpg (%0)" : : "r" (va) : "memory");
}

static bool vgsp_host_patch_pdisp_ptes(struct vgsp_host_video_dev *hdev,
				       bool to_phys)
{
	struct nv_vgpu_bar_emul_ctx *bctx = hdev->vgpu ? hdev->vgpu->bar_emul_ctx : NULL;
	struct vgsp_host_tlb_range range;
	unsigned long p, p_start, p_end;

	if (!hdev->hybrid_bar0 || !bctx || !bctx->bar0_shadow)
		return false;

	p_start = VGSP_HOST_PDISP_BASE >> PAGE_SHIFT;
	p_end = VGSP_HOST_PDISP_END >> PAGE_SHIFT;

	for (p = p_start; p < p_end; p++) {
		unsigned long va = (unsigned long)hdev->hybrid_bar0 + (p << PAGE_SHIFT);
		unsigned int level = 0;
		pte_t *ptep = lookup_address(va, &level);
		pte_t new_pte;

		if (!ptep || level != PG_LEVEL_4K) {
			pr_warn("hybrid BAR0 PTE lookup failed at page 0x%lx (level=%u)\n",
				p, level);
			return false;
		}
		if (to_phys) {
			unsigned long mmio_pfn =
				(unsigned long)(hdev->phys_bar0_start >> PAGE_SHIFT) + p;

			new_pte = pfn_pte(mmio_pfn, pgprot_noncached(PAGE_KERNEL));
		} else {
			struct page *pg = vmalloc_to_page((u8 *)bctx->bar0_shadow +
							  (p << PAGE_SHIFT));

			new_pte = pfn_pte(page_to_pfn(pg), PAGE_KERNEL);
		}
		set_pte(ptep, new_pte);
	}

	range.start = (unsigned long)hdev->hybrid_bar0 + (p_start << PAGE_SHIFT);
	range.end = (unsigned long)hdev->hybrid_bar0 + (p_end << PAGE_SHIFT);
	on_each_cpu(vgsp_host_flush_tlb_cpu, &range, 1);
	return true;
}
#endif

static int vgsp_host_build_hybrid_bar0(struct vgsp_host_video_dev *hdev)
{
	struct nv_vgpu_device *vgpu = hdev->vgpu;
	struct nv_vgpu_bar_emul_ctx *bctx;

	if (!vgpu || !vgpu->bar_emul_ctx)
		return -EINVAL;

	bctx = vgpu->bar_emul_ctx;
	if (!bctx->bar0_shadow || bctx->bar0_shadow_size < hdev->vbar0_size)
		return -EINVAL;

	/*
	 * Pre-map the real physical display engine window [0x610000, 0x700000)
	 * (NV_PDISP + NV_UDISP) as uncached device MMIO so nvidia-modeset's
	 * sub-range channel mappings hit real HDMI/DP/eDP hardware directly.
	 */
	if (vgsp_host_disp_pt_active() && !vgpu->is_gb10b &&
	    hdev->phys_bar0_len >= VGSP_HOST_PDISP_END) {
		hdev->pdisp_iomap = ioremap(hdev->phys_bar0_start +
					    VGSP_HOST_PDISP_BASE,
					    VGSP_HOST_PDISP_END -
					    VGSP_HOST_PDISP_BASE);
		if (!hdev->pdisp_iomap)
			pr_warn("physical PDISP/UDISP ioremap failed; display will use shadow\n");
	}

#ifdef CONFIG_X86
	/*
	 * Build a single contiguous hybrid BAR0 alias via vmap(): non-display
	 * pages share bctx->bar0_shadow (WB RAM, cache-coherent with gsp_emu),
	 * while [0x610000, 0x700000) (240 4-KiB pages) are patched directly to
	 * real physical GPU BAR0 (UC- MMIO) so even inlined full-BAR0 accesses
	 * in stock nvidia.ko hit real NV_PDISP/NV_UDISP hardware zero-trap.
	 */
	if (vgsp_host_disp_pt_active() && !vgpu->is_gb10b &&
	    hdev->phys_bar0_len >= VGSP_HOST_PDISP_END) {
		unsigned long nr_pages = hdev->vbar0_size >> PAGE_SHIFT;
		struct page **pages = kvcalloc(nr_pages, sizeof(*pages), GFP_KERNEL);

		if (pages) {
			unsigned long i;
			void *v;

			for (i = 0; i < nr_pages; i++)
				pages[i] = vmalloc_to_page((u8 *)bctx->bar0_shadow +
							   (i << PAGE_SHIFT));
			v = vmap(pages, nr_pages, VM_MAP, PAGE_KERNEL);
			kvfree(pages);
			if (v) {
				hdev->hybrid_bar0 = (void __iomem *)v;
				hdev->hybrid_bar0_is_vmap = true;
				if (vgsp_host_patch_pdisp_ptes(hdev, true)) {
					hdev->hybrid_bar0_pdisp_patched = true;
				} else {
					vgsp_host_patch_pdisp_ptes(hdev, false);
					vunmap(v);
					hdev->hybrid_bar0 = NULL;
					hdev->hybrid_bar0_is_vmap = false;
				}
			}
		}
	}
#endif

	if (!hdev->hybrid_bar0) {
		/*
		 * Fallback (or arm64): use isolated bar0_shadow directly for
		 * non-display BAR0 windows (exact WB cacheability match with
		 * gsp_emu; stock nvidia.ko never touches physical GSP/SEC2/WPR2).
		 */
		hdev->hybrid_bar0 = (void __iomem *)bctx->bar0_shadow;
		hdev->hybrid_bar0_is_vmap = false;
		hdev->hybrid_bar0_pdisp_patched = false;
	}

	pr_info("BAR0 hybrid ready at %p (%llu MiB, vmap=%u pdisp_pte=%u), PDISP/UDISP direct=%p\n",
		hdev->hybrid_bar0, (u64)(hdev->vbar0_size >> 20),
		hdev->hybrid_bar0_is_vmap, hdev->hybrid_bar0_pdisp_patched,
		hdev->pdisp_iomap);
	return 0;
}

static void vgsp_host_destroy_hybrid_bar0(struct vgsp_host_video_dev *hdev)
{
#ifdef CONFIG_X86
	if (hdev->hybrid_bar0_is_vmap && hdev->hybrid_bar0) {
		if (hdev->hybrid_bar0_pdisp_patched) {
			vgsp_host_patch_pdisp_ptes(hdev, false);
			hdev->hybrid_bar0_pdisp_patched = false;
		}
		vunmap((void *)hdev->hybrid_bar0);
		hdev->hybrid_bar0_is_vmap = false;
	}
#endif
	if (hdev->pdisp_iomap) {
		iounmap(hdev->pdisp_iomap);
		hdev->pdisp_iomap = NULL;
	}
	hdev->hybrid_bar0 = NULL;
}

/*
 * O(1) atomic kretprobe on __ioremap_caller (x86_64) / ioremap_prot (arm64)
 * and kprobe on iounmap: redirects ONLY mappings inside [vbar0_start, +16M)
 * to our pre-built hybrid_bar0 + off, and restores orig_vaddr on iounmap.
 */
struct vgsp_ioremap_rp_data {
	bool matched;
	u8 target_bar;
	resource_size_t phys_addr;
	unsigned long size;
};

static int vgsp_ioremap_entry(struct kretprobe_instance *ri,
			      struct pt_regs *regs)
{
	struct vgsp_ioremap_rp_data *d = (struct vgsp_ioremap_rp_data *)ri->data;
	struct vgsp_host_video_dev *hdev = READ_ONCE(g_host_dev);
	resource_size_t phys;
	unsigned long size;

	d->matched = false;
	d->target_bar = 0;
	if (!hdev || !hdev->hybrid_bar0 || !hdev->vbar0_allocated)
		return 0;

#ifdef CONFIG_X86
	phys = (resource_size_t)regs->di;
	size = (unsigned long)regs->si;
#elif defined(CONFIG_ARM64)
	phys = (resource_size_t)regs->regs[0];
	size = (unsigned long)regs->regs[1];
#else
	return 0;
#endif

	if (size == 0)
		return 0;

	if (phys >= hdev->vbar0_res.start && phys <= hdev->vbar0_res.end &&
	    phys + size - 1 <= hdev->vbar0_res.end) {
		d->matched = true;
		d->target_bar = 0;
		d->phys_addr = phys;
		d->size = size;
	} else if (hdev->vbar3_valid && hdev->vgpu &&
		   hdev->vgpu->bars[3].vaddr &&
		   phys >= hdev->vbar3_res.start &&
		   phys <= hdev->vbar3_res.end &&
		   phys + size - 1 <= hdev->vbar3_res.end) {
		d->matched = true;
		d->target_bar = 3;
		d->phys_addr = phys;
		d->size = size;
	} else if (hdev->vbar1_valid &&
		   phys >= hdev->vbar1_res.start &&
		   phys <= hdev->vbar1_res.end &&
		   phys + size - 1 <= hdev->vbar1_res.end) {
		d->matched = true;
		d->target_bar = 1;
		d->phys_addr = phys;
		d->size = size;
	}
	return 0;
}

static int vgsp_ioremap_ret(struct kretprobe_instance *ri,
			    struct pt_regs *regs)
{
	struct vgsp_ioremap_rp_data *d = (struct vgsp_ioremap_rp_data *)ri->data;
	struct vgsp_host_video_dev *hdev = READ_ONCE(g_host_dev);
	void __iomem *orig_vaddr;
	void __iomem *hybrid_vaddr;
	unsigned long off, flags;
	unsigned int i;

	if (!d->matched || !hdev || !hdev->hybrid_bar0)
		return 0;

#ifdef CONFIG_X86
	orig_vaddr = (void __iomem *)regs->ax;
#elif defined(CONFIG_ARM64)
	orig_vaddr = (void __iomem *)regs->regs[0];
#else
	return 0;
#endif
	if (!orig_vaddr)
		return 0;

	if (hdev->ioremap_diag_logs < 32) {
		hdev->ioremap_diag_logs++;
		pr_info("ioremap BAR%u phys=0x%llx size=0x%lx\n",
			d->target_bar, (u64)d->phys_addr, d->size);
	}

	if (d->target_bar == 1) {
		u64 fb_pa = 0;

		if (!hdev->vgpu || !hdev->vgpu->bars[1].vaddr)
			return 0;
		if (READ_ONCE(hdev->bar2_pte_found))
			vgsp_host_sync_bar2_to_fb(hdev->vgpu);
		off = (unsigned long)(d->phys_addr - hdev->vbar1_res.start);
		if (!nv_vgpu_bar1_resolve_vidmem_atomic(hdev->vgpu, off,
							d->size, &fb_pa)) {
			pr_info_ratelimited("BAR1 ioremap off=0x%lx size=0x%lx not contiguous VIDMEM (kept phys)\n",
					    off, d->size);
			return 0;
		}
		pr_info_ratelimited("BAR1 ioremap off=0x%lx size=0x%lx -> VIDMEM FB+0x%llx\n",
				    off, d->size, fb_pa);
		hybrid_vaddr = (void __iomem *)((u8 *)hdev->vgpu->bars[1].vaddr + fb_pa);
	} else if (d->target_bar == 3) {
		if (!hdev->vgpu || !hdev->vgpu->bars[3].vaddr)
			return 0;
		off = (unsigned long)(d->phys_addr - hdev->vbar3_res.start);
		if (off + d->size > hdev->vgpu->bars[3].size)
			return 0;
		hybrid_vaddr = (void __iomem *)((u8 *)hdev->vgpu->bars[3].vaddr + off);
	} else {
		off = (unsigned long)(d->phys_addr - hdev->vbar0_res.start);
		if (hdev->pdisp_iomap &&
		    off >= VGSP_HOST_PDISP_BASE &&
		    off + d->size <= VGSP_HOST_PDISP_END)
			hybrid_vaddr = hdev->pdisp_iomap + (off - VGSP_HOST_PDISP_BASE);
		else
			hybrid_vaddr = hdev->hybrid_bar0 + off;
	}

	spin_lock_irqsave(&hdev->map_lock, flags);
	for (i = 0; i < VGSP_HOST_MAX_IOREMAPS; i++) {
		if (!hdev->maps[i].in_use) {
			hdev->maps[i].in_use = true;
			hdev->maps[i].hybrid_vaddr = hybrid_vaddr;
			hdev->maps[i].orig_vaddr = orig_vaddr;
			hdev->maps[i].phys_addr = d->phys_addr;
			hdev->maps[i].size = d->size;
			break;
		}
	}
	spin_unlock_irqrestore(&hdev->map_lock, flags);

	if (i >= VGSP_HOST_MAX_IOREMAPS) {
		pr_warn_ratelimited("ioremap redirect table full (max %u)\n",
				    VGSP_HOST_MAX_IOREMAPS);
		return 0;
	}

#ifdef CONFIG_X86
	regs->ax = (unsigned long)hybrid_vaddr;
#elif defined(CONFIG_ARM64)
	regs->regs[0] = (unsigned long)hybrid_vaddr;
#endif
	atomic64_inc(&hdev->ioremap_redirects);
	return 0;
}

static int vgsp_iounmap_pre(struct kprobe *p, struct pt_regs *regs)
{
	struct vgsp_host_video_dev *hdev = READ_ONCE(g_host_dev);
	void __iomem *addr;
	void __iomem *orig = NULL;
	unsigned long flags;
	unsigned int i;

	if (!hdev || !hdev->hybrid_bar0)
		return 0;

#ifdef CONFIG_X86
	addr = (void __iomem *)regs->di;
#elif defined(CONFIG_ARM64)
	addr = (void __iomem *)regs->regs[0];
#else
	return 0;
#endif

	{
		bool in_shadow = addr >= hdev->hybrid_bar0 &&
				 addr < hdev->hybrid_bar0 + hdev->vbar0_size;
		bool in_pdisp = hdev->pdisp_iomap &&
				addr >= hdev->pdisp_iomap &&
				addr < hdev->pdisp_iomap +
				       (VGSP_HOST_PDISP_END - VGSP_HOST_PDISP_BASE);
		bool in_bar3 = hdev->vgpu && hdev->vgpu->bars[3].vaddr &&
			       addr >= (void __iomem *)hdev->vgpu->bars[3].vaddr &&
			       addr < (void __iomem *)((u8 *)hdev->vgpu->bars[3].vaddr +
						       hdev->vgpu->bars[3].size);
		bool in_bar1 = hdev->vgpu && hdev->vgpu->bars[1].vaddr &&
			       addr >= (void __iomem *)hdev->vgpu->bars[1].vaddr &&
			       addr < (void __iomem *)((u8 *)hdev->vgpu->bars[1].vaddr +
						       nv_vgpu_fb_emul_size(hdev->vgpu));

		if (!in_shadow && !in_pdisp && !in_bar3 && !in_bar1)
			return 0;
	}

	spin_lock_irqsave(&hdev->map_lock, flags);
	for (i = 0; i < VGSP_HOST_MAX_IOREMAPS; i++) {
		if (hdev->maps[i].in_use && hdev->maps[i].hybrid_vaddr == addr) {
			orig = hdev->maps[i].orig_vaddr;
			hdev->maps[i].in_use = false;
			break;
		}
	}
	spin_unlock_irqrestore(&hdev->map_lock, flags);

	if (orig) {
#ifdef CONFIG_X86
		regs->di = (unsigned long)orig;
#elif defined(CONFIG_ARM64)
		regs->regs[0] = (unsigned long)orig;
#endif
		atomic64_inc(&hdev->iounmap_restores);
	}
	return 0;
}

static bool vgsp_host_translate_user_pfn(struct vgsp_host_video_dev *hdev,
					 unsigned long pfn, unsigned long size,
					 bool allow_bar2_sync,
					 unsigned long *new_pfn_out,
					 bool *is_ram_out)
{
	resource_size_t phys;
	struct nv_vgpu_device *vgpu;

	if (!hdev || !hdev->vgpu || !new_pfn_out || !is_ram_out)
		return false;

	phys = (resource_size_t)pfn << PAGE_SHIFT;
	vgpu = hdev->vgpu;

	if (hdev->vbar0_allocated &&
	    phys >= hdev->vbar0_res.start && phys <= hdev->vbar0_res.end) {
		unsigned long off = (unsigned long)(phys - hdev->vbar0_res.start);
		struct nv_vgpu_bar_emul_ctx *bctx = vgpu->bar_emul_ctx;

		if (hdev->pdisp_iomap &&
		    off >= VGSP_HOST_PDISP_BASE &&
		    off + size <= VGSP_HOST_PDISP_END) {
			*new_pfn_out = (unsigned long)((hdev->phys_bar0_start + off) >>
						       PAGE_SHIFT);
			*is_ram_out = false;
			return true;
		}
		if (!bctx || !bctx->bar0_shadow ||
		    off + PAGE_SIZE > bctx->bar0_shadow_size)
			return false;
		*new_pfn_out = vmalloc_to_pfn((u8 *)bctx->bar0_shadow + off);
		*is_ram_out = true;
		return true;
	}

	if (hdev->vbar1_valid &&
	    phys >= hdev->vbar1_res.start && phys <= hdev->vbar1_res.end) {
		unsigned long off = (unsigned long)(phys - hdev->vbar1_res.start);
		unsigned long resolved = 0;
		bool hit;

		if (allow_bar2_sync && READ_ONCE(hdev->bar2_pte_found))
			vgsp_host_sync_bar2_to_fb(vgpu);

		hit = nv_vgpu_bar1_resolve_page_atomic(vgpu, off, &resolved);
		if (!hit && !allow_bar2_sync &&
		    READ_ONCE(hdev->bar2_pte_found)) {
			vgsp_host_sync_bar2_to_fb(vgpu);
			hit = nv_vgpu_bar1_resolve_page_atomic(vgpu, off,
							       &resolved);
		}
		if (!hit && !resolved)
			return false;
		*new_pfn_out = resolved;
		*is_ram_out = true;
		return true;
	}

	return false;
}

static unsigned long vgsp_host_prot_to_wb(unsigned long prot_val)
{
#ifdef CONFIG_X86
	return prot_val & ~(unsigned long)_PAGE_CACHE_MASK;
#elif defined(CONFIG_ARM64)
	return (prot_val & ~(unsigned long)PTE_ATTRINDX_MASK) |
	       (unsigned long)PTE_ATTRINDX(MT_NORMAL);
#else
	return prot_val;
#endif
}

/*
 * Redirect stock nvidia.ko userspace BAR0/BAR1 mmap() calls (remap_pfn_range)
 * so BAR1 USERD / FB surfaces map to vgpu->bars[1].vaddr (or host SYSMEM) and
 * BAR0 NV_USERMODE maps to bar0_shadow instead of unmapped physical BAR1 /
 * unclaimed vbar0 PCI holes. Multi-page non-contiguous RAM mappings map page 0
 * here and let stock nvidia_fault() populate pages 1..N-1 page-by-page via
 * vmf_insert_pfn_prot().
 */
static int vgsp_remap_pfn_pre(struct kprobe *p, struct pt_regs *regs)
{
	struct vgsp_host_video_dev *hdev = READ_ONCE(g_host_dev);
	struct vm_area_struct *vma;
	unsigned long pfn, size, new_pfn = 0;
	bool is_ram = false;

	if (!hdev || !hdev->vgpu)
		return 0;

#ifdef CONFIG_X86
	vma = (struct vm_area_struct *)regs->di;
	pfn = regs->dx;
	size = regs->cx;
#elif defined(CONFIG_ARM64)
	vma = (struct vm_area_struct *)regs->regs[0];
	pfn = regs->regs[2];
	size = regs->regs[3];
#else
	return 0;
#endif

	if (!size)
		return 0;

	if (!vgsp_host_translate_user_pfn(hdev, pfn, size, true,
					  &new_pfn, &is_ram))
		return 0;

	/*
	 * Pre-pin every VIDMEM 64 KiB block covered by a multi-page BAR1 mmap
	 * (e.g. libcuda's 2 MiB unified channel/USERD/GPFIFO/pushbuf pool) so
	 * verbatim sync_vas cannot promote pages 1..N-1 to GDDR6 before
	 * nvidia_fault() populates them.
	 */
	if (is_ram && size > PAGE_SIZE && hdev->vbar1_valid) {
		resource_size_t phys = (resource_size_t)pfn << PAGE_SHIFT;

		if (phys >= hdev->vbar1_res.start &&
		    phys <= hdev->vbar1_res.end) {
			unsigned long off =
				(unsigned long)(phys - hdev->vbar1_res.start);
			unsigned long cap = min(size, 64UL << 20);
			unsigned long pg;

			for (pg = PAGE_SIZE; pg < cap; pg += PAGE_SIZE) {
				unsigned long tmp = 0;

				(void)nv_vgpu_bar1_resolve_page_atomic(
					hdev->vgpu, off + pg, &tmp);
			}
		}
	}

#ifdef CONFIG_X86
	regs->dx = new_pfn;
	if (is_ram) {
		regs->r8 = vgsp_host_prot_to_wb(regs->r8);
		if (size > PAGE_SIZE && vma && (vma->vm_flags & VM_SHARED))
			regs->cx = PAGE_SIZE;
	}
#elif defined(CONFIG_ARM64)
	regs->regs[2] = new_pfn;
	if (is_ram) {
		regs->regs[4] = vgsp_host_prot_to_wb(regs->regs[4]);
		if (size > PAGE_SIZE && vma && (vma->vm_flags & VM_SHARED))
			regs->regs[3] = PAGE_SIZE;
	}
#endif
	atomic64_inc(&hdev->mmap_redirects);
	return 0;
}

/*
 * Redirect per-page PFN insertions from nvidia_fault() and nvidia-drm's
 * __nv_drm_gem_nvkms_handle_vma_fault() (vmf_insert_pfn -> vmf_insert_pfn_prot).
 */
static int vgsp_vmf_insert_pfn_pre(struct kprobe *p, struct pt_regs *regs)
{
	struct vgsp_host_video_dev *hdev = READ_ONCE(g_host_dev);
	unsigned long vma_key, addr, pfn, new_pfn = 0;
	bool is_ram = false;
	bool sync_bar2;

	if (!hdev || !hdev->vgpu)
		return 0;

#ifdef CONFIG_X86
	vma_key = regs->di;
	addr = regs->si;
	pfn = regs->dx;
#elif defined(CONFIG_ARM64)
	vma_key = regs->regs[0];
	addr = regs->regs[1];
	pfn = regs->regs[2];
#else
	return 0;
#endif

	/*
	 * Sync BAR2 -> FB once at the start of every fault burst (and on any
	 * single-page fault) so recycled BAR1 slots never resolve stale PTEs
	 * left behind from a previous process before MMU_INVALIDATE is polled.
	 */
	sync_bar2 = (vma_key != READ_ONCE(hdev->last_vmf_vma) ||
		     addr != READ_ONCE(hdev->last_vmf_next_addr));
	WRITE_ONCE(hdev->last_vmf_vma, vma_key);
	WRITE_ONCE(hdev->last_vmf_next_addr, addr + PAGE_SIZE);

	if (!vgsp_host_translate_user_pfn(hdev, pfn, PAGE_SIZE, sync_bar2,
					  &new_pfn, &is_ram))
		return 0;

#ifdef CONFIG_X86
	regs->dx = new_pfn;
	if (is_ram)
		regs->cx = vgsp_host_prot_to_wb(regs->cx);
#elif defined(CONFIG_ARM64)
	regs->regs[2] = new_pfn;
	if (is_ram)
		regs->regs[3] = vgsp_host_prot_to_wb(regs->regs[3]);
#endif
	atomic64_inc(&hdev->vmf_redirects);
	return 0;
}

static int vgsp_host_register_ioremap_probes(struct vgsp_host_video_dev *hdev)
{
	int rc;

	memset(&hdev->ioremap_rp, 0, sizeof(hdev->ioremap_rp));
	memset(&hdev->iounmap_kp, 0, sizeof(hdev->iounmap_kp));
	memset(&hdev->remap_pfn_kp, 0, sizeof(hdev->remap_pfn_kp));
	memset(&hdev->vmf_pfn_kp, 0, sizeof(hdev->vmf_pfn_kp));

	hdev->ioremap_rp.entry_handler = vgsp_ioremap_entry;
	hdev->ioremap_rp.handler = vgsp_ioremap_ret;
	hdev->ioremap_rp.data_size = sizeof(struct vgsp_ioremap_rp_data);
	hdev->ioremap_rp.maxactive = 16;

#ifdef CONFIG_X86
	hdev->ioremap_rp.kp.symbol_name = "__ioremap_caller";
	rc = register_kretprobe(&hdev->ioremap_rp);
#else
	hdev->ioremap_rp.kp.symbol_name = "__ioremap_prot";
	rc = register_kretprobe(&hdev->ioremap_rp);
	if (rc) {
		memset(&hdev->ioremap_rp, 0, sizeof(hdev->ioremap_rp));
		hdev->ioremap_rp.kp.symbol_name = "ioremap_prot";
		hdev->ioremap_rp.entry_handler = vgsp_ioremap_entry;
		hdev->ioremap_rp.handler = vgsp_ioremap_ret;
		hdev->ioremap_rp.data_size = sizeof(struct vgsp_ioremap_rp_data);
		hdev->ioremap_rp.maxactive = 16;
		rc = register_kretprobe(&hdev->ioremap_rp);
	}
#endif
	if (rc) {
		pr_err("register_kretprobe(%s) failed: %d\n",
		       hdev->ioremap_rp.kp.symbol_name, rc);
		return rc;
	}

	hdev->iounmap_kp.symbol_name = "iounmap";
	hdev->iounmap_kp.pre_handler = vgsp_iounmap_pre;
	rc = register_kprobe(&hdev->iounmap_kp);
	if (rc) {
		pr_err("register_kprobe(iounmap) failed: %d\n", rc);
		unregister_kretprobe(&hdev->ioremap_rp);
		return rc;
	}

	hdev->probes_registered = true;

	hdev->remap_pfn_kp.symbol_name = "remap_pfn_range";
	hdev->remap_pfn_kp.pre_handler = vgsp_remap_pfn_pre;
	rc = register_kprobe(&hdev->remap_pfn_kp);
	if (rc) {
		pr_warn("register_kprobe(remap_pfn_range) failed: %d\n", rc);
		return 0;
	}

	hdev->vmf_pfn_kp.symbol_name = "vmf_insert_pfn_prot";
	hdev->vmf_pfn_kp.pre_handler = vgsp_vmf_insert_pfn_pre;
	rc = register_kprobe(&hdev->vmf_pfn_kp);
	if (rc) {
		pr_warn("register_kprobe(vmf_insert_pfn_prot) failed: %d\n", rc);
		unregister_kprobe(&hdev->remap_pfn_kp);
		return 0;
	}

	hdev->mmap_probes_registered = true;
	return 0;
}

static void vgsp_host_unregister_ioremap_probes(struct vgsp_host_video_dev *hdev)
{
	if (hdev->mmap_probes_registered) {
		unregister_kprobe(&hdev->vmf_pfn_kp);
		unregister_kprobe(&hdev->remap_pfn_kp);
		hdev->mmap_probes_registered = false;
	}
	if (!hdev->probes_registered)
		return;

	unregister_kprobe(&hdev->iounmap_kp);
	unregister_kretprobe(&hdev->ioremap_rp);
	hdev->probes_registered = false;
}

/*
 * Optional kretprobes on stock nvidia.ko's osDevWriteReg032 / osDevReadReg032
 * (installed dynamically when nvidia.ko loads, removed when it unloads):
 *   1. Handles port-style SEC2 EMEM registers (0x840ac0..0x840c84) on GB10B
 *      where consecutive writes hit the same register address.
 *   2. Forwards full-BAR0 NV_PDISP/NV_UDISP accesses [0x610000, 0x700000) to
 *      the real physical display engine (hdev->pdisp_iomap).
 */
struct vgsp_nv_reg_rp_data {
	bool matched;
	u32 off;
	u32 val;
	u32 prev_val;
};

static bool vgsp_nv_reg_needs_hook(struct vgsp_host_video_dev *hdev, u32 off)
{
	if (hdev->vgpu && hdev->vgpu->is_gb10b &&
	    (off == 0x840ac0U || off == 0x840ac4U ||
	     off == 0x840c00U || off == 0x840c04U ||
	     off == 0x840c80U || off == 0x840c84U))
		return true;

	if (hdev->vgpu && hdev->vgpu->arch == VGSP_ARCH_GB202 &&
	    (off == 0x8f2ac0U || off == 0x8f2ac4U ||
	     off == 0x8f2c00U || off == 0x8f2c04U ||
	     off == 0x8f2c80U || off == 0x8f2c84U ||
	     off == 0x1103c0U || off == 0x118df4U ||
	     off == 0x118f54U || off == 0x118f58U ||
	     off == 0x009400U || off == 0x009410U ||
	     off == 0xbb0080U || off == 0xbb0084U ||
	     off == 0x8a1d58U || off == 0x8a1d5cU ||
	     (off >= 0x92000U && off < 0x93000U)))
		return true;

	if (hdev->pdisp_iomap &&
	    off >= VGSP_HOST_PDISP_BASE && off < VGSP_HOST_PDISP_END)
		return true;

	return false;
}

static bool vgsp_nv_mapping_matches(struct vgsp_host_video_dev *hdev,
				    const void *pmapping)
{
	void __iomem *base = NULL;

	if (!pmapping || !hdev || !hdev->hybrid_bar0)
		return false;

	if (copy_from_kernel_nofault(&base, pmapping, sizeof(base)))
		return false;

	return base == hdev->hybrid_bar0;
}

static int vgsp_nv_wr32_entry(struct kretprobe_instance *ri,
			      struct pt_regs *regs)
{
	struct vgsp_nv_reg_rp_data *d = (struct vgsp_nv_reg_rp_data *)ri->data;
	struct vgsp_host_video_dev *hdev = READ_ONCE(g_host_dev);
	const void *pmapping;
	u32 off, val;

	d->matched = false;
	if (!hdev || !READ_ONCE(hdev->active))
		return 0;

#ifdef CONFIG_X86
	pmapping = (const void *)regs->si;
	off = (u32)regs->dx;
	val = (u32)regs->cx;
#elif defined(CONFIG_ARM64)
	pmapping = (const void *)regs->regs[1];
	off = (u32)regs->regs[2];
	val = (u32)regs->regs[3];
#else
	return 0;
#endif

	if ((off == GSP_EMU_REG_FALCON_IRQSCLR ||
	     (off >= 0xB81000U && off < 0xB81618U) ||
	     vgsp_nv_reg_needs_hook(hdev, off)) &&
	    vgsp_nv_mapping_matches(hdev, pmapping)) {
		d->matched = true;
		d->off = off;
		d->val = val;
		d->prev_val = 0;
		if (off >= 0xB81000U && off < 0xB81040U && hdev->vgpu) {
			struct nv_vgpu_bar_emul_ctx *bctx =
				hdev->vgpu->bar_emul_ctx;

			if (bctx && bctx->bar0_shadow &&
			    off + 4U <= bctx->bar0_shadow_size) {
				unsigned long flags;

				spin_lock_irqsave(&bctx->shadow_lock, flags);
				d->prev_val = *(u32 *)((u8 *)bctx->bar0_shadow +
						       off);
				spin_unlock_irqrestore(&bctx->shadow_lock,
						       flags);
			}
		}
	}
	return 0;
}

static int vgsp_nv_wr32_ret(struct kretprobe_instance *ri,
			    struct pt_regs *regs)
{
	struct vgsp_nv_reg_rp_data *d = (struct vgsp_nv_reg_rp_data *)ri->data;
	struct vgsp_host_video_dev *hdev = READ_ONCE(g_host_dev);

	if (!d->matched || !hdev || !hdev->vgpu)
		return 0;

	atomic64_inc(&hdev->reg_port_traps);
	if (d->off == GSP_EMU_REG_FALCON_IRQSCLR) {
		struct nv_vgpu_bar_emul_ctx *bctx = hdev->vgpu->bar_emul_ctx;

		if (bctx && bctx->bar0_shadow &&
		    bctx->bar0_shadow_size >=
		    GSP_EMU_REG_CPU_INTR_TOP_BASE + 32u) {
			unsigned long flags;
			u32 gsp_vec = (hdev->vgpu->stall_vec_gsp < 512u) ?
				      hdev->vgpu->stall_vec_gsp :
				      GSP_EMU_GSP_EVENT_VECTOR;
			u32 leaf_idx = gsp_vec / 32u;
			u32 leaf_bit = gsp_vec % 32u;
			u32 subtree = gsp_vec / 64u;
			u32 *irqsclr, *irqstat, *leaf, *top;
			u32 new_stat;

			spin_lock_irqsave(&bctx->shadow_lock, flags);
			irqsclr = (u32 *)((u8 *)bctx->bar0_shadow +
					  GSP_EMU_REG_FALCON_IRQSCLR);
			irqstat = (u32 *)((u8 *)bctx->bar0_shadow +
					  GSP_EMU_REG_FALCON_IRQSTAT);
			*irqsclr = 0;
			new_stat = *irqstat & ~d->val;
			if (!(new_stat & GSP_EMU_FALCON_IRQSTAT_SWGEN0)) {
				leaf = (u32 *)((u8 *)bctx->bar0_shadow +
					       GSP_EMU_REG_CPU_INTR_LEAF_BASE);
				top = (u32 *)((u8 *)bctx->bar0_shadow +
					      GSP_EMU_REG_CPU_INTR_TOP_BASE);
				leaf[leaf_idx] &= ~(1U << leaf_bit);
				if (!(leaf[subtree * 2u] |
				      leaf[subtree * 2u + 1u]))
					top[subtree >> 5] &=
						~(1U << (subtree & 31u));
				/* Order LEAF/TOP clear before IRQSTAT clear. */
				smp_wmb();
			}
			*irqstat = new_stat;
			spin_unlock_irqrestore(&bctx->shadow_lock, flags);
		}
		return 0;
	}
	if (d->off >= 0xB81000U && d->off < 0xB81618U) {
		struct nv_vgpu_bar_emul_ctx *bctx = hdev->vgpu->bar_emul_ctx;

		if (bctx && bctx->bar0_shadow &&
		    bctx->bar0_shadow_size >= 0xB81618U) {
			unsigned long flags;

			spin_lock_irqsave(&bctx->shadow_lock, flags);
			if (d->off < 0xB81040U) {
				u32 idx = (d->off - 0xB81000U) >> 2;
				u32 subtree = idx >> 1;
				u32 *leaf = (u32 *)((u8 *)bctx->bar0_shadow +
						    0xB81000U);
				u32 *top = (u32 *)((u8 *)bctx->bar0_shadow +
						   0xB81600U);
				u32 *irqstat = (u32 *)((u8 *)bctx->bar0_shadow +
						       GSP_EMU_REG_FALCON_IRQSTAT);
				u32 gsp_vec = (hdev->vgpu->stall_vec_gsp < 512U) ?
					      hdev->vgpu->stall_vec_gsp :
					      GSP_EMU_GSP_EVENT_VECTOR;
				u32 cur = d->prev_val & ~d->val;

				if (idx == gsp_vec / 32U &&
				    (*irqstat & GSP_EMU_FALCON_IRQSTAT_SWGEN0))
					cur |= (1U << (gsp_vec % 32U));
				if (idx == VGSP_HOST_DISP_INTR_VECTOR / 32U &&
				    hdev->disp_irq_asserted)
					cur |= (1U << (VGSP_HOST_DISP_INTR_VECTOR % 32U));
				leaf[idx] = cur;
				if (leaf[subtree * 2U] | leaf[subtree * 2U + 1U])
					top[subtree >> 5] |=
						(1U << (subtree & 31U));
				else
					top[subtree >> 5] &=
						~(1U << (subtree & 31U));
				/* Order W1C LEAF/TOP update before unlock. */
				smp_wmb();
			} else if (d->off >= 0xB81200U && d->off < 0xB81240U) {
				u32 idx = (d->off - 0xB81200U) >> 2;
				u32 *en_set = (u32 *)((u8 *)bctx->bar0_shadow +
						      0xB81200U);
				u32 *en_clr = (u32 *)((u8 *)bctx->bar0_shadow +
						      0xB81400U);

				hdev->intr_leaf_en[idx] |= d->val;
				en_set[idx] = hdev->intr_leaf_en[idx];
				en_clr[idx] = hdev->intr_leaf_en[idx];
			} else if (d->off >= 0xB81400U && d->off < 0xB81440U) {
				u32 idx = (d->off - 0xB81400U) >> 2;
				u32 *en_set = (u32 *)((u8 *)bctx->bar0_shadow +
						      0xB81200U);
				u32 *en_clr = (u32 *)((u8 *)bctx->bar0_shadow +
						      0xB81400U);

				hdev->intr_leaf_en[idx] &= ~d->val;
				en_set[idx] = hdev->intr_leaf_en[idx];
				en_clr[idx] = hdev->intr_leaf_en[idx];
			} else if (d->off >= 0xB81608U && d->off < 0xB81610U) {
				u32 idx = (d->off - 0xB81608U) >> 2;
				u32 *en_set = (u32 *)((u8 *)bctx->bar0_shadow +
						      0xB81608U);
				u32 *en_clr = (u32 *)((u8 *)bctx->bar0_shadow +
						      0xB81610U);

				hdev->intr_top_en[idx] |= d->val;
				en_set[idx] = hdev->intr_top_en[idx];
				en_clr[idx] = hdev->intr_top_en[idx];
			} else if (d->off >= 0xB81610U && d->off < 0xB81618U) {
				u32 idx = (d->off - 0xB81610U) >> 2;
				u32 *en_set = (u32 *)((u8 *)bctx->bar0_shadow +
						      0xB81608U);
				u32 *en_clr = (u32 *)((u8 *)bctx->bar0_shadow +
						      0xB81610U);

				hdev->intr_top_en[idx] &= ~d->val;
				en_set[idx] = hdev->intr_top_en[idx];
				en_clr[idx] = hdev->intr_top_en[idx];
			}
			spin_unlock_irqrestore(&bctx->shadow_lock, flags);
		}
		return 0;
	}
	if (hdev->pdisp_iomap &&
	    d->off >= VGSP_HOST_PDISP_BASE && d->off < VGSP_HOST_PDISP_END) {
		if (!hdev->hybrid_bar0_pdisp_patched)
			writel(d->val, hdev->pdisp_iomap +
				       (d->off - VGSP_HOST_PDISP_BASE));
		if (((d->off >= VGSP_HOST_PDISP_EVT_HEAD_BASE &&
		      d->off < VGSP_HOST_PDISP_EVT_HEAD_END) ||
		     (d->off >= VGSP_HOST_PDISP_EN_HEAD_BASE &&
		      d->off < VGSP_HOST_PDISP_EN_HEAD_END) ||
		     d->off == VGSP_HOST_PDISP_EVT_AWAKEN_WIN ||
		     d->off == VGSP_HOST_PDISP_EVT_AWAKEN_OTH) &&
		    READ_ONCE(hdev->disp_irq_asserted) &&
		    !vgsp_host_pdisp_intr_pending(hdev, NULL)) {
			struct nv_vgpu_bar_emul_ctx *bctx =
				hdev->vgpu->bar_emul_ctx;

			if (bctx && bctx->bar0_shadow &&
			    bctx->bar0_shadow_size >=
			    GSP_EMU_REG_CPU_INTR_TOP_BASE + 32U) {
				unsigned long flags;

				spin_lock_irqsave(&bctx->shadow_lock, flags);
				if (hdev->disp_irq_asserted)
					vgsp_host_disp_clear_leaf_locked(hdev,
									 bctx);
				spin_unlock_irqrestore(&bctx->shadow_lock,
						       flags);
			}
		}
		return 0;
	}
	{
		u32 w = d->val;

		nv_vgpu_bar_emul_write(hdev->vgpu, 0, d->off, &w, sizeof(w));
	}
	return 0;
}

static int vgsp_nv_rd32_entry(struct kretprobe_instance *ri,
			      struct pt_regs *regs)
{
	struct vgsp_nv_reg_rp_data *d = (struct vgsp_nv_reg_rp_data *)ri->data;
	struct vgsp_host_video_dev *hdev = READ_ONCE(g_host_dev);
	const void *pmapping;
	u32 off;

	d->matched = false;
	if (!hdev || !READ_ONCE(hdev->active))
		return 0;

#ifdef CONFIG_X86
	pmapping = (const void *)regs->si;
	off = (u32)regs->dx;
#elif defined(CONFIG_ARM64)
	pmapping = (const void *)regs->regs[1];
	off = (u32)regs->regs[2];
#else
	return 0;
#endif

	if (vgsp_nv_reg_needs_hook(hdev, off) &&
	    vgsp_nv_mapping_matches(hdev, pmapping)) {
		d->matched = true;
		d->off = off;
	}
	return 0;
}

static int vgsp_nv_rd32_ret(struct kretprobe_instance *ri,
			    struct pt_regs *regs)
{
	struct vgsp_nv_reg_rp_data *d = (struct vgsp_nv_reg_rp_data *)ri->data;
	struct vgsp_host_video_dev *hdev = READ_ONCE(g_host_dev);
	u32 val = 0;

	if (!d->matched || !hdev || !hdev->vgpu)
		return 0;

	atomic64_inc(&hdev->reg_port_traps);
	if (hdev->pdisp_iomap &&
	    d->off >= VGSP_HOST_PDISP_BASE && d->off < VGSP_HOST_PDISP_END)
		val = readl(hdev->pdisp_iomap + (d->off - VGSP_HOST_PDISP_BASE));
	else
		nv_vgpu_bar_emul_read(hdev->vgpu, 0, d->off, &val, sizeof(val));

#ifdef CONFIG_X86
	regs->ax = val;
#elif defined(CONFIG_ARM64)
	regs->regs[0] = val;
#endif
	return 0;
}

static void vgsp_host_attach_nv_reg_probes(struct vgsp_host_video_dev *hdev)
{
	int rc1, rc2;

	if (hdev->nv_reg_probes_active)
		return;

	memset(&hdev->nv_wr32_rp, 0, sizeof(hdev->nv_wr32_rp));
	memset(&hdev->nv_rd32_rp, 0, sizeof(hdev->nv_rd32_rp));

	hdev->nv_wr32_rp.kp.symbol_name = "nvidia:osDevWriteReg032";
	hdev->nv_wr32_rp.entry_handler = vgsp_nv_wr32_entry;
	hdev->nv_wr32_rp.handler = vgsp_nv_wr32_ret;
	hdev->nv_wr32_rp.data_size = sizeof(struct vgsp_nv_reg_rp_data);
	hdev->nv_wr32_rp.maxactive = 16;

	hdev->nv_rd32_rp.kp.symbol_name = "nvidia:osDevReadReg032";
	hdev->nv_rd32_rp.entry_handler = vgsp_nv_rd32_entry;
	hdev->nv_rd32_rp.handler = vgsp_nv_rd32_ret;
	hdev->nv_rd32_rp.data_size = sizeof(struct vgsp_nv_reg_rp_data);
	hdev->nv_rd32_rp.maxactive = 16;

	rc1 = register_kretprobe(&hdev->nv_wr32_rp);
	if (rc1)
		return;

	rc2 = register_kretprobe(&hdev->nv_rd32_rp);
	if (rc2) {
		unregister_kretprobe(&hdev->nv_wr32_rp);
		return;
	}

	hdev->nv_reg_probes_active = true;
	pr_info("attached SEC2/PDISP register-port probes to stock nvidia.ko\n");
}

static void vgsp_host_detach_nv_reg_probes(struct vgsp_host_video_dev *hdev)
{
	if (!hdev->nv_reg_probes_active)
		return;

	unregister_kretprobe(&hdev->nv_rd32_rp);
	unregister_kretprobe(&hdev->nv_wr32_rp);
	hdev->nv_reg_probes_active = false;
}

static int vgsp_host_mod_notify(struct notifier_block *nb,
				unsigned long action, void *data)
{
	struct vgsp_host_video_dev *hdev =
		container_of(nb, struct vgsp_host_video_dev, mod_nb);
	struct module *mod = data;

	if (!mod || strcmp(mod->name, "nvidia") != 0)
		return NOTIFY_DONE;

	if (action == MODULE_STATE_COMING)
		vgsp_host_attach_nv_reg_probes(hdev);
	else if (action == MODULE_STATE_GOING)
		vgsp_host_detach_nv_reg_probes(hdev);

	return NOTIFY_DONE;
}

/*
 * ============================================================
 * 5. Physical Display GSP-RM RPC Forwarder (HDMI / DP / eDP)
 * ============================================================
 */

bool vgsp_host_disp_is_display_class(u32 class_id)
{
	if (!vgsp_host_disp_pt_active())
		return false;

	switch (class_id) {
	case 0x0073:	/* NV04_DISPLAY_COMMON */
	case 0xc372:	/* NVC372_DISPLAY_SW */
	/* Turing DISP v04.00 */
	case 0xc570:	/* NVC570_DISPLAY */
	case 0xc573:	/* NVC573_DISP_CAPABILITIES */
	case 0xc57a:	/* NVC57A_CURSOR_CHANNEL_PIO */
	case 0xc57b:	/* NVC57B_WINDOW_IMM_CHANNEL_DMA */
	case 0xc57d:	/* NVC57D_CORE_CHANNEL_DMA */
	case 0xc57e:	/* NVC57E_WINDOW_CHANNEL_DMA */
	/* Ampere / Ada DISP */
	case 0xc670:
	case 0xc673:
	case 0xc67a:
	case 0xc67b:
	case 0xc67d:
	case 0xc67e:
	case 0xc770:
	case 0xc77d:
	case 0xc77e:
	/* Blackwell DISP (GB100 / GB202 / GB10B) */
	case 0xc970:
	case 0xc973:
	case 0xc97a:
	case 0xc97b:
	case 0xc97d:
	case 0xc97e:
	case 0xca70:
	case 0xca73:
	case 0xca7a:
	case 0xca7b:
	case 0xca7d:
	case 0xca7e:
	case 0xcb70:
	case 0xcb73:
	case 0xcb7a:
	case 0xcb7b:
	case 0xcb7d:
	case 0xcb7e:
		return true;
	default:
		return false;
	}
}

bool vgsp_host_disp_is_display_ctrl(u32 cmd)
{
	u32 cls = cmd >> 16;

	if (!vgsp_host_disp_pt_active())
		return false;

	/* NV0073 (display common: EDID, heads, connectors, DP AUX, hotplug, OR) */
	if (cls == 0x0073U)
		return true;

	/* NV0080_CTRL_CMD_DISP_* (0x008004xx) */
	if ((cmd & 0xffffff00U) == 0x00800400U)
		return true;

	/* NVC370 / NVC372 / NVC570..NVCB70 display object controls */
	if (cls == 0xc370U || cls == 0xc372U ||
	    cls == 0xc570U || cls == 0xc670U || cls == 0xc770U ||
	    cls == 0xc970U || cls == 0xca70U || cls == 0xcb70U)
		return true;

	/* NV2080_CTRL_CMD_DISP_* (0x208004xx) */
	if ((cmd & 0xffffff00U) == 0x20800400U)
		return true;

	/* Explicit NV2080_CTRL_CMD_INTERNAL_DISP* allowlist (never trap MEMSYS/BUS/GR). */
	switch (cmd) {
	case 0x20800a01U: /* INTERNAL_DISPLAY_GET_STATIC_INFO */
	case 0x20800a49U: /* INTERNAL_DISPLAY_WRITE_INST_MEM */
	case 0x20800a4bU: /* INTERNAL_DISPLAY_GET_IP_VERSION */
	case 0x20800a4dU: /* INTERNAL_DISPLAY_SETUP_RG_LINE_INTR */
	case 0x20800a54U: /* INTERNAL_DISPLAY_SET_IMP_INIT_INFO */
	case 0x20800a58U: /* INTERNAL_DISPLAY_CHANNEL_PUSHBUFFER */
	case 0x20800a5dU: /* INTERNAL_DISPLAY_GET_ACTIVE_DISPLAY_DEVICES */
	case 0x20800a76U: /* INTERNAL_DISPLAY_PRE_UNIX_CONSOLE */
	case 0x20800a77U: /* INTERNAL_DISPLAY_POST_UNIX_CONSOLE */
	case 0x20800adcU: /* INTERNAL_DISP_PINSETS_TO_LOCKPINS */
	case 0x20800adeU: /* INTERNAL_DISP_SET_SLI_LINK_GPIO_SW_CONTROL */
	case 0x20800af0U: /* INTERNAL_DISPLAY_ACPI_SUBSYSTEM_ACTIVATED */
	case 0x20800af1U: /* INTERNAL_DISPLAY_PRE_MODESET */
	case 0x20800af2U: /* INTERNAL_DISPLAY_POST_MODESET */
		return true;
	default:
		return false;
	}
}

static struct vgsp_host_disp_handle *
vgsp_host_disp_find_locked(struct vgsp_host_video_dev *hdev,
			   u32 host_client, u32 host_handle)
{
	unsigned int i;

	for (i = 0; i < VGSP_HOST_DISP_MAX_HANDLES; i++) {
		struct vgsp_host_disp_handle *e = &hdev->disp_handles[i];

		if (e->in_use && e->host_client == host_client &&
		    e->host_handle == host_handle)
			return e;
	}
	return NULL;
}

static struct vgsp_host_disp_handle *
vgsp_host_disp_alloc_slot_locked(struct vgsp_host_video_dev *hdev)
{
	unsigned int i;

	for (i = 0; i < VGSP_HOST_DISP_MAX_HANDLES; i++) {
		if (!hdev->disp_handles[i].in_use)
			return &hdev->disp_handles[i];
	}
	return NULL;
}

static void vgsp_host_ensure_vram_slice(struct vgsp_host_video_dev *hdev)
{
	struct nv_vgpu_device *vgpu = hdev ? hdev->vgpu : NULL;
	u64 slice_off = 0, slice_bytes = 0, fb_pa = 0;

	if (!hdev || !vgpu || vgpu->is_gb10b ||
	    (hdev->vram_slice_allocated && READ_ONCE(vgpu->gddr6_slice_valid)))
		return;
	if (!gsp_phys_gddr6_enabled())
		return;

	mutex_lock(&hdev->disp_lock);
	if (!hdev->vram_slice_allocated || !READ_ONCE(vgpu->gddr6_slice_valid)) {
		if (!gsp_phys_gddr6_slice_alloc(vgpu, vgpu->fb_emul_size,
						&slice_off, &slice_bytes) &&
		    !gsp_phys_gddr6_fb_pa(slice_off, slice_bytes, 0, &fb_pa)) {
			vgpu->gddr6_slice_off = slice_off;
			vgpu->gddr6_slice_bytes = slice_bytes;
			WRITE_ONCE(vgpu->gddr6_slice_valid, true);
			gsp_phys_verbatim_fb_ensure_state(vgpu);
			hdev->host_vram_pma_base = fb_pa;
			hdev->host_vram_size = slice_bytes;
			hdev->vram_slice_allocated = true;
			pr_info("host GDDR6 VRAM slice reserved: [0x%llx..0x%llx) (%llu MiB)\n",
				fb_pa, fb_pa + slice_bytes, slice_bytes >> 20);
		}
	}
	mutex_unlock(&hdev->disp_lock);
}

/*
 * Translate ADDR_FBMEM offsets in display internal controls so physical
 * NV_PDISP scans out strictly inside the host client's GDDR6 VRAM partition.
 */
static int vgsp_host_disp_translate_fb_ctrl(struct vgsp_host_video_dev *hdev,
					    u32 phys_client, u32 cmd,
					    u8 *params, u32 len)
{
	/* NV2080_CTRL_CMD_INTERNAL_DISPLAY_WRITE_INST_MEM (0x20800a49) */
	if (cmd == 0x20800a49U && len >= 24U) {
		u32 addr_space = vgsp_get_le32(params + 16);
		u64 pa = vgsp_get_le64(params + 0);
		u64 sz = vgsp_get_le64(params + 8);

		if (addr_space == 2U /* ADDR_FBMEM */) {
			u64 track_sz = clamp_t(u64, sz ? sz : 0x10000ULL,
					       0x10000ULL, 0x40000ULL);

			vgsp_host_ensure_vram_slice(hdev);
			if (pa >= hdev->host_vram_size ||
			    pa + track_sz > hdev->host_vram_size)
				return -EACCES;
			mutex_lock(&hdev->disp_inst_lock);
			if (!hdev->disp_inst_last || hdev->disp_inst_size != track_sz) {
				kvfree(hdev->disp_inst_last);
				kvfree(hdev->disp_inst_tx);
				hdev->disp_inst_last = kvzalloc(track_sz, GFP_KERNEL);
				hdev->disp_inst_tx = kvzalloc(track_sz, GFP_KERNEL);
			}
			hdev->disp_inst_fb_pa = pa;
			hdev->disp_inst_size = track_sz;
			hdev->disp_inst_phys_client = phys_client;
			if (hdev->disp_inst_last)
				memset(hdev->disp_inst_last, 0xff, track_sz);
			WRITE_ONCE(hdev->disp_inst_active,
				   hdev->disp_inst_last && hdev->disp_inst_tx);
			mutex_unlock(&hdev->disp_inst_lock);
			pr_info("display inst_mem registered: fb=0x%llx -> phys_fb=0x%llx size=0x%llx\n",
				pa, hdev->host_vram_pma_base + pa, track_sz);
			vgsp_put_le64(hdev->host_vram_pma_base + pa, params + 0);
		}
	}

	/* NV2080_CTRL_CMD_INTERNAL_DISPLAY_CHANNEL_PUSHBUFFER (0x20800a58) */
	if (cmd == 0x20800a58U && len >= 24U) {
		u32 addr_space = vgsp_get_le32(params + 0);
		u64 pa = vgsp_get_le64(params + 8);

		if (len >= 37U) {
			u64 lim = vgsp_get_le64(params + 16);
			u32 hclass = vgsp_get_le32(params + 28);
			u32 inst = vgsp_get_le32(params + 32);
			bool valid = params[36] != 0;

			vgsp_host_disp_note_pb(hdev, hclass, inst, pa, lim,
					       addr_space, valid);
		}
		if (addr_space == 2U /* ADDR_FBMEM */) {
			vgsp_host_ensure_vram_slice(hdev);
			if (pa >= hdev->host_vram_size)
				return -EACCES;
			vgsp_put_le64(hdev->host_vram_pma_base + pa, params + 8);
		}
	}

	return 0;
}

static bool vgsp_host_disp_is_root_disp_class(u32 class_id)
{
	return class_id == 0xc570U || class_id == 0xc670U ||
	       class_id == 0xc770U || class_id == 0xc970U ||
	       class_id == 0xca70U || class_id == 0xcb70U;
}

static void vgsp_host_disp_phys_free(u32 phys_client, u32 phys_parent,
				     u32 phys_handle)
{
	u8 req[16];
	void *rsp = NULL;
	u32 rsp_len = 0;

	if (!phys_client || !phys_handle)
		return;
	memset(req, 0, sizeof(req));
	vgsp_put_le32(phys_client, req + 0);
	vgsp_put_le32(phys_parent, req + 4);
	vgsp_put_le32(phys_handle, req + 8);
	(void)gsp_phys_backend_rpc(GSPRM_RPC_FUNC_FREE, req, sizeof(req),
				   &rsp, &rsp_len, 1000);
	kfree(rsp);
}

bool vgsp_host_disp_forward_alloc(struct gsp_emu_context *ctx,
				  u32 h_client, u32 h_parent, u32 h_object,
				  u32 class_id, const u8 *params,
				  u32 params_size, u32 flags, u32 sequence)
{
	struct vgsp_host_video_dev *hdev;
	struct gsp_phys_backend_static_config *snap = NULL;
	struct vgsp_host_disp_handle *parent_map, *slot;
	u32 phys_parent, phys_obj, req_len, rsp_len = 0, out_status = 0;
	u32 reuse_client = 0, reuse_handle = 0;
	u8 *fwd_req = NULL, *reply = NULL;
	void *rsp = NULL;
	int ret;

	if (!ctx || !ctx->vgpu || !ctx->vgpu->is_host_client ||
	    ctx->vgpu->is_gb10b)
		return false;

	hdev = ctx->vgpu->host_priv;
	if (!hdev || !hdev->active || !vgsp_host_disp_pt_active())
		return false;

	if (params_size > 4096U)
		goto fallback;

	vgsp_host_sync_disp_inst_mem(ctx->vgpu);

	snap = kmalloc(sizeof(*snap), GFP_KERNEL);
	if (!snap || gsp_phys_backend_static_get(snap))
		goto fallback;

	mutex_lock(&hdev->disp_lock);
	parent_map = vgsp_host_disp_find_locked(hdev, h_client, h_parent);
	if (parent_map) {
		phys_parent = parent_map->phys_handle;
	} else if (class_id == 0x0073U || class_id == 0xc372U ||
		   vgsp_host_disp_is_root_disp_class(class_id)) {
		phys_parent = snap->h_internal_device;
	} else {
		mutex_unlock(&hdev->disp_lock);
		goto fallback;
	}

	/*
	 * Physical GSP-RM permits only one NV04_DISPLAY_COMMON (0x0073), one
	 * root display object (0xc570..0xcb70), and one NVC372_DISPLAY_SW
	 * (0xc372) per internal device. Reuse the live physical singleton so
	 * multiple host RM clients (nvidia.ko, nvidia-smi, nvidia-modeset,
	 * Xorg) never collide with NV_ERR_STATE_IN_USE (0x63).
	 */
	if (class_id == 0x0073U && hdev->phys_disp_common_handle) {
		reuse_client = hdev->phys_disp_common_client;
		reuse_handle = hdev->phys_disp_common_handle;
	} else if (vgsp_host_disp_is_root_disp_class(class_id) &&
		   hdev->phys_disp_obj_handle &&
		   hdev->phys_disp_obj_class == class_id) {
		reuse_client = hdev->phys_disp_obj_client;
		reuse_handle = hdev->phys_disp_obj_handle;
	} else if (class_id == 0xc372U && hdev->phys_disp_sw_handle) {
		reuse_client = hdev->phys_disp_sw_client;
		reuse_handle = hdev->phys_disp_sw_handle;
	}

	slot = vgsp_host_disp_find_locked(hdev, h_client, h_object);
	if (!slot)
		slot = vgsp_host_disp_alloc_slot_locked(hdev);
	if (!slot) {
		mutex_unlock(&hdev->disp_lock);
		goto fallback;
	}

	if (reuse_handle) {
		u32 rep_len = 32U + params_size;

		slot->in_use = true;
		slot->shared_phys = true;
		slot->host_client = h_client;
		slot->host_parent = h_parent;
		slot->host_handle = h_object;
		slot->class_id = class_id;
		slot->phys_client = reuse_client;
		slot->phys_parent = phys_parent;
		slot->phys_handle = reuse_handle;
		mutex_unlock(&hdev->disp_lock);

		reply = kzalloc(rep_len, GFP_KERNEL);
		if (!reply)
			goto fallback;
		vgsp_put_le32(h_client, reply + 0);
		vgsp_put_le32(h_parent, reply + 4);
		vgsp_put_le32(h_object, reply + 8);
		vgsp_put_le32(class_id, reply + 12);
		vgsp_put_le32(0, reply + 16);
		vgsp_put_le32(params_size, reply + 20);
		vgsp_put_le32(flags, reply + 24);
		if (params_size && params)
			memcpy(reply + 32, params, params_size);
		gsp_rm_emu_send_reply(ctx, GSPRM_RPC_FUNC_GSP_RM_ALLOC,
				      sequence, 0, reply, rep_len);
		kfree(reply);
		kfree(snap);
		atomic64_inc(&hdev->disp_alloc_fwd);
		return true;
	}

	phys_obj = hdev->next_phys_handle++;
	mutex_unlock(&hdev->disp_lock);

	/* rpc_gsp_rm_alloc_v03_00 fixed header is 32 bytes (params @ +32). */
	req_len = 32U + params_size;
	fwd_req = kzalloc(req_len, GFP_KERNEL);
	if (!fwd_req)
		goto fallback;

	vgsp_put_le32(snap->h_internal_client, fwd_req + 0);
	vgsp_put_le32(phys_parent, fwd_req + 4);
	vgsp_put_le32(phys_obj, fwd_req + 8);
	vgsp_put_le32(class_id, fwd_req + 12);
	vgsp_put_le32(0, fwd_req + 16);		/* status */
	vgsp_put_le32(params_size, fwd_req + 20);
	vgsp_put_le32(flags, fwd_req + 24);
	vgsp_put_le32(0, fwd_req + 28);		/* reserved */
	if (params_size && params)
		memcpy(fwd_req + 32, params, params_size);

	ret = gsp_phys_backend_rpc(GSPRM_RPC_FUNC_GSP_RM_ALLOC, fwd_req,
				   req_len, &rsp, &rsp_len, 1000);
	kfree(fwd_req);
	if (ret || !rsp || rsp_len < 32U) {
		pr_info_ratelimited("phys display alloc class=0x%x parent=0x%x rpc ret=%d (fallback)\n",
				    class_id, phys_parent, ret);
		kfree(rsp);
		goto fallback;
	}

	out_status = vgsp_get_le32((u8 *)rsp + 16);
	if (out_status != 0) {
		pr_info_ratelimited("phys display alloc class=0x%x parent=0x%x failed status=0x%x (fallback)\n",
				    class_id, phys_parent, out_status);
		kfree(rsp);
		goto fallback;
	}

	mutex_lock(&hdev->disp_lock);
	slot->in_use = true;
	slot->shared_phys = (class_id == 0x0073U || class_id == 0xc372U ||
			     vgsp_host_disp_is_root_disp_class(class_id));
	slot->host_client = h_client;
	slot->host_parent = h_parent;
	slot->host_handle = h_object;
	slot->class_id = class_id;
	slot->phys_client = snap->h_internal_client;
	slot->phys_parent = phys_parent;
	slot->phys_handle = phys_obj;
	if (class_id == 0x0073U) {
		hdev->phys_disp_common_client = snap->h_internal_client;
		hdev->phys_disp_common_handle = phys_obj;
	} else if (vgsp_host_disp_is_root_disp_class(class_id)) {
		hdev->phys_disp_obj_client = snap->h_internal_client;
		hdev->phys_disp_obj_handle = phys_obj;
		hdev->phys_disp_obj_class = class_id;
	} else if (class_id == 0xc372U) {
		hdev->phys_disp_sw_client = snap->h_internal_client;
		hdev->phys_disp_sw_handle = phys_obj;
	}
	mutex_unlock(&hdev->disp_lock);

	if ((vgsp_host_disp_is_core_chan(class_id) ||
	     vgsp_host_disp_is_win_chan(class_id)) &&
	    params && params_size >= 4U)
		vgsp_host_disp_note_alloc(hdev, h_client, h_object, class_id,
					  vgsp_get_le32(params));

	pr_info("phys display alloc OK class=0x%x host=(0x%x,0x%x) -> phys=0x%x\n",
		class_id, h_client, h_object, phys_obj);

	reply = kzalloc(rsp_len, GFP_KERNEL);
	if (!reply) {
		kfree(rsp);
		goto fallback;
	}
	memcpy(reply, rsp, rsp_len);
	/* Rewrite physical handles back to the host client's handle domain. */
	vgsp_put_le32(h_client, reply + 0);
	vgsp_put_le32(h_parent, reply + 4);
	vgsp_put_le32(h_object, reply + 8);

	gsp_rm_emu_send_reply(ctx, GSPRM_RPC_FUNC_GSP_RM_ALLOC, sequence, 0,
			      reply, rsp_len);
	kfree(reply);
	kfree(rsp);
	kfree(snap);
	atomic64_inc(&hdev->disp_alloc_fwd);
	return true;

fallback:
	kfree(snap);
	atomic64_inc(&hdev->disp_alloc_fallback);
	return false;
}

bool vgsp_host_disp_forward_ctrl(struct gsp_emu_context *ctx,
				 u32 h_client, u32 h_object, u32 cmd,
				 u32 params_size, u32 flags,
				 u32 client_hdr_size, const u8 *req_params,
				 u32 sequence)
{
	struct vgsp_host_video_dev *hdev;
	struct gsp_phys_backend_static_config *snap = NULL;
	struct vgsp_host_disp_handle *obj_map;
	const u32 phys_hdr = (ctx->vgpu && ctx->vgpu->is_gb10b) ? 40U : 24U;
	u32 phys_client, phys_obj, out_status, out_ps, rsp_len = 0;
	u32 reply_ps;
	bool adapt_0a01_32 = false;
	bool adapt_010c_20 = false;
	u8 *fwd_req = NULL, *reply = NULL;
	void *rsp = NULL;
	int ret;

	if (!ctx || !ctx->vgpu || !ctx->vgpu->is_host_client ||
	    ctx->vgpu->is_gb10b)
		return false;

	hdev = ctx->vgpu->host_priv;
	if (!hdev || !hdev->active || !vgsp_host_disp_pt_active())
		return false;

	if (params_size > 65536U)
		goto fallback;

	if (cmd != 0x20800a49U)
		vgsp_host_sync_disp_inst_mem(ctx->vgpu);

	snap = kmalloc(sizeof(*snap), GFP_KERNEL);
	if (!snap || gsp_phys_backend_static_get(snap))
		goto fallback;

	mutex_lock(&hdev->disp_lock);
	obj_map = vgsp_host_disp_find_locked(hdev, h_client, h_object);
	if (obj_map) {
		phys_client = obj_map->phys_client;
		phys_obj = obj_map->phys_handle;
	} else if ((cmd >> 16) == 0x2080U) {
		phys_client = snap->h_internal_client;
		phys_obj = snap->h_internal_subdevice;
	} else if ((cmd >> 16) == 0x0080U) {
		phys_client = snap->h_internal_client;
		phys_obj = snap->h_internal_device;
	} else {
		mutex_unlock(&hdev->disp_lock);
		goto fallback;
	}
	mutex_unlock(&hdev->disp_lock);

	fwd_req = kvzalloc(phys_hdr + params_size, GFP_KERNEL);
	if (!fwd_req)
		goto fallback;

	vgsp_put_le32(phys_client, fwd_req + 0);
	vgsp_put_le32(phys_obj, fwd_req + 4);
	vgsp_put_le32(cmd, fwd_req + 8);
	vgsp_put_le32(0, fwd_req + 12);		/* status */
	vgsp_put_le32(params_size, fwd_req + 16);
	vgsp_put_le32(flags, fwd_req + 20);
	if (params_size && req_params) {
		memcpy(fwd_req + phys_hdr, req_params, params_size);
		if (vgsp_host_disp_translate_fb_ctrl(hdev, phys_client, cmd,
						     fwd_req + phys_hdr,
						     params_size)) {
			kvfree(fwd_req);
			goto fallback;
		}
	}

	ret = gsp_phys_backend_rpc(GSPRM_RPC_FUNC_GSP_RM_CONTROL, fwd_req,
				   phys_hdr + params_size, &rsp, &rsp_len,
				   1000);
	kvfree(fwd_req);
	if (ret || !rsp || rsp_len < phys_hdr) {
		kfree(rsp);
		goto fallback;
	}

	out_status = vgsp_get_le32((u8 *)rsp + 12);
	out_ps = vgsp_get_le32((u8 *)rsp + 16);
	if (out_ps > rsp_len - phys_hdr)
		out_ps = rsp_len - phys_hdr;

	/*
	 * 610/620+ clients removed NvBool bFbRemapperEnabled (+8..11) from
	 * NV2080_CTRL_INTERNAL_DISPLAY_GET_STATIC_INFO_PARAMS (0x20800a01),
	 * shrinking params_size from 36 B (570 GSP-RM) to 32 B. If physical
	 * GSP-RM rejects 32 B with NV_ERR_INVALID_ARGUMENT (0x1f), retry at
	 * 36 B and repack bytes [0..7] + [12..35] back into 32 B.
	 */
	if (cmd == 0x20800a01U && params_size == 32U && out_status == 0x1fU) {
		void *rsp2 = NULL;
		u32 rsp2_len = 0;
		u8 *req2 = kvzalloc(phys_hdr + 36U, GFP_KERNEL);

		if (req2) {
			vgsp_put_le32(phys_client, req2 + 0);
			vgsp_put_le32(phys_obj, req2 + 4);
			vgsp_put_le32(cmd, req2 + 8);
			vgsp_put_le32(0, req2 + 12);
			vgsp_put_le32(36U, req2 + 16);
			vgsp_put_le32(flags, req2 + 20);
			ret = gsp_phys_backend_rpc(GSPRM_RPC_FUNC_GSP_RM_CONTROL,
						   req2, phys_hdr + 36U,
						   &rsp2, &rsp2_len, 1000);
			kvfree(req2);
			if (!ret && rsp2 && rsp2_len >= phys_hdr + 36U) {
				kfree(rsp);
				rsp = rsp2;
				rsp_len = rsp2_len;
				out_status = vgsp_get_le32((u8 *)rsp + 12);
				out_ps = vgsp_get_le32((u8 *)rsp + 16);
				if (out_ps > rsp_len - phys_hdr)
					out_ps = rsp_len - phys_hdr;
				if (!out_status && out_ps >= 36U)
					adapt_0a01_32 = true;
			} else {
				kfree(rsp2);
			}
		}
	}

	/*
	 * 620+ clients extended NV0073_CTRL_SYSTEM_GET_ACTIVE_PARAMS
	 * (0x73010c) from 16 B (570 GSP-RM) to 20 B with one trailing u32.
	 * If physical GSP-RM rejects 20 B with NV_ERR_INVALID_ARGUMENT (0x1f),
	 * retry at 16 B and zero-pad bytes [16..19] in the 20-byte reply.
	 */
	if (cmd == 0x73010cU && params_size == 20U && out_status == 0x1fU &&
	    req_params) {
		void *rsp2 = NULL;
		u32 rsp2_len = 0;
		u8 *req2 = kvzalloc(phys_hdr + 16U, GFP_KERNEL);

		if (req2) {
			vgsp_put_le32(phys_client, req2 + 0);
			vgsp_put_le32(phys_obj, req2 + 4);
			vgsp_put_le32(cmd, req2 + 8);
			vgsp_put_le32(0, req2 + 12);
			vgsp_put_le32(16U, req2 + 16);
			vgsp_put_le32(flags, req2 + 20);
			memcpy(req2 + phys_hdr, req_params, 16U);
			ret = gsp_phys_backend_rpc(GSPRM_RPC_FUNC_GSP_RM_CONTROL,
						   req2, phys_hdr + 16U,
						   &rsp2, &rsp2_len, 1000);
			kvfree(req2);
			if (!ret && rsp2 && rsp2_len >= phys_hdr + 16U) {
				kfree(rsp);
				rsp = rsp2;
				rsp_len = rsp2_len;
				out_status = vgsp_get_le32((u8 *)rsp + 12);
				out_ps = vgsp_get_le32((u8 *)rsp + 16);
				if (out_ps > rsp_len - phys_hdr)
					out_ps = rsp_len - phys_hdr;
				if (!out_status && out_ps >= 16U)
					adapt_010c_20 = true;
			} else {
				kfree(rsp2);
			}
		}
	}

	if (adapt_0a01_32)
		reply_ps = 32U;
	else if (adapt_010c_20)
		reply_ps = 20U;
	else
		reply_ps = out_ps;
	reply = kvzalloc(client_hdr_size + reply_ps, GFP_KERNEL);
	if (!reply) {
		kfree(rsp);
		goto fallback;
	}
	vgsp_put_le32(h_client, reply + 0);
	vgsp_put_le32(h_object, reply + 4);
	vgsp_put_le32(cmd, reply + 8);
	vgsp_put_le32(out_status, reply + 12);
	vgsp_put_le32(reply_ps, reply + 16);
	vgsp_put_le32(flags, reply + 20);
	if (adapt_0a01_32) {
		memcpy(reply + client_hdr_size, (u8 *)rsp + phys_hdr, 8U);
		memcpy(reply + client_hdr_size + 8U,
		       (u8 *)rsp + phys_hdr + 12U, 24U);
	} else if (adapt_010c_20) {
		memcpy(reply + client_hdr_size, (u8 *)rsp + phys_hdr, 16U);
	} else if (reply_ps) {
		memcpy(reply + client_hdr_size, (u8 *)rsp + phys_hdr,
		       reply_ps);
	}

	if (out_status == 0x1fU)
		pr_info_ratelimited("phys display ctrl EINVAL cmd=0x%x in_ps=%u out_ps=%u\n",
				    cmd, params_size, out_ps);

	if (cmd == 0x730107U || cmd == 0x730108U || cmd == 0x730245U ||
	    cmd == 0x20800a01U) {
		u32 w0 = (reply_ps >= 4U) ?
			 vgsp_get_le32(reply + client_hdr_size + 0) : 0;
		u32 w1 = (reply_ps >= 8U) ?
			 vgsp_get_le32(reply + client_hdr_size + 4) : 0;
		u32 w2 = (reply_ps >= 12U) ?
			 vgsp_get_le32(reply + client_hdr_size + 8) : 0;

		pr_info_ratelimited("phys display ctrl cmd=0x%x status=0x%x ps=%u w=[0x%x 0x%x 0x%x]%s\n",
				    cmd, out_status, reply_ps, w0, w1, w2,
				    adapt_0a01_32 ? " (36B->32B)" : "");
	}

	gsp_rm_emu_send_reply(ctx, GSPRM_RPC_FUNC_GSP_RM_CONTROL, sequence, 0,
			      reply, client_hdr_size + reply_ps);
	kvfree(reply);
	kfree(rsp);
	kfree(snap);
	atomic64_inc(&hdev->disp_ctrl_fwd);
	return true;

fallback:
	kfree(snap);
	atomic64_inc(&hdev->disp_ctrl_fallback);
	return false;
}

void vgsp_host_disp_free_client(struct nv_vgpu_device *vgpu, u32 h_client)
{
	struct vgsp_host_video_dev *hdev;
	unsigned int i;

	if (!vgpu || !vgpu->is_host_client)
		return;

	hdev = vgpu->host_priv;
	if (!hdev)
		return;

	vgsp_host_disp_clear_chans(hdev, h_client, 0);
	mutex_lock(&hdev->disp_lock);
	for (i = 0; i < VGSP_HOST_DISP_MAX_HANDLES; i++) {
		if (hdev->disp_handles[i].in_use &&
		    hdev->disp_handles[i].host_client == h_client) {
			bool shared = hdev->disp_handles[i].shared_phys;
			u32 pc = hdev->disp_handles[i].phys_client;
			u32 pp = hdev->disp_handles[i].phys_parent;
			u32 ph = hdev->disp_handles[i].phys_handle;

			hdev->disp_handles[i].in_use = false;
			if (!shared && pc && ph) {
				mutex_unlock(&hdev->disp_lock);
				vgsp_host_disp_phys_free(pc, pp, ph);
				mutex_lock(&hdev->disp_lock);
			}
		}
	}
	mutex_unlock(&hdev->disp_lock);
}

void vgsp_host_disp_free_object(struct nv_vgpu_device *vgpu, u32 h_client,
				u32 h_object)
{
	struct vgsp_host_video_dev *hdev;
	unsigned int i;

	if (!vgpu || !vgpu->is_host_client || !h_client)
		return;
	if (h_object == h_client) {
		vgsp_host_disp_free_client(vgpu, h_client);
		return;
	}

	hdev = vgpu->host_priv;
	if (!hdev)
		return;

	vgsp_host_disp_clear_chans(hdev, h_client, h_object);
	mutex_lock(&hdev->disp_lock);
	for (i = 0; i < VGSP_HOST_DISP_MAX_HANDLES; i++) {
		struct vgsp_host_disp_handle *e = &hdev->disp_handles[i];

		if (e->in_use && e->host_client == h_client &&
		    e->host_handle == h_object) {
			bool shared = e->shared_phys;
			u32 pc = e->phys_client;
			u32 pp = e->phys_parent;
			u32 ph = e->phys_handle;

			e->in_use = false;
			mutex_unlock(&hdev->disp_lock);
			if (!shared && pc && ph)
				vgsp_host_disp_phys_free(pc, pp, ph);
			return;
		}
	}
	mutex_unlock(&hdev->disp_lock);
}

void vgsp_host_on_reset(struct nv_vgpu_device *vgpu)
{
	struct vgsp_host_video_dev *hdev;
	unsigned int i;

	if (!vgpu || !vgpu->is_host_client)
		return;

	hdev = vgpu->host_priv;
	if (!hdev)
		return;

	{
		unsigned long bflags;

		spin_lock_irqsave(&hdev->bar2_sync_lock, bflags);
		WRITE_ONCE(hdev->bar2_resetting, true);
		WRITE_ONCE(hdev->bar2_pte_found, false);
		hdev->bar2_pte_off = 0;
		hdev->bar2_state_inited = false;
		hdev->bar2_diag_logs = 0;
		if (hdev->bar2_last_valid && hdev->bar2_n_pages)
			memset(hdev->bar2_last_valid, 0, hdev->bar2_n_pages);
		if (hdev->bar2_last_fb_pa && hdev->bar2_n_pages)
			memset(hdev->bar2_last_fb_pa, 0,
			       (size_t)hdev->bar2_n_pages * sizeof(u64));
		spin_unlock_irqrestore(&hdev->bar2_sync_lock, bflags);

		if (vgpu->bars[3].vaddr && vgpu->bars[3].size)
			memset(vgpu->bars[3].vaddr, 0, vgpu->bars[3].size);
		if (hdev->bar2_shadow && hdev->bar2_n_pages)
			memset(hdev->bar2_shadow, 0,
			       (size_t)hdev->bar2_n_pages * PAGE_SIZE);

		spin_lock_irqsave(&hdev->bar2_sync_lock, bflags);
		WRITE_ONCE(hdev->bar2_resetting, false);
		spin_unlock_irqrestore(&hdev->bar2_sync_lock, bflags);
	}
	vgsp_host_disp_clear_chans(hdev, 0, 0);
	{
		struct nv_vgpu_bar_emul_ctx *bctx = vgpu->bar_emul_ctx;

		if (bctx) {
			unsigned long iflags;

			spin_lock_irqsave(&bctx->shadow_lock, iflags);
			memset(hdev->intr_leaf_en, 0, sizeof(hdev->intr_leaf_en));
			memset(hdev->intr_top_en, 0, sizeof(hdev->intr_top_en));
			hdev->disp_irq_asserted = false;
			spin_unlock_irqrestore(&bctx->shadow_lock, iflags);
		}
	}
	if (hdev->scanout_wq)
		cancel_work_sync(&hdev->scanout_work);
	mutex_lock(&hdev->disp_inst_lock);
	WRITE_ONCE(hdev->disp_inst_active, false);
	WRITE_ONCE(hdev->scanout_fb_pa, 0);
	WRITE_ONCE(hdev->scanout_fb_size, 0);
	mutex_lock(&hdev->scanout_lock);
	WRITE_ONCE(hdev->scanout_sync_ns, 0);
	for (i = 0; i < VGSP_HOST_MAX_SCANOUT_BUFS; i++) {
		hdev->scanout_bufs[i].valid = false;
		hdev->scanout_bufs[i].inited = false;
		hdev->scanout_bufs[i].unchanged_streak = 0U;
	}
	mutex_unlock(&hdev->scanout_lock);
	mutex_unlock(&hdev->disp_inst_lock);
	mutex_lock(&hdev->disp_lock);
	hdev->vram_slice_allocated = false;
	for (i = 0; i < VGSP_HOST_DISP_MAX_HANDLES; i++) {
		if (!hdev->disp_handles[i].in_use)
			continue;
		if (!hdev->disp_handles[i].shared_phys &&
		    hdev->disp_handles[i].phys_client &&
		    hdev->disp_handles[i].phys_handle) {
			u32 pc = hdev->disp_handles[i].phys_client;
			u32 pp = hdev->disp_handles[i].phys_parent;
			u32 ph = hdev->disp_handles[i].phys_handle;

			hdev->disp_handles[i].in_use = false;
			mutex_unlock(&hdev->disp_lock);
			vgsp_host_disp_phys_free(pc, pp, ph);
			mutex_lock(&hdev->disp_lock);
		} else {
			hdev->disp_handles[i].in_use = false;
		}
	}
	mutex_unlock(&hdev->disp_lock);
}

/*
 * ============================================================
 * 6. Debugfs Read-Only Telemetry (/sys/kernel/debug/vgsp/host-video-state)
 * ============================================================
 */

static void vgsp_host_get_active_scanout(struct vgsp_host_video_dev *hdev,
					 u64 *pa_out, u64 *sz_out)
{
	u64 fb_pa = READ_ONCE(hdev->scanout_fb_pa);
	u64 fb_sz = READ_ONCE(hdev->scanout_fb_size);

	if (hdev->pdisp_iomap && hdev->host_vram_size) {
		u32 w;

		for (w = 0; w < 8U; w++) {
			u32 st = readl(hdev->pdisp_iomap +
				       (VGSP_HOST_PDISP_CHNSTATUS_WIN -
					VGSP_HOST_PDISP_BASE) + w * 4U);
			u32 aoff, base256, lim256;
			u64 pbase, plim, base, span;

			if ((st & 0x0c000000U) == 0U)
				continue;
			aoff = (VGSP_HOST_UDISP_WIN_ARMED_BASE -
				VGSP_HOST_PDISP_BASE) +
			       w * VGSP_HOST_UDISP_WIN_ARMED_STRIDE;
			base256 = readl(hdev->pdisp_iomap + aoff +
					VGSP_HOST_UDISP_WIN_ARMED_FB0);
			lim256 = readl(hdev->pdisp_iomap + aoff +
				       VGSP_HOST_UDISP_WIN_ARMED_LIM0);
			if (!base256 || !lim256 || lim256 < base256)
				continue;
			pbase = (u64)base256 << 8;
			plim = (u64)lim256 << 8;
			if (pbase < hdev->host_vram_pma_base)
				continue;
			base = pbase - hdev->host_vram_pma_base;
			span = (plim - pbase) + 256ULL;
			if (span >= 0x100000ULL &&
			    base + span <= hdev->host_vram_size) {
				fb_pa = base;
				fb_sz = span;
				break;
			}
		}
	}

	*pa_out = fb_pa;
	*sz_out = fb_sz;
}

static int vgsp_host_state_show(struct seq_file *m, void *v)
{
	struct vgsp_host_video_dev *hdev = m->private;

	if (!hdev)
		return 0;

	seq_printf(m, "active=%u domain=0x%04x vpdev=%s phys=%s\n",
		   hdev->active, hdev->domain_nr,
		   hdev->vpdev ? pci_name(hdev->vpdev) : "(none)",
		   hdev->phys_pdev ? pci_name(hdev->phys_pdev) : "(none)");
	seq_printf(m, "vbar0=0x%llx..0x%llx hybrid_vmap=%p\n",
		   (u64)hdev->vbar0_res.start, (u64)hdev->vbar0_res.end,
		   hdev->hybrid_bar0);
	seq_printf(m, "vbar1_valid=%u vbar1=0x%llx..0x%llx vbar3_valid=%u\n",
		   hdev->vbar1_valid,
		   (u64)hdev->vbar1_res.start, (u64)hdev->vbar1_res.end,
		   hdev->vbar3_valid);
	seq_printf(m, "host_vram_pma=0x%llx host_vram_mb=%llu disp_passthrough=%u\n",
		   hdev->host_vram_pma_base, hdev->host_vram_size >> 20,
		   vgsp_host_disp_pt_active());
	seq_printf(m, "msi_virq=%u msi_enabled=%u irq_injections=%lld\n",
		   hdev->msi_virq, hdev->msi_enabled,
		   atomic64_read(&hdev->irq_injections));
	seq_printf(m, "ioremap_redirects=%lld iounmap_restores=%lld reg_port_traps=%lld mmap_redirects=%lld vmf_redirects=%lld\n",
		   atomic64_read(&hdev->ioremap_redirects),
		   atomic64_read(&hdev->iounmap_restores),
		   atomic64_read(&hdev->reg_port_traps),
		   atomic64_read(&hdev->mmap_redirects),
		   atomic64_read(&hdev->vmf_redirects));
	{
		u32 sn = 0, si;

		for (si = 0; si < VGSP_HOST_MAX_SCANOUT_BUFS; si++) {
			if (READ_ONCE(hdev->scanout_bufs[si].valid))
				sn++;
		}
		seq_printf(m, "disp_alloc_fwd=%lld disp_alloc_fb=%lld disp_ctrl_fwd=%lld disp_ctrl_fb=%lld disp_inst_syncs=%lld disp_niso_coh=%u disp_flip_events=%lld disp_vblank_irqs=%lld disp_awaken_irqs=%lld scanout_n=%u scanout_syncs=%lld/%lldB\n",
			   atomic64_read(&hdev->disp_alloc_fwd),
			   atomic64_read(&hdev->disp_alloc_fallback),
			   atomic64_read(&hdev->disp_ctrl_fwd),
			   atomic64_read(&hdev->disp_ctrl_fallback),
			   atomic64_read(&hdev->disp_inst_syncs),
			   READ_ONCE(hdev->disp_niso_coh_count),
			   atomic64_read(&hdev->disp_flip_events),
			   atomic64_read(&hdev->disp_vblank_irqs),
			   atomic64_read(&hdev->disp_awaken_irqs),
			   sn,
			   atomic64_read(&hdev->scanout_sync_ops),
			   atomic64_read(&hdev->scanout_sync_bytes));
	}
	if (hdev->pdisp_iomap) {
		u64 s_pa = 0, s_sz = 0;
		u32 d0 = readl(hdev->pdisp_iomap + 0x6330U);
		u32 d1 = readl(hdev->pdisp_iomap + 0x6b30U);
		u32 d2 = readl(hdev->pdisp_iomap + 0x7330U);
		u32 d3 = readl(hdev->pdisp_iomap + 0x7b30U);
		u32 idisp = readl(hdev->pdisp_iomap +
				  (VGSP_HOST_PDISP_INTR_DISPATCH -
				   VGSP_HOST_PDISP_BASE));
		u32 h3_en = readl(hdev->pdisp_iomap +
				  (VGSP_HOST_PDISP_EN_HEAD_BASE -
				   VGSP_HOST_PDISP_BASE) + 12U);
		u32 h3_st = readl(hdev->pdisp_iomap +
				  (VGSP_HOST_PDISP_STAT_HEAD_BASE -
				   VGSP_HOST_PDISP_BASE) + 12U);
		u32 c_st = readl(hdev->pdisp_iomap +
				 (VGSP_HOST_PDISP_STAT_CTRL_DISP -
				  VGSP_HOST_PDISP_BASE));

		vgsp_host_get_active_scanout(hdev, &s_pa, &s_sz);
		seq_printf(m, "pdisp_rg_dpca=[h0=0x%08x h1=0x%08x h2=0x%08x h3=0x%08x] scanout_fb=0x%llx size=0x%llx\n",
			   d0, d1, d2, d3, s_pa, s_sz);
		seq_printf(m, "pdisp_intr=[disp=0x%x h3_en=0x%x h3_st=0x%x ctrl=0x%x leaf4_en=0x%x asserted=%u]\n",
			   idisp, h3_en, h3_st, c_st,
			   READ_ONCE(hdev->intr_leaf_en[4]),
			   READ_ONCE(hdev->disp_irq_asserted));
	}
	return 0;
}

static ssize_t vgsp_host_scanout_write(struct file *file,
				       const char __user *ubuf,
				       size_t count, loff_t *ppos)
{
	struct vgsp_host_video_dev *hdev = file->private_data;
	struct nv_vgpu_device *vgpu;
	u64 fb_pa, fb_sz, pos = (u64)*ppos;
	u8 *kbuf;
	size_t chunk_max = 1024U * 1024U;
	size_t done = 0;
	int ret = 0;

	if (!hdev || !READ_ONCE(hdev->active))
		return -ENODEV;
	vgpu = hdev->vgpu;
	if (!vgpu || !READ_ONCE(vgpu->gddr6_slice_valid))
		return -ENODEV;

	vgsp_host_get_active_scanout(hdev, &fb_pa, &fb_sz);
	if (!fb_sz || pos >= fb_sz)
		return -EINVAL;
	if (count > fb_sz - pos)
		count = (size_t)(fb_sz - pos);
	if (!count)
		return 0;

	kbuf = kvmalloc(min(count, chunk_max), GFP_KERNEL);
	if (!kbuf)
		return -ENOMEM;

	while (done < count) {
		size_t n = min(count - done, chunk_max);

		if (copy_from_user(kbuf, ubuf + done, n)) {
			ret = -EFAULT;
			break;
		}
		ret = gsp_phys_gddr6_copy_to_fb(vgpu->gddr6_slice_off,
						vgpu->gddr6_slice_bytes,
						fb_pa + pos + done, kbuf, n);
		if (ret)
			break;
		done += n;
	}

	kvfree(kbuf);
	if (ret)
		return ret;
	*ppos += (loff_t)done;
	return (ssize_t)done;
}

static ssize_t vgsp_host_scanout_read(struct file *file,
				      char __user *ubuf,
				      size_t count, loff_t *ppos)
{
	struct vgsp_host_video_dev *hdev = file->private_data;
	struct nv_vgpu_device *vgpu;
	u64 fb_pa, fb_sz, pos = (u64)*ppos;
	u8 *kbuf;
	size_t chunk_max = 1024U * 1024U;
	size_t done = 0;
	int ret = 0;

	if (!hdev || !READ_ONCE(hdev->active))
		return -ENODEV;
	vgpu = hdev->vgpu;
	if (!vgpu || !READ_ONCE(vgpu->gddr6_slice_valid))
		return -ENODEV;

	vgsp_host_get_active_scanout(hdev, &fb_pa, &fb_sz);
	if (!fb_sz || pos >= fb_sz)
		return 0;
	if (count > fb_sz - pos)
		count = (size_t)(fb_sz - pos);
	if (!count)
		return 0;

	kbuf = kvmalloc(min(count, chunk_max), GFP_KERNEL);
	if (!kbuf)
		return -ENOMEM;

	while (done < count) {
		size_t n = min(count - done, chunk_max);

		ret = gsp_phys_gddr6_copy_from_fb(vgpu->gddr6_slice_off,
						  vgpu->gddr6_slice_bytes,
						  fb_pa + pos + done, kbuf, n);
		if (ret)
			break;
		if (copy_to_user(ubuf + done, kbuf, n)) {
			ret = -EFAULT;
			break;
		}
		done += n;
	}

	kvfree(kbuf);
	if (ret)
		return ret;
	*ppos += (loff_t)done;
	return (ssize_t)done;
}

static const struct file_operations vgsp_host_scanout_fops = {
	.owner	= THIS_MODULE,
	.open	= simple_open,
	.read	= vgsp_host_scanout_read,
	.write	= vgsp_host_scanout_write,
	.llseek	= default_llseek,
};

static int vgsp_host_state_open(struct inode *inode, struct file *file)
{
	return single_open(file, vgsp_host_state_show, inode->i_private);
}

static const struct file_operations vgsp_host_state_fops = {
	.owner		= THIS_MODULE,
	.open		= vgsp_host_state_open,
	.read		= seq_read,
	.llseek		= seq_lseek,
	.release	= single_release,
};

/*
 * ============================================================
 * 7. Lifecycle: Start & Stop Host Virtual vGSP PCI Device
 * ============================================================
 */

static int vgsp_host_find_free_domain(void)
{
	int dom;

	for (dom = VGSP_HOST_PCI_DOMAIN_BASE; dom < 0xffff; dom++) {
		if (!pci_find_bus(dom, 0))
			return dom;
	}
	return -ENOSPC;
}

static int vgsp_host_alloc_vbar0_resource(struct vgsp_host_video_dev *hdev,
					  struct pci_dev *phys_pdev)
{
	struct pci_host_bridge *root_bridge = pci_find_host_bridge(phys_pdev->bus);
	struct resource_entry *win;
	int ret = -ENOSPC;

	hdev->vbar0_res.name = "vgsp-host-bar0";
	hdev->vbar0_res.flags = IORESOURCE_MEM;

	/* Prefer a free BAR0-aligned 32-bit PCI MMIO gap inside the host bridge. */
	if (root_bridge) {
		resource_list_for_each_entry(win, &root_bridge->windows) {
			struct resource *r = win->res;

			if ((r->flags & IORESOURCE_MEM) &&
			    !(r->flags & IORESOURCE_MEM_64) &&
			    r->end <= 0xffffffffULL) {
				ret = allocate_resource(r, &hdev->vbar0_res,
							hdev->vbar0_size,
							r->start, r->end,
							hdev->vbar0_size,
							NULL, NULL);
				if (!ret)
					break;
			}
		}
	}

	/* Fallback: allocate from top-level iomem_resource below 4 GiB. */
	if (ret)
		ret = allocate_resource(&iomem_resource, &hdev->vbar0_res,
					hdev->vbar0_size,
					0x20000000ULL, 0xfdffffffULL,
					hdev->vbar0_size, NULL, NULL);
	if (!ret)
		hdev->vbar0_allocated = true;

	return ret;
}

static int vgsp_host_init_vgpu_client(struct vgsp_host_video_dev *hdev,
				      struct pci_dev *phys_pdev)
{
	struct nv_vgpu_device *vgpu;
	int ret;

	vgpu = kzalloc(sizeof(*vgpu), GFP_KERNEL);
	if (!vgpu)
		return -ENOMEM;

	vgpu->is_host_client = true;
	vgpu->host_priv = hdev;
	vgpu->pdev = pci_dev_get(phys_pdev);
	vgpu->arch = gsp_phys_gpu_arch();
	/* Die data of the claimed board, as an mdev on it would get. */
	vgpu->ga10x = vgsp_arch_is_ga10x_or_ada(vgpu->arch) ?
		      vgsp_ga10x_variant(phys_pdev->device) : NULL;
	vgpu->is_gb10b = (vgpu->arch == VGSP_ARCH_GB10B);
	vgpu->fb_emul_size = (u64)clamp_t(unsigned int,
					  vgsp_host_vram_mb_effective(),
					  512U, 8192U) << 20;
	vgpu->state = NV_VGPU_STATE_INITIALIZING;
	vgpu->stall_vec_gsp = U32_MAX;
	vgpu->nonstall_vec_gr0 = U32_MAX;
	vgpu->nonstall_vec_ce_any = U32_MAX;
	mutex_init(&vgpu->lock);
	spin_lock_init(&vgpu->trigger_lock);
	init_rwsem(&vgpu->vfio_io_rwsem);
	init_waitqueue_head(&vgpu->vfio_dev_close_wait);
	atomic_set(&vgpu->vfio_closing, 0);
	atomic_set(&vgpu->vfio_dev_open_count, 1);

	ret = nv_vgpu_bar_init(vgpu);
	if (ret)
		goto err_put;

	/* Align emulated BAR metadata with the virtual host PCI device BARs. */
	vgpu->bars[0].gpa = hdev->vbar0_res.start;
	vgpu->bars[0].size = resource_size(&hdev->vbar0_res);
	if (hdev->vbar1_valid) {
		vgpu->bars[1].gpa = hdev->vbar1_res.start;
		vgpu->bars[1].size = resource_size(&hdev->vbar1_res);
	}
	if (hdev->vbar3_valid) {
		vgpu->bars[3].gpa = hdev->vbar3_res.start;
		vgpu->bars[3].size = resource_size(&hdev->vbar3_res);
	}

	ret = nv_vgpu_memory_init(vgpu);
	if (ret)
		goto err_bar;

	ret = gsp_emu_init(vgpu);
	if (ret)
		goto err_mem;

	vgpu->state = NV_VGPU_STATE_READY;
	hdev->vgpu = vgpu;
	hdev->host_vram_pma_base = 0x4000000ULL;
	hdev->host_vram_size = vgpu->fb_emul_size;
	return 0;

err_mem:
	nv_vgpu_memory_cleanup(vgpu);
err_bar:
	nv_vgpu_bar_cleanup(vgpu);
err_put:
	pci_dev_put(vgpu->pdev);
	kfree(vgpu);
	return ret;
}

static void vgsp_host_cleanup_vgpu_client(struct vgsp_host_video_dev *hdev)
{
	struct nv_vgpu_device *vgpu = hdev->vgpu;
	unsigned long flags;

	if (!vgpu)
		return;

	spin_lock_irqsave(&vgsp_host_vgpu_lock, flags);
	if (g_host_vgpu_dev == hdev)
		g_host_vgpu_dev = NULL;
	atomic_set(&vgpu->vfio_closing, 1);
	atomic_set(&vgpu->vfio_dev_open_count, 0);
	spin_unlock_irqrestore(&vgsp_host_vgpu_lock, flags);

	wait_event(hdev->vgpu_users_wq, atomic_read(&hdev->vgpu_users) == 0);

	gsp_emu_cleanup(vgpu);
	gsp_phys_verbatim_vgpu_cleanup(vgpu);
	gsp_sema_service_vgpu_cleanup(vgpu);
	if (hdev->vram_slice_allocated) {
		WRITE_ONCE(vgpu->gddr6_slice_valid, false);
		gsp_phys_gddr6_slice_free(vgpu);
		hdev->vram_slice_allocated = false;
	}
	nv_vgpu_memory_cleanup(vgpu);
	nv_vgpu_bar_cleanup(vgpu);
	if (vgpu->pdev)
		pci_dev_put(vgpu->pdev);
	kfree(vgpu);
	hdev->vgpu = NULL;
}

int vgsp_host_video_start(struct pci_dev *phys_pdev)
{
	struct pci_host_bridge *bridge;
	struct vgsp_host_video_dev *hdev;
	resource_size_t host_bar1_len;
	int ret;

	if (!vgsp_exp_host_video_enabled() || !phys_pdev)
		return 0;

	mutex_lock(&vgsp_host_lock);
	if (g_host_dev) {
		mutex_unlock(&vgsp_host_lock);
		return 0;
	}

	hdev = kzalloc(sizeof(*hdev), GFP_KERNEL);
	if (!hdev) {
		mutex_unlock(&vgsp_host_lock);
		return -ENOMEM;
	}

	hdev->phys_pdev = pci_dev_get(phys_pdev);
	hdev->phys_bar0_start = pci_resource_start(phys_pdev, 0);
	hdev->phys_bar0_len = pci_resource_len(phys_pdev, 0);
	hdev->vbar0_size = (hdev->phys_bar0_len >= (64ULL << 20)) ?
			   (64ULL << 20) : VGSP_HOST_BAR0_DEFAULT_SIZE;
	hdev->next_phys_handle = 0x5d000001U;
	spin_lock_init(&hdev->map_lock);
	spin_lock_init(&hdev->bar2_sync_lock);
	spin_lock_init(&hdev->disp_chan_lock);
	mutex_init(&hdev->disp_lock);
	mutex_init(&hdev->disp_inst_lock);
	mutex_init(&hdev->scanout_lock);
	INIT_WORK(&hdev->scanout_work, vgsp_host_scanout_work_fn);
	hdev->scanout_wq = alloc_ordered_workqueue("vgsp-scanout", WQ_HIGHPRI);
	init_irq_work(&hdev->irq_work, vgsp_host_irq_work_fn);
	atomic_set(&hdev->vgpu_users, 0);
	init_waitqueue_head(&hdev->vgpu_users_wq);
	hdev->disp_pb_buf = kzalloc(PAGE_SIZE, GFP_KERNEL);
	hdev->disp_notif_cur = kzalloc(PAGE_SIZE, GFP_KERNEL);
	hdev->disp_notif_last = kvzalloc(VGSP_HOST_DISP_MAX_CHANS * PAGE_SIZE,
					 GFP_KERNEL);

	hdev->domain_nr = vgsp_host_find_free_domain();
	if (hdev->domain_nr < 0) {
		ret = hdev->domain_nr;
		goto err_free;
	}

	ret = vgsp_host_alloc_vbar0_resource(hdev, phys_pdev);
	if (ret) {
		pr_err("failed to allocate 16 MiB virtual BAR0 aperture: %d\n",
		       ret);
		goto err_free;
	}

	/* Carve non-overlapping lower slice of physical BAR1 (real VRAM). */
	host_bar1_len = vgsp_host_video_bar1_reserve_len(phys_pdev);
	if (host_bar1_len) {
		hdev->vbar1_res.name = "vgsp-host-bar1";
		hdev->vbar1_res.start = pci_resource_start(phys_pdev, 1);
		hdev->vbar1_res.end = hdev->vbar1_res.start + host_bar1_len - 1;
		hdev->vbar1_res.flags = pci_resource_flags(phys_pdev, 1) &
					~IORESOURCE_SIZEALIGN;
		if (!request_resource(&phys_pdev->resource[1], &hdev->vbar1_res))
			hdev->vbar1_valid = true;
		else
			pr_warn("could not attach host BAR1 child resource\n");
	}

	/* Carve physical BAR3 slice when present (discrete GPUs). */
	if (pci_resource_len(phys_pdev, 3) >= (16ULL << 20)) {
		hdev->vbar3_res.name = "vgsp-host-bar3";
		hdev->vbar3_res.start = pci_resource_start(phys_pdev, 3);
		hdev->vbar3_res.end = pci_resource_end(phys_pdev, 3);
		hdev->vbar3_res.flags = pci_resource_flags(phys_pdev, 3) &
					~IORESOURCE_SIZEALIGN;
		if (!request_resource(&phys_pdev->resource[3], &hdev->vbar3_res))
			hdev->vbar3_valid = true;
		else
			pr_warn("could not attach host BAR3 child resource\n");
	}

	ret = vgsp_host_init_vgpu_client(hdev, phys_pdev);
	if (ret) {
		pr_err("host vGPU client init failed: %d\n", ret);
		goto err_bar0_res;
	}

	if (hdev->vgpu && hdev->vgpu->bars[3].size >= PAGE_SIZE) {
		u32 np = (u32)(hdev->vgpu->bars[3].size >> PAGE_SHIFT);

		hdev->bar2_last_valid = kvzalloc(np, GFP_KERNEL);
		hdev->bar2_last_fb_pa = kvcalloc(np, sizeof(u64), GFP_KERNEL);
		hdev->bar2_shadow = kvzalloc((size_t)np * PAGE_SIZE,
					     GFP_KERNEL);
		if (hdev->bar2_last_valid && hdev->bar2_last_fb_pa &&
		    hdev->bar2_shadow) {
			hdev->bar2_n_pages = np;
		} else {
			kvfree(hdev->bar2_last_valid);
			kvfree(hdev->bar2_last_fb_pa);
			kvfree(hdev->bar2_shadow);
			hdev->bar2_last_valid = NULL;
			hdev->bar2_last_fb_pa = NULL;
			hdev->bar2_shadow = NULL;
		}
	}

	hdev->scanout_hash_pool = kvcalloc(VGSP_HOST_MAX_SCANOUT_BUFS *
					   VGSP_HOST_SCANOUT_MAX_STRIPES,
					   sizeof(u64), GFP_KERNEL);
	if (hdev->scanout_hash_pool) {
		unsigned int si;

		for (si = 0; si < VGSP_HOST_MAX_SCANOUT_BUFS; si++)
			hdev->scanout_bufs[si].stripe_hash =
				hdev->scanout_hash_pool +
				si * VGSP_HOST_SCANOUT_MAX_STRIPES;
	}

	ret = vgsp_host_build_hybrid_bar0(hdev);
	if (ret) {
		pr_err("hybrid BAR0 vmap build failed: %d\n", ret);
		goto err_vgpu;
	}

	WRITE_ONCE(g_host_dev, hdev);

	ret = vgsp_host_register_ioremap_probes(hdev);
	if (ret)
		goto err_hybrid;

	hdev->mod_nb.notifier_call = vgsp_host_mod_notify;
	if (!register_module_notifier(&hdev->mod_nb))
		hdev->mod_nb_registered = true;
	/* Also attach immediately if stock nvidia.ko is already loaded. */
	vgsp_host_attach_nv_reg_probes(hdev);

	ret = vgsp_host_create_msi_domain(hdev);
	if (ret) {
		pr_err("MSI domain creation failed: %d\n", ret);
		goto err_probes;
	}

	vgsp_host_cfg_init(hdev);

	hdev->busn_res = (struct resource){
		.name	= "vgsp-host-busn",
		.start	= 0,
		.end	= 0,
		.flags	= IORESOURCE_BUS | IORESOURCE_PCI_FIXED,
	};

	bridge = pci_alloc_host_bridge(0);
	if (!bridge) {
		ret = -ENOMEM;
		goto err_msi;
	}

	bridge->dev.parent = &phys_pdev->dev;
	bridge->ops = &vgsp_host_pci_ops;
	bridge->busnr = 0;
	bridge->domain_nr = hdev->domain_nr;
	bridge->msi_domain = 1;
	dev_set_msi_domain(&bridge->dev, hdev->msi_domain);
#ifdef CONFIG_X86
	hdev->sysdata.domain = hdev->domain_nr;
	hdev->sysdata.node = pcibus_to_node(phys_pdev->bus);
	bridge->sysdata = &hdev->sysdata;
#elif defined(CONFIG_ARM64)
	/*
	 * arm64 ACPI pcibios_root_bridge_prepare() casts bus->sysdata to
	 * struct pci_config_window * and checks cfg->parent == NULL (the
	 * mainline pci-hyperv pattern).
	 */
	hdev->cfg_win.parent = NULL;
	bridge->sysdata = &hdev->cfg_win;
#else
	bridge->sysdata = hdev;
#endif
	pci_add_resource(&bridge->windows, &hdev->busn_res);
	pci_add_resource(&bridge->windows, &hdev->vbar0_res);
	if (hdev->vbar1_valid)
		pci_add_resource(&bridge->windows, &hdev->vbar1_res);
	if (hdev->vbar3_valid)
		pci_add_resource(&bridge->windows, &hdev->vbar3_res);

	pci_lock_rescan_remove();
	ret = pci_scan_root_bus_bridge(bridge);
	if (ret) {
		pci_unlock_rescan_remove();
		pci_free_host_bridge(bridge);
		goto err_msi;
	}
	hdev->vbus = bridge->bus;
	hdev->domain_nr = pci_domain_nr(hdev->vbus);

	dev_set_msi_domain(&hdev->vbus->dev, hdev->msi_domain);
	pci_assign_unassigned_bus_resources(hdev->vbus);
	hdev->vpdev = pci_get_slot(hdev->vbus, 0);
	if (hdev->vpdev) {
		dev_set_msi_domain(&hdev->vpdev->dev, hdev->msi_domain);
		set_dma_ops(&hdev->vpdev->dev, &vgsp_host_dma_ops);
#ifdef CONFIG_ARCH_HAS_DMA_COHERENCE_CHECK
		hdev->vpdev->dev.dma_coherent = phys_pdev->dev.dma_coherent;
#elif defined(CONFIG_ARM64)
		hdev->vpdev->dev.dma_coherent = phys_pdev->dev.dma_coherent;
#endif
	}
	WRITE_ONCE(hdev->active, true);
	{
		unsigned long flags;

		spin_lock_irqsave(&vgsp_host_vgpu_lock, flags);
		g_host_vgpu_dev = hdev;
		spin_unlock_irqrestore(&vgsp_host_vgpu_lock, flags);
	}
	pci_bus_add_devices(hdev->vbus);
	pci_unlock_rescan_remove();

	hdev->dbg_dir = debugfs_create_dir("vgsp-host", NULL);
	if (!IS_ERR_OR_NULL(hdev->dbg_dir)) {
		hdev->dbg_entry = debugfs_create_file("state", 0444,
						      hdev->dbg_dir, hdev,
						      &vgsp_host_state_fops);
		hdev->dbg_scanout = debugfs_create_file("scanout-fb", 0600,
							hdev->dbg_dir, hdev,
							&vgsp_host_scanout_fops);
	}

	pr_info("experimental host vGSP PCI device online: %s (phys=%s, vbar0=0x%llx, vbar1=%llu MiB, vram=%llu MiB)\n",
		hdev->vpdev ? pci_name(hdev->vpdev) : "(none)",
		pci_name(phys_pdev), (u64)hdev->vbar0_res.start,
		hdev->vbar1_valid ?
			(u64)(resource_size(&hdev->vbar1_res) >> 20) : 0ULL,
		hdev->host_vram_size >> 20);
	mutex_unlock(&vgsp_host_lock);
	return 0;

err_msi:
	vgsp_host_destroy_msi_domain(hdev);
err_probes:
	vgsp_host_detach_nv_reg_probes(hdev);
	if (hdev->mod_nb_registered) {
		unregister_module_notifier(&hdev->mod_nb);
		hdev->mod_nb_registered = false;
	}
	vgsp_host_unregister_ioremap_probes(hdev);
err_hybrid:
	WRITE_ONCE(g_host_dev, NULL);
	vgsp_host_destroy_hybrid_bar0(hdev);
err_vgpu:
	if (hdev->scanout_wq) {
		cancel_work_sync(&hdev->scanout_work);
		destroy_workqueue(hdev->scanout_wq);
		hdev->scanout_wq = NULL;
	}
	kvfree(hdev->scanout_hash_pool);
	hdev->scanout_hash_pool = NULL;
	kvfree(hdev->bar2_last_valid);
	kvfree(hdev->bar2_last_fb_pa);
	kvfree(hdev->bar2_shadow);
	hdev->bar2_last_valid = NULL;
	hdev->bar2_last_fb_pa = NULL;
	hdev->bar2_shadow = NULL;
	vgsp_host_cleanup_vgpu_client(hdev);
err_bar0_res:
	if (hdev->vbar3_valid) {
		release_resource(&hdev->vbar3_res);
		hdev->vbar3_valid = false;
	}
	if (hdev->vbar1_valid) {
		release_resource(&hdev->vbar1_res);
		hdev->vbar1_valid = false;
	}
	if (hdev->vbar0_allocated) {
		release_resource(&hdev->vbar0_res);
		hdev->vbar0_allocated = false;
	}
err_free:
	if (hdev->scanout_wq) {
		cancel_work_sync(&hdev->scanout_work);
		destroy_workqueue(hdev->scanout_wq);
		hdev->scanout_wq = NULL;
	}
	kvfree(hdev->disp_notif_last);
	hdev->disp_notif_last = NULL;
	kfree(hdev->disp_notif_cur);
	hdev->disp_notif_cur = NULL;
	kfree(hdev->disp_pb_buf);
	hdev->disp_pb_buf = NULL;
	pci_dev_put(hdev->phys_pdev);
	kfree(hdev);
	mutex_unlock(&vgsp_host_lock);
	return ret;
}

void vgsp_host_video_stop(void)
{
	struct vgsp_host_video_dev *hdev;

	mutex_lock(&vgsp_host_lock);
	hdev = g_host_dev;
	if (!hdev) {
		mutex_unlock(&vgsp_host_lock);
		return;
	}

	WRITE_ONCE(hdev->active, false);
	WRITE_ONCE(hdev->msi_enabled, false);
	if (hdev->scanout_wq) {
		cancel_work_sync(&hdev->scanout_work);
		destroy_workqueue(hdev->scanout_wq);
		hdev->scanout_wq = NULL;
	}
	debugfs_remove_recursive(hdev->dbg_dir);
	hdev->dbg_scanout = NULL;
	hdev->dbg_entry = NULL;
	hdev->dbg_dir = NULL;

	/* Detach stock nvidia.ko (if bound) and remove virtual PCI root bus. */
	if (hdev->vpdev) {
		pci_dev_put(hdev->vpdev);
		hdev->vpdev = NULL;
	}
	if (hdev->vbus) {
		pci_lock_rescan_remove();
		pci_stop_root_bus(hdev->vbus);
		pci_remove_root_bus(hdev->vbus);
		pci_unlock_rescan_remove();
		hdev->vbus = NULL;
	}

	irq_work_sync(&hdev->irq_work);
	vgsp_host_destroy_msi_domain(hdev);
	vgsp_host_detach_nv_reg_probes(hdev);
	if (hdev->mod_nb_registered) {
		unregister_module_notifier(&hdev->mod_nb);
		hdev->mod_nb_registered = false;
	}
	vgsp_host_unregister_ioremap_probes(hdev);
	WRITE_ONCE(g_host_dev, NULL);
	vgsp_host_destroy_hybrid_bar0(hdev);
	vgsp_host_cleanup_vgpu_client(hdev);
	kvfree(hdev->scanout_hash_pool);
	hdev->scanout_hash_pool = NULL;
	kvfree(hdev->bar2_last_valid);
	kvfree(hdev->bar2_last_fb_pa);
	kvfree(hdev->bar2_shadow);
	hdev->bar2_last_valid = NULL;
	hdev->bar2_last_fb_pa = NULL;
	hdev->bar2_shadow = NULL;
	kvfree(hdev->disp_notif_last);
	hdev->disp_notif_last = NULL;
	kfree(hdev->disp_notif_cur);
	hdev->disp_notif_cur = NULL;
	kfree(hdev->disp_pb_buf);
	hdev->disp_pb_buf = NULL;
	kvfree(hdev->disp_inst_last);
	kvfree(hdev->disp_inst_tx);
	hdev->disp_inst_last = NULL;
	hdev->disp_inst_tx = NULL;

	if (hdev->vbar3_valid) {
		release_resource(&hdev->vbar3_res);
		hdev->vbar3_valid = false;
	}
	if (hdev->vbar1_valid) {
		release_resource(&hdev->vbar1_res);
		hdev->vbar1_valid = false;
	}
	if (hdev->vbar0_allocated) {
		release_resource(&hdev->vbar0_res);
		hdev->vbar0_allocated = false;
	}

	pci_dev_put(hdev->phys_pdev);
	kfree(hdev);
	pr_info("experimental host vGSP PCI device torn down cleanly\n");
	mutex_unlock(&vgsp_host_lock);
}
