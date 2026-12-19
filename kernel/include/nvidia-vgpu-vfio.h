/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _NVIDIA_VGPU_VFIO_H_
#define _NVIDIA_VGPU_VFIO_H_

#include <linux/types.h>
#include <linux/mutex.h>
#include <linux/rwsem.h>
#include <linux/list.h>
#include <linux/workqueue.h>
#include <linux/vfio.h>
#include <linux/mdev.h>
#include <linux/pci.h>
#include <linux/dma-mapping.h>
#include <linux/atomic.h>
#include "vgsp_kv_isolation.h"

struct address_space;
struct mm_struct;
struct page;
struct vm_area_struct;

#define VGSP_VERSION "1.0.6"
#define VGSP_NAME "vgsp"

#define NVIDIA_VGPU_VFIO_VERSION VGSP_VERSION
#define NVIDIA_VGPU_VFIO_NAME VGSP_NAME

#define NVIDIA_VGPU_MAX_VF_COUNT 32
#define NVIDIA_VGPU_MAX_REGIONS 8
#define NVIDIA_VGPU_MAX_IRQS 32

#define NV_VGPU_MAX_REGIONS NVIDIA_VGPU_MAX_REGIONS
#define NV_VGPU_MAX_IRQS NVIDIA_VGPU_MAX_IRQS

#define NV_VGPU_BAR0_SIZE (16 * 1024 * 1024)
#define NV_VGPU_BAR0_SIZE_GB10B (64 * 1024 * 1024)
#define NV_VGPU_BAR0_SIZE_GB202 (64 * 1024 * 1024)

/*
 * Physical / virtual GPU silicon family supported by vgsp.ko.
 * Orthogonal axes:
 *   - is_blackwell (GB10B | GB202): 57-bit GMMU v3, 64 MiB BAR0, CA6F GPFIFO
 *   - is_0fb       (GB10B only):    unified LPDDR5X (no discrete GDDR BAR1)
 *   - has_fb       (TU104 | GA102 | GB202): discrete GDDR6/6X/7 Host PMA
 */
enum vgsp_gpu_arch {
	VGSP_ARCH_TU104 = 0,	/* Turing TU104/TU102 (RTX 2080/S/Ti, 0x1ed3) */
	VGSP_ARCH_GA102 = 1,	/* Ampere GA102 (RTX 3090, 0x2204) */
	VGSP_ARCH_GB10B = 2,	/* Blackwell SoC GB10/GB20B (DGX Spark, 0x2e12) */
	VGSP_ARCH_GB202 = 3,	/* Blackwell PCIe GB202 (RTX 5090, 0x2b85) */
};

static inline enum vgsp_gpu_arch vgsp_arch_from_pci_dev(u16 dev_id)
{
	switch (dev_id) {
	case 0x2204u:
		return VGSP_ARCH_GA102;
	case 0x2e12u:
		return VGSP_ARCH_GB10B;
	case 0x2b85u:
		return VGSP_ARCH_GB202;
	default:
		return VGSP_ARCH_TU104;
	}
}

static inline bool vgsp_arch_is_ga102(enum vgsp_gpu_arch a)
{
	return a == VGSP_ARCH_GA102;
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

static inline const char *vgsp_arch_name(enum vgsp_gpu_arch a)
{
	switch (a) {
	case VGSP_ARCH_GA102: return "GA102";
	case VGSP_ARCH_GB10B: return "GB10B";
	case VGSP_ARCH_GB202: return "GB202";
	default:              return "TU104";
	}
}
/*
 * BAR1 (VRAM aperture) and the emulated framebuffer size. These two move
 * together: the guest derives its BAR1 size from fbLength
 * (kbusInitBarsSize_VF: pciBarSizes[1] = pGpu->fbLength), and its vidmem
 * address space is [0, fbLength). The shadow backing bars[1].vaddr is
 * NV_VGPU_BAR1_SIZE, so any guest vidmem PA the emulation translates must
 * stay inside it. 512 MiB gives UVM enough headroom after its own
 * reservations to satisfy the acceptance program's 3x4 MiB vadd buffers
 * (at 256 MiB the guest reported only ~5 MiB free).
 */
#define NV_VGPU_BAR1_SIZE (512 * 1024 * 1024)
#define NV_VGPU_EMUL_FB_SIZE (512ULL * 1024 * 1024)
#define NV_VGPU_BAR2_SIZE (32 * 1024 * 1024)
#define NV_VGPU_BAR3_SIZE (32 * 1024 * 1024)

enum nv_vgpu_type {
	NV_VGPU_TYPE_UNKNOWN = 0,
	NV_VGPU_TYPE_AMPERE,
	NV_VGPU_TYPE_HOPPER,
	NV_VGPU_TYPE_TURING,
	NV_VGPU_TYPE_PASCAL,
	NV_VGPU_TYPE_MAXWELL,
	NV_VGPU_TYPE_KEPLER,
};

enum nv_vgpu_state {
	NV_VGPU_STATE_UNINITIALIZED = 0,
	NV_VGPU_STATE_INITIALIZING,
	NV_VGPU_STATE_READY,
	NV_VGPU_STATE_RUNNING,
	NV_VGPU_STATE_SUSPENDED,
	NV_VGPU_STATE_ERROR,
	NV_VGPU_STATE_MIGRATING,
};

struct nv_vgpu_bar {
	u64 gpa;
	u64 size;
	u64 iova;
	void *vaddr;
	bool mapped;
	bool trapped;
	/*
	 * True when vaddr is a host-RAM shadow (vzalloc) owned by this module
	 * instead of an ioremap'd physical BAR. Guest mappings must then remap
	 * the shadow's own pages; a real BAR must never be exposed to the
	 * guest outside the supervised physical claim.
	 */
	bool emulated;
	struct mutex lock;
};

struct nv_vgpu_irq {
	int virq;
	int type;
	bool masked;
	struct eventfd_ctx *trigger;
	struct irq_domain *domain;
};

struct nv_vgpu_region {
	u64 offset;
	u64 size;
	u64 iova;
	int fd;
	void *vaddr;
	bool readonly;
};

struct nv_vgpu_migration_ctx;

struct nv_vgpu_migration_state {
	u32 version;
	u32 flags;
	u64 timestamp;
	u8 *data;
	size_t data_size;
	struct completion done;
	int result;
	struct nv_vgpu_migration_ctx *ctx;
};

/* Per-VMA-domain mm tracker for mmap_write_lock-serialized PTE zapping */
#define NV_VGPU_MAX_ZAP_MMS 8

struct nv_vgpu_vma_mm_track {
	struct mm_struct *mms[NV_VGPU_MAX_ZAP_MMS];
	u32 refs[NV_VGPU_MAX_ZAP_MMS];
	bool overflow;
};

struct nv_vgpu_device {
	/* VFIO device for VFIO group - must be first for vfio_alloc_device */
	struct vfio_device vfio_dev;

	struct mdev_device *mdev;
	struct pci_dev *pdev;
	struct device dev;
	struct mutex lock;
	enum nv_vgpu_type type;
	enum nv_vgpu_state state;
	u32 vgpu_id;
	u32 gpu_instance_id;
	u32 compute_instance_id;

	struct nv_vgpu_bar bars[NV_VGPU_MAX_REGIONS];
	struct nv_vgpu_irq irqs[NV_VGPU_MAX_IRQS];
	struct nv_vgpu_region regions[NV_VGPU_MAX_REGIONS];

	struct nv_vgpu_migration_state migration;

	struct work_struct init_work;
	struct work_struct cleanup_work;

	void *gsp_comm_ctx;
	void *bar_emul_ctx;
	void *mm_ctx;
	enum vgsp_gpu_arch arch;
	bool is_gb10b;
	bool is_wddm_guest;
#ifdef CONFIG_VFIO_VGSP_EXP_HOST_VIDEO
	bool is_host_client;
	void *host_priv;
#endif
	u32 stall_vec_gsp;
	u32 nonstall_vec_gr0;
	u32 nonstall_vec_ce[20];
	u32 nonstall_vec_ce_any;
	void *irq_ctx;

	u64 fb_base;
	u64 fb_size;
	/*
	 * Emulated framebuffer/vidmem size for this mdev, from its type's
	 * vram_mb (nv_vgpu_type_info); defaults to NV_VGPU_EMUL_FB_SIZE. All
	 * emulated-GSP consumers (GSCI fb_length/lb region/frtsOffset, WPR2,
	 * LOCAL_MEMORY_RANGE, vidmem allocator, BAR shadow) must agree.
	 */
	u64 fb_emul_size;
	u64 bar0_config_base;

	struct list_head list;

	bool dry_run;

	/* PCI Config Space for VFIO mdev */
	u8 pci_config[4096];
	bool config_space_dirty;
#ifdef CONFIG_VFIO_VGSP_EXP_KV_ISOLATION
	struct vgsp_kv_port kv_port;
#endif

	/* VFIO device open/close tracking */
	atomic_t vfio_dev_open_count;
	atomic_t vfio_closing;
	wait_queue_head_t vfio_dev_close_wait;
	struct rw_semaphore vfio_io_rwsem;

	/* VFIO device registration state */
	bool vfio_dev_registered;

	/*
	 * True when this mdev holds a reference on the physical backend
	 * session (gsp_phys_backend_start() succeeded in init_work); the
	 * matching gsp_phys_backend_stop() runs in cleanup_work after the
	 * emulation thread is stopped.
	 */
	bool phys_backend_ref;

	/* Host-side BAR1 GMMU demand-paged translation */
	struct rw_semaphore bar1_mmu_sem;
	struct mutex bar1_mapping_lock;
	struct address_space *bar1_mapping;
	u32 bar1_vma_count;
	struct nv_vgpu_vma_mm_track bar1_mm_track;
	/* Demand-paged BAR0 PRAMIN ([0x700000..0x800000)) direct-coherent with VIDMEM */
	struct rw_semaphore pramin_sem;
	struct mutex pramin_mapping_lock;
	struct address_space *pramin_mapping;
	u32 pramin_vma_count;
	struct nv_vgpu_vma_mm_track pramin_mm_track;
	struct page *bar1_sparse_page;
	bool bar1_pd2_valid;
	u64 bar1_pd2_pa;
	u32 bar1_pd2_ap;
	u64 bar1_pdb_bar3_off;
	u64 *bar1_snap;
	u32 bar1_snap_pages;
	struct mutex bar1_sys_pin_lock;
	struct page **bar1_sys_pins;
	u32 bar1_sys_pin_count;
	u32 bar1_sys_pin_cap;
	atomic64_t bar1_faults;
	atomic64_t bar1_invals;
	u32 bar1_log_count;

	/* Per-vGPU physical GDDR6 slice & coherence state (strict multi-tenant isolation) */
	u64 gddr6_slice_off;
	u64 gddr6_slice_bytes;
	bool gddr6_slice_valid;
	u8 *gddr6_blk;
	u64 *gddr6_bar1_epoch;
	u32 gddr6_blk_count;
	atomic_t gddr6_active_blks;
	atomic64_t gddr6_state_gen;

	/* Per-vGPU GB10B mid-batch non-stall IRQ rate limiter */
	u64 verbatim_last_mid_irq_ns;
};

typedef struct nv_vgpu_device nv_vgpu_device;

struct nv_vgpu_driver_data {
	struct mutex lock;
	struct list_head devices;
	u32 device_count;
	struct class *class;
	struct bus_type *bus;
};

extern struct nv_vgpu_driver_data nv_vgpu_driver;

int nv_vgpu_device_create(struct mdev_device *mdev);
void nv_vgpu_device_destroy(struct mdev_device *mdev);
int nv_vgpu_device_init(struct nv_vgpu_device *vgpu);
void nv_vgpu_device_cleanup(struct nv_vgpu_device *vgpu);

int nv_vgpu_bar_init(struct nv_vgpu_device *vgpu);
void nv_vgpu_bar_cleanup(struct nv_vgpu_device *vgpu);
int nv_vgpu_bar_trap(struct nv_vgpu_device *vgpu, int bar_idx);
void nv_vgpu_bar_untrap(struct nv_vgpu_device *vgpu, int bar_idx);

int nv_vgpu_irq_init(struct nv_vgpu_device *vgpu);
void nv_vgpu_irq_cleanup(struct nv_vgpu_device *vgpu);
int nv_vgpu_irq_enable(struct nv_vgpu_device *vgpu, int irq_idx);
int nv_vgpu_irq_disable(struct nv_vgpu_device *vgpu, int irq_idx);

int nv_vgpu_memory_init(struct nv_vgpu_device *vgpu);
void nv_vgpu_memory_cleanup(struct nv_vgpu_device *vgpu);
int nv_vgpu_memory_map(struct nv_vgpu_device *vgpu, u64 gpa, u64 size, u64 *iova);
int nv_vgpu_memory_unmap(struct nv_vgpu_device *vgpu, u64 iova, u64 size);

int nv_vgpu_gsp_init(struct nv_vgpu_device *vgpu);
void nv_vgpu_gsp_cleanup(struct nv_vgpu_device *vgpu);
int nv_vgpu_gsp_send_rpc(struct nv_vgpu_device *vgpu, void *msg, size_t size);
int nv_vgpu_gsp_recv_rpc(struct nv_vgpu_device *vgpu, void *msg, size_t size, int timeout_ms);
int nv_vgpu_gsp_load_firmware(struct nv_vgpu_device *vgpu);
void nv_vgpu_gsp_release_firmware(struct nv_vgpu_device *vgpu);
int nv_vgpu_gsp_boot(struct nv_vgpu_device *vgpu);

/* mdev driver/parent registration (main.c) */
int nv_vgpu_create_mdev_types(void);
void nv_vgpu_free_type_info(void);
int nv_vgpu_mdev_driver_register(void);
void nv_vgpu_mdev_driver_unregister(void);
int nv_vgpu_mdev_register_parent(struct pci_dev *pdev);
void nv_vgpu_mdev_unregister_parent(struct pci_dev *pdev);

int nv_vgpu_migration_init(struct nv_vgpu_device *vgpu);
void nv_vgpu_migration_cleanup(struct nv_vgpu_device *vgpu);
int nv_vgpu_migration_save_state(struct nv_vgpu_device *vgpu, u8 **data, size_t *size);
int nv_vgpu_migration_restore_state(struct nv_vgpu_device *vgpu, u8 *data, size_t size);
int nv_vgpu_migration_prepare(struct nv_vgpu_device *vgpu);
int nv_vgpu_migration_complete(struct nv_vgpu_device *vgpu);
int nv_vgpu_migration_cancel(struct nv_vgpu_device *vgpu);
u8 *nv_vgpu_migration_get_data(struct nv_vgpu_device *vgpu, size_t *size);

static inline struct nv_vgpu_device *mdev_to_vgpu(struct mdev_device *mdev)
{
	return dev_get_drvdata(&mdev->dev);
}

/* Per-mdev emulated framebuffer size in bytes (default 512 MiB). */
static inline u64 nv_vgpu_fb_emul_size(const struct nv_vgpu_device *vgpu)
{
	return (vgpu && vgpu->fb_emul_size) ? vgpu->fb_emul_size :
					      NV_VGPU_EMUL_FB_SIZE;
}

static inline u64 nv_vgpu_bar1_pde_base(const struct nv_vgpu_device *vgpu)
{
	u64 fb = nv_vgpu_fb_emul_size(vgpu);

	return (fb >= 0x400000ULL) ? (fb - 0x200000ULL) : 0;
}

static inline u64 nv_vgpu_bar2_pde_base(const struct nv_vgpu_device *vgpu)
{
	u64 fb = nv_vgpu_fb_emul_size(vgpu);

	return (fb >= 0x400000ULL) ? (fb - 0x1ff000ULL) : 0;
}

int nv_vgpu_bar1_mmu_init(struct nv_vgpu_device *vgpu);
void nv_vgpu_bar1_mmu_cleanup(struct nv_vgpu_device *vgpu);
void nv_vgpu_bar1_reset(struct nv_vgpu_device *vgpu);
void nv_vgpu_bar1_on_mmu_invalidate(struct nv_vgpu_device *vgpu, u64 pdb_gpa,
				    bool pdb_sys, bool all_pdb, u32 val);
void nv_vgpu_bar1_unpin_for_gddr6(struct nv_vgpu_device *vgpu);
bool nv_vgpu_bar1_mmu_active(const struct nv_vgpu_device *vgpu);
int nv_vgpu_bar1_mmap(struct nv_vgpu_device *vgpu, struct vm_area_struct *vma);
int nv_vgpu_pramin_mmap(struct nv_vgpu_device *vgpu, struct vm_area_struct *vma);
void nv_vgpu_pramin_zap_vmas(struct nv_vgpu_device *vgpu);
void nv_vgpu_mm_track_add_locked(struct nv_vgpu_vma_mm_track *tr,
				 struct mm_struct *mm);
struct mm_struct *nv_vgpu_mm_track_del_locked(struct nv_vgpu_vma_mm_track *tr,
					      struct mm_struct *mm);
void nv_vgpu_mm_track_drain(struct nv_vgpu_vma_mm_track *tr,
			    struct mutex *lock);
void nv_vgpu_zap_vmas_locked_mm(struct nv_vgpu_device *vgpu,
				struct mutex *mapping_lock,
				struct nv_vgpu_vma_mm_track *tr,
				struct address_space **mapping_ptr,
				u32 *vma_count_ptr,
				const void *vm_ops,
				u64 file_off, u64 size);
int nv_vgpu_bar1_read(struct nv_vgpu_device *vgpu, u64 bar1_off,
		      void *dst, size_t count);
int nv_vgpu_bar1_write(struct nv_vgpu_device *vgpu, u64 bar1_off,
		       const void *src, size_t count);

/* vGPU type & mdev driver management (defined in main.c) */
struct nv_vgpu_type_info;
extern struct mdev_driver nv_vgpu_mdev_driver;
int nv_vgpu_register_type_info(struct nv_vgpu_type_info *info);
struct nv_vgpu_type_info *nv_vgpu_find_type_info(const char *name);
int nv_vgpu_create_mdev_types(void);
void nv_vgpu_free_type_info(void);

/*
 * NULL-tolerant logging: emulation paths may run with a NULL vgpu
 * (e.g. unit tests, early init) - fall back to plain pr_*.
 */
#define nv_vgpu_dbg(vgpu, fmt, ...) do { \
	if (vgpu) \
		dev_dbg(&(vgpu)->dev, KBUILD_MODNAME ": %s: " fmt, __func__, ##__VA_ARGS__); \
	else \
		pr_debug("%s: " fmt, __func__, ##__VA_ARGS__); \
} while (0)

#define nv_vgpu_info(vgpu, fmt, ...) do { \
	if (vgpu) \
		dev_info(&(vgpu)->dev, KBUILD_MODNAME ": %s: " fmt, __func__, ##__VA_ARGS__); \
	else \
		pr_info(KBUILD_MODNAME ": %s: " fmt, __func__, ##__VA_ARGS__); \
} while (0)

#define nv_vgpu_warn(vgpu, fmt, ...) do { \
	if (vgpu) \
		dev_warn(&(vgpu)->dev, KBUILD_MODNAME ": %s: " fmt, __func__, ##__VA_ARGS__); \
	else \
		pr_warn(KBUILD_MODNAME ": %s: " fmt, __func__, ##__VA_ARGS__); \
} while (0)

#define nv_vgpu_err(vgpu, fmt, ...) do { \
	if (vgpu) \
		dev_err(&(vgpu)->dev, KBUILD_MODNAME ": %s: " fmt, __func__, ##__VA_ARGS__); \
	else \
		pr_err(KBUILD_MODNAME ": %s: " fmt, __func__, ##__VA_ARGS__); \
} while (0)

#endif
