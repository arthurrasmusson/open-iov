// SPDX-License-Identifier: GPL-2.0
/*
 * Host-side BAR1 GMMU demand-paged translation (Turing VER2).
 *
 * Maps guest PCI BAR1 through a VM_PFNMAP demand-fault VMA whose .fault
 * handler walks the guest's Turing VER2 BAR1 page-table tree
 * (PD3 -> PD2 -> PD1 -> PD0 -> PT_SMALL 4K / 2 MiB leaf / PT_BIG 64K) and
 * inserts the backing host PFN (emulated vidmem shadow for VID_MEM, pinned
 * guest RAM page for SYS_MEM, or a shared zeroed sparse page for unmapped
 * slots).
 *
 * Lock DAG (strictly acyclic):
 *   vfio_iommu_type1.lock (vfio_dma_rw, outside all BAR1 locks)
 *     -> mm->mmap_lock (Linux mm / pin_user_pages_remote / bar1_zap_vmas)
 *       -> vgpu->bar1_mmu_sem (rwsem)
 *         -> vgpu->bar1_sys_pin_lock (leaf mutex)
 *         -> guest_ram_lock (leaf mutex; dropped before read_cache_page)
 *         -> ptl (leaf spinlock inside vmf_insert_pfn)
 *       -> vgpu->bar1_mapping_lock (leaf mutex; dropped before mmap_write_lock)
 *       -> ptl / kvm mmu_lock (inside zap_vma_ptes)
 *
 * vfio_dma_rw() is NEVER called inside vm_ops->fault and NEVER called while
 * holding bar1_mmu_sem, bar1_mapping_lock, or bar1_sys_pin_lock.
 */

#include <linux/module.h>
#include "vgsp_debug.h"
#include <linux/kernel.h>
#include <linux/mm.h>
#include <linux/sched/mm.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <linux/highmem.h>
#include <linux/uaccess.h>
#include <linux/vfio.h>
#include <linux/vfio_pci_core.h>
#include <linux/rwsem.h>
#include <linux/mutex.h>
#include <linux/atomic.h>

#include "nvidia-vgpu-vfio.h"
#include "vgsp_compat.h"
#include "gsp_phys_gpu.h"
#include "gsp_phys_verbatim.h"
#include "vgsp_host_video.h"

static bool nv_vgpu_bar1_mmu = true;
module_param_named(bar1_mmu, nv_vgpu_bar1_mmu, bool, 0644);
MODULE_PARM_DESC(bar1_mmu,
	"Host-side BAR1 GMMU demand-paged translation (default 1; 0 = legacy flat remap_pfn_range)");

enum bar1_ap {
	BAR1_AP_FB = 0,
	BAR1_AP_SYS = 1,
};

enum bar1_target_kind {
	BAR1_TGT_SPARSE = 0,
	BAR1_TGT_VIDMEM = 1,
	BAR1_TGT_SYSMEM = 2,
};

#define BAR1_SNAP_KIND_MASK	0x3ULL
#define BAR1_SNAP_PA_MASK	(~0xfffULL)
#define BAR1_BAR3_SCAN_LIMIT	(32ULL << 20)

struct bar1_translation {
	enum bar1_target_kind kind;
	u64 pa;
};

struct bar1_probe_scratch {
	u64 pd2[512];
	u64 pd1[512];
	u64 pd0[512]; /* 256 x 16B DUAL_PDE: big at 2*j, small at 2*j + 1 */
};

struct bar1_snap_scratch {
	u64 pd1[512];
	u64 pd0[512];
	u64 pt4k[512];
	u64 pt64k[32];
};

struct bar1_probe_diag {
	const char *reason;
	u64 e0;
	u32 sparse;
	u32 vnz;
	u32 bad;
};

/*
 * ============================================================
 * Turing VER2 GMMU bitfield helpers
 * ============================================================
 */

static inline int gmmu_v2_pde_ap(u64 e)
{
	u32 ap = (u32)((e >> 1) & 3u);

	if (ap == 1u)
		return BAR1_AP_FB;
	if (ap == 2u || ap == 3u)
		return BAR1_AP_SYS;
	return -ENODEV;
}

static inline int gmmu_v2_pte_ap(u64 e)
{
	u32 ap = (u32)((e >> 1) & 3u);

	if (ap == 0u)
		return BAR1_AP_FB;
	if (ap == 2u || ap == 3u)
		return BAR1_AP_SYS;
	return -ENODEV;
}

/* FB offset 0x0 is a valid VRAM page (used by Windows WDDM VidMm). */
static inline bool bar1_pa_valid(u64 pa, int ap)
{
	return pa != 0ULL || ap == BAR1_AP_FB;
}

static inline u64 gmmu_v2_addr_4k_v(const struct nv_vgpu_device *vgpu,
				    u64 e, bool vid)
{
	if (vgpu && vgsp_arch_is_blackwell(vgpu->arch))
		return vid ? (e & 0x000000fffffff000ULL) :
			     (e & 0x000ffffffffff000ULL);
	if (vid)
		return ((e >> 8) & 0x01ffffffULL) << 12;
	return ((e >> 8) & 0x3fffffffffffULL) << 12;
}

static inline u64 gmmu_v2_dual_pde_big_addr_v(const struct nv_vgpu_device *vgpu,
					      u64 e, bool vid)
{
	if (vgpu && vgsp_arch_is_blackwell(vgpu->arch))
		return vid ? (e & 0x000000ffffffff00ULL) :
			     (e & 0x000fffffffffff00ULL);
	if (vid)
		return ((e >> 4) & 0x1fffffffULL) << 8;
	return ((e >> 4) & 0x3ffffffffffffULL) << 8;
}

#define gmmu_v2_addr_4k(e, vid) gmmu_v2_addr_4k_v(vgpu, (e), (vid))
#define gmmu_v2_dual_pde_big_addr(e, vid) gmmu_v2_dual_pde_big_addr_v(vgpu, (e), (vid))

/*
 * ============================================================
 * Memory access & pin-list helpers
 * ============================================================
 */

static int bar1_read_mem(struct nv_vgpu_device *vgpu, u64 pa, u32 ap,
			 void *buf, size_t len, bool allow_vfio_rw)
{
	if (!len)
		return 0;
	if (pa + len < pa)
		return -ERANGE;

	if (ap == BAR1_AP_FB) {
		u64 fb_sz = nv_vgpu_fb_emul_size(vgpu);

		if (!vgpu->bars[1].vaddr || pa + len > fb_sz)
			return -ENOENT;
		memcpy(buf, (u8 *)vgpu->bars[1].vaddr + pa, len);
		return 0;
	}

	if (vgsp_is_host_client(vgpu))
		return vgsp_host_mem_rw(pa, buf, len, false);

	if (gsp_phys_guest_ram_active_vgpu(vgpu))
		return gsp_phys_gpa_read_vgpu_direct(vgpu, pa, buf, len);

	if (allow_vfio_rw)
		return vfio_dma_rw(&vgpu->vfio_dev, pa, buf, len, false);

	return -EAGAIN;
}

static int bar1_sys_pin_record(struct nv_vgpu_device *vgpu, struct page *pg)
{
	int ret = 0;

	mutex_lock(&vgpu->bar1_sys_pin_lock);
	if (vgpu->bar1_sys_pin_count >= vgpu->bar1_sys_pin_cap) {
		u32 new_cap = vgpu->bar1_sys_pin_cap ?
			      vgpu->bar1_sys_pin_cap * 2u : 256u;
		struct page **nlist;

		nlist = kvmalloc_array(new_cap, sizeof(*nlist), GFP_KERNEL);
		if (!nlist) {
			ret = -ENOMEM;
			goto out;
		}
		if (vgpu->bar1_sys_pins && vgpu->bar1_sys_pin_count)
			memcpy(nlist, vgpu->bar1_sys_pins,
			       (size_t)vgpu->bar1_sys_pin_count *
			       sizeof(*nlist));
		kvfree(vgpu->bar1_sys_pins);
		vgpu->bar1_sys_pins = nlist;
		vgpu->bar1_sys_pin_cap = new_cap;
	}
	vgpu->bar1_sys_pins[vgpu->bar1_sys_pin_count++] = pg;
out:
	mutex_unlock(&vgpu->bar1_sys_pin_lock);
	return ret;
}

static void bar1_sys_pins_steal(struct nv_vgpu_device *vgpu,
				struct page ***pins_out, u32 *count_out)
{
	mutex_lock(&vgpu->bar1_sys_pin_lock);
	*pins_out = vgpu->bar1_sys_pins;
	*count_out = vgpu->bar1_sys_pin_count;
	vgpu->bar1_sys_pins = NULL;
	vgpu->bar1_sys_pin_count = 0;
	vgpu->bar1_sys_pin_cap = 0;
	mutex_unlock(&vgpu->bar1_sys_pin_lock);
}

static void bar1_sys_pins_release(struct page **pins, u32 count)
{
	u32 i;

	if (!pins)
		return;
	for (i = 0; i < count; i++) {
		if (pins[i])
			put_page(pins[i]);
	}
	kvfree(pins);
}

static const struct vm_operations_struct nv_vgpu_bar1_vm_ops;

void nv_vgpu_mm_track_add_locked(struct nv_vgpu_vma_mm_track *tr,
				 struct mm_struct *mm)
{
	u32 i;
	int empty = -1;

	if (!tr || !mm)
		return;
	for (i = 0; i < NV_VGPU_MAX_ZAP_MMS; i++) {
		if (tr->mms[i] == mm) {
			tr->refs[i]++;
			return;
		}
		if (!tr->mms[i] && empty < 0)
			empty = (int)i;
	}
	if (empty >= 0) {
		mmgrab(mm);
		tr->mms[empty] = mm;
		tr->refs[empty] = 1;
	} else {
		tr->overflow = true;
	}
}

struct mm_struct *nv_vgpu_mm_track_del_locked(struct nv_vgpu_vma_mm_track *tr,
					      struct mm_struct *mm)
{
	u32 i;

	if (!tr || !mm)
		return NULL;
	for (i = 0; i < NV_VGPU_MAX_ZAP_MMS; i++) {
		if (tr->mms[i] != mm)
			continue;
		if (tr->refs[i] > 1) {
			tr->refs[i]--;
			return NULL;
		}
		tr->mms[i] = NULL;
		tr->refs[i] = 0;
		return mm;
	}
	return NULL;
}

void nv_vgpu_mm_track_drain(struct nv_vgpu_vma_mm_track *tr,
			    struct mutex *lock)
{
	struct mm_struct *drop[NV_VGPU_MAX_ZAP_MMS];
	u32 i, n = 0;

	if (!tr || !lock)
		return;
	mutex_lock(lock);
	for (i = 0; i < NV_VGPU_MAX_ZAP_MMS; i++) {
		if (tr->mms[i]) {
			drop[n++] = tr->mms[i];
			tr->mms[i] = NULL;
			tr->refs[i] = 0;
		}
	}
	tr->overflow = false;
	mutex_unlock(lock);

	for (i = 0; i < n; i++)
		mmdrop(drop[i]);
}

/*
 * Zap all VM_PFNMAP PTEs for one demand-paged BAR domain while holding each
 * attached userspace mm's mmap_write_lock. Serializing against mmap_read_lock
 * prevents PTE zaps from landing between fixup_user_fault() and KVM's second
 * follow_pte() inside hva_to_pfn_remapped(), which otherwise turns the race
 * into KVM_PFN_ERR_FAULT / -EFAULT ("kvm run failed Bad address").
 */
void nv_vgpu_zap_vmas_locked_mm(struct nv_vgpu_device *vgpu,
				struct mutex *mapping_lock,
				struct nv_vgpu_vma_mm_track *tr,
				struct address_space **mapping_ptr,
				u32 *vma_count_ptr,
				const void *vm_ops,
				u64 file_off, u64 size)
{
	struct mm_struct *snap[NV_VGPU_MAX_ZAP_MMS];
	struct address_space *mapping = NULL;
	bool overflow = false;
	u32 i, n = 0;

	if (!vgpu || !size || !READ_ONCE(*vma_count_ptr))
		return;

	mutex_lock(mapping_lock);
	mapping = *mapping_ptr;
	overflow = tr->overflow;
	for (i = 0; i < NV_VGPU_MAX_ZAP_MMS; i++) {
		if (tr->mms[i] && mmget_not_zero(tr->mms[i]))
			snap[n++] = tr->mms[i];
	}
	mutex_unlock(mapping_lock);

	for (i = 0; i < n; i++) {
		struct mm_struct *mm = snap[i];
		struct vm_area_struct *vma;
		struct vma_iterator vmi;

		mmap_write_lock(mm);
		vma_iter_init(&vmi, mm, 0);
		for_each_vma(vmi, vma) {
			if (vma->vm_ops == vm_ops &&
			    vma->vm_private_data == vgpu &&
			    (vma->vm_flags & VM_PFNMAP))
				vgsp_zap_vma_ptes(vma, vma->vm_start,
						  vma->vm_end - vma->vm_start);
		}
		mmap_write_unlock(mm);
		mmput(mm);
	}

	if (unlikely(overflow) && mapping)
		unmap_mapping_range(mapping, file_off, size, 1);
}

static void bar1_zap_vmas(struct nv_vgpu_device *vgpu)
{
	if (!vgpu || !vgpu->bars[1].size)
		return;
	nv_vgpu_zap_vmas_locked_mm(vgpu, &vgpu->bar1_mapping_lock,
		&vgpu->bar1_mm_track, &vgpu->bar1_mapping,
		&vgpu->bar1_vma_count, &nv_vgpu_bar1_vm_ops,
		VFIO_PCI_INDEX_TO_OFFSET(VFIO_PCI_BAR1_REGION_INDEX),
		vgpu->bars[1].size);
}

/*
 * ============================================================
 * BAR1 root discovery (4-level structural validation)
 * ============================================================
 */

static bool bar1_validate_pd3(struct nv_vgpu_device *vgpu, const u64 pd3[4],
			      struct bar1_probe_scratch *sc,
			      u64 *pd2_pa_out, u32 *pd2_ap_out,
			      struct bar1_probe_diag *diag)
{
	u64 bar1_size = vgpu->bars[1].size;
	u64 e0 = pd3[0], e2, e1;
	u64 pd2_pa, pd1_pa, pd0_pa;
	int ap2, ap1, ap0;
	u32 n_pd1, n_bar1_pdes, min_sparse, min_vnz;
	u32 i, j, sparse_count = 0, valid_non_zero = 0, hi_non_zero = 0, bad = 0;
	bool past_bar2;

	memset(diag, 0, sizeof(*diag));
	diag->e0 = e0;

	if (!e0) {
		diag->reason = "zero";
		return false;
	}
	if ((e0 & 1ULL) || pd3[1] || pd3[2] || pd3[3]) {
		diag->reason = "pd3_shape";
		return false;
	}
	ap2 = gmmu_v2_pde_ap(e0);
	if (ap2 < 0) {
		diag->reason = "pd3_ap";
		return false;
	}
	pd2_pa = gmmu_v2_addr_4k(e0, ap2 == BAR1_AP_FB);
	if (!bar1_pa_valid(pd2_pa, ap2)) {
		diag->reason = "pd3_pa0";
		return false;
	}
	if (vgsp_arch_is_blackwell(vgpu->arch)) {
		/* Blackwell 57-bit VER3: root is PD4 -> read PD3[0] to obtain PD2. */
		u64 v3_e3 = 0;

		if (bar1_read_mem(vgpu, pd2_pa, (u32)ap2, &v3_e3, sizeof(v3_e3),
				  true) || !v3_e3 || (v3_e3 & 1ULL)) {
			diag->reason = "v3_pd3_e0";
			return false;
		}
		ap2 = gmmu_v2_pde_ap(v3_e3);
		if (ap2 < 0) {
			diag->reason = "v3_pd3_ap";
			return false;
		}
		pd2_pa = gmmu_v2_addr_4k(v3_e3, ap2 == BAR1_AP_FB);
		if (!bar1_pa_valid(pd2_pa, ap2)) {
			diag->reason = "v3_pd3_pa0";
			return false;
		}
	}

	/* Level PD2: 512 x 8B; PD2[0] valid non-leaf PDE, PD2[1..511] == 0. */
	if (bar1_read_mem(vgpu, pd2_pa, (u32)ap2, sc->pd2, sizeof(sc->pd2),
			  true)) {
		diag->reason = "pd2_rd";
		return false;
	}
	e2 = sc->pd2[0];
	if (!e2 || (e2 & 1ULL)) {
		diag->reason = "pd2_e0";
		return false;
	}
	ap1 = gmmu_v2_pde_ap(e2);
	if (ap1 < 0) {
		diag->reason = "pd2_ap";
		return false;
	}
	pd1_pa = gmmu_v2_addr_4k(e2, ap1 == BAR1_AP_FB);
	if (!bar1_pa_valid(pd1_pa, ap1)) {
		diag->reason = "pd2_pa0";
		return false;
	}
	for (i = 1; i < 512u; i++) {
		if (sc->pd2[i]) {
			diag->reason = "pd2_tail";
			return false;
		}
	}

	/* Level PD1: 512 x 8B; PD1[0] valid non-leaf, PD1[n_pd1..511] == 0. */
	if (bar1_read_mem(vgpu, pd1_pa, (u32)ap1, sc->pd1, sizeof(sc->pd1),
			  true)) {
		diag->reason = "pd1_rd";
		return false;
	}
	n_pd1 = max_t(u32, 1u,
		      (u32)((bar1_size + (1ULL << 29) - 1ULL) >> 29));
	if (n_pd1 > 512u)
		n_pd1 = 512u;

	e1 = sc->pd1[0];
	if (!e1 || (e1 & 1ULL)) {
		diag->reason = "pd1_e0";
		return false;
	}
	ap0 = gmmu_v2_pde_ap(e1);
	if (ap0 < 0) {
		diag->reason = "pd1_ap";
		return false;
	}
	pd0_pa = gmmu_v2_addr_4k(e1, ap0 == BAR1_AP_FB);
	if (!bar1_pa_valid(pd0_pa, ap0)) {
		diag->reason = "pd1_pa0";
		return false;
	}
	for (i = 1; i < n_pd1; i++) {
		u64 pe = sc->pd1[i];
		int pap;

		if (!pe)
			continue;
		if (pe & 1ULL) {
			diag->reason = "pd1_mid";
			return false;
		}
		pap = gmmu_v2_pde_ap(pe);
		if (pap < 0 ||
		    !bar1_pa_valid(gmmu_v2_addr_4k(pe, pap == BAR1_AP_FB), pap)) {
			diag->reason = "pd1_mid";
			return false;
		}
	}
	for (i = n_pd1; i < 512u; i++) {
		if (sc->pd1[i]) {
			diag->reason = "pd1_tail";
			return false;
		}
	}

	/* Level PD0: 256 x 16B DUAL_PDE. */
	if (bar1_read_mem(vgpu, pd0_pa, (u32)ap0, sc->pd0, sizeof(sc->pd0),
			  true)) {
		diag->reason = "pd0_rd";
		return false;
	}
	n_bar1_pdes = (u32)min_t(u64, 256ULL, bar1_size >> 21);
	if (!n_bar1_pdes)
		n_bar1_pdes = 1u;

	for (j = n_bar1_pdes; j < 256u; j++) {
		if (sc->pd0[2u * j] || sc->pd0[2u * j + 1u]) {
			diag->reason = "pd0_tail";
			return false;
		}
	}

	for (j = 0; j < n_bar1_pdes; j++) {
		u64 big = sc->pd0[2u * j];
		u64 small = sc->pd0[2u * j + 1u];

		if (big == 0x8ULL && small == 0x0ULL) {
			sparse_count++;
			valid_non_zero++;
			if (j >= 16u)
				hi_non_zero++;
		} else if (!big && !small) {
			continue;
		} else {
			bool big_ok = false, small_ok = false;

			if (!big || big == 0x8ULL) {
				big_ok = true;
			} else if (big & 1ULL) {
				big_ok = (gmmu_v2_pte_ap(big) >= 0);
			} else {
				int bap = gmmu_v2_pde_ap(big);

				big_ok = (bap >= 0 &&
					  bar1_pa_valid(gmmu_v2_dual_pde_big_addr(big,
						bap == BAR1_AP_FB), bap));
			}

			if (!small || small == 0x8ULL) {
				small_ok = true;
			} else if (!(small & 1ULL)) {
				int sap = gmmu_v2_pde_ap(small);

				small_ok = (sap >= 0 &&
					    bar1_pa_valid(gmmu_v2_addr_4k(small,
						sap == BAR1_AP_FB), sap));
			}

			if (big_ok && small_ok) {
				valid_non_zero++;
				if (j >= 16u)
					hi_non_zero++;
			} else {
				bad++;
			}
		}
	}

	diag->sparse = sparse_count;
	diag->vnz = valid_non_zero;
	diag->bad = bad;

	min_sparse = min_t(u32, 16u, max_t(u32, 1u, n_bar1_pdes / 2u));
	min_vnz = max_t(u32, 1u, n_bar1_pdes / 2u);
	/*
	 * Distinguish BAR1 (>= 256 MiB -> >= 128 PDEs) from BAR2 (32 MiB ->
	 * 16 PDEs at indices 0..15): when BAR1 spans > 16 PDEs, require at
	 * least one populated/sparse PDE at index >= 16.
	 */
	past_bar2 = (n_bar1_pdes <= 16u) || (hi_non_zero > 0u);

	if (bad == 0 && past_bar2 &&
	    (sparse_count >= min_sparse || valid_non_zero >= min_vnz)) {
		diag->reason = "ok";
		*pd2_pa_out = pd2_pa;
		*pd2_ap_out = (u32)ap2;
		return true;
	}

	diag->reason = bad ? "pd0_bad" : (!past_bar2 ? "pd0_bar2_size" : "pd0_low");
	return false;
}

static bool nv_vgpu_bar1_latch_root(struct nv_vgpu_device *vgpu, u64 pdb_gpa)
{
	struct bar1_probe_scratch *sc;
	u64 bar1_base = nv_vgpu_bar1_pde_base(vgpu);
	u64 fb_size = nv_vgpu_fb_emul_size(vgpu);
	u64 pd3[4] = { 0 };
	u64 pd2_pa = 0;
	u32 pd2_ap = 0;
	u64 found_bar3_off = ~0ULL;
	bool matched = false;
	struct bar1_probe_diag p1_diag = { .reason = "no_fb" };
	struct bar1_probe_diag best_p2 = { .reason = "none" };
	u64 best_p2_off = ~0ULL;
	u32 p2_cands = 0;

	if (!vgpu->bars[1].vaddr || !vgpu->bars[1].size)
		return false;

	sc = kvmalloc(sizeof(*sc), GFP_KERNEL);
	if (!sc)
		return false;

	/* Probe 1: 32 bytes directly at bars[1].vaddr + bar1_pde_base. */
	if (bar1_base && bar1_base + sizeof(pd3) <= fb_size) {
		memcpy(pd3, (u8 *)vgpu->bars[1].vaddr + bar1_base, sizeof(pd3));
		if (bar1_validate_pd3(vgpu, pd3, sc, &pd2_pa, &pd2_ap,
				      &p1_diag)) {
			matched = true;
			found_bar3_off = ~0ULL;
		}
	}

	/* Probe 2: scan bars[3].vaddr (NVIDIA BAR2, 32 MiB) at 4 KiB stride. */
	if (!matched && vgpu->bars[3].vaddr && vgpu->bars[3].size >= 0x1000ULL) {
		u64 scan_lim = min_t(u64, vgpu->bars[3].size,
				     BAR1_BAR3_SCAN_LIMIT);
		u64 off;

		for (off = 0; off + sizeof(pd3) <= scan_lim; off += 0x1000ULL) {
			u64 cand[4];
			struct bar1_probe_diag d;

			memcpy(cand, (u8 *)vgpu->bars[3].vaddr + off,
			       sizeof(cand));
			if (!cand[0] || (cand[0] & 1ULL) ||
			    cand[1] || cand[2] || cand[3])
				continue;
			if (gmmu_v2_pde_ap(cand[0]) < 0)
				continue;

			p2_cands++;
			if (bar1_validate_pd3(vgpu, cand, sc, &pd2_pa, &pd2_ap,
					      &d)) {
				memcpy(pd3, cand, sizeof(pd3));
				matched = true;
				found_bar3_off = off;
				best_p2 = d;
				best_p2_off = off;
				break;
			}
			if (best_p2_off == ~0ULL || d.vnz > best_p2.vnz ||
			    (d.vnz == best_p2.vnz && d.sparse > best_p2.sparse)) {
				best_p2 = d;
				best_p2_off = off;
			}
		}
	}

	kvfree(sc);

	if (matched) {
		bool installed = false;

		down_write(&vgpu->bar1_mmu_sem);
		if (!vgpu->bar1_pd2_valid) {
			vgpu->bar1_pd2_pa = pd2_pa;
			vgpu->bar1_pd2_ap = pd2_ap;
			vgpu->bar1_pdb_bar3_off = found_bar3_off;
			if (found_bar3_off != ~0ULL && bar1_base &&
			    bar1_base + sizeof(pd3) <= fb_size)
				memcpy((u8 *)vgpu->bars[1].vaddr + bar1_base,
				       pd3, sizeof(pd3));
			/* Publish preceding stores before advancing shared index/flag */
			smp_wmb();
			WRITE_ONCE(vgpu->bar1_pd2_valid, true);
			installed = true;
		}
		up_write(&vgpu->bar1_mmu_sem);

		if (installed) {
			const struct bar1_probe_diag *win =
				(found_bar3_off == ~0ULL) ? &p1_diag : &best_p2;

			pr_info("vgsp-bar1: latched BAR1 root via %s (bar3_off=0x%llx pd3[0]=0x%llx pd2_pa=0x%llx ap=%s sparse=%u vnz=%u bar1_sz=0x%llx)\n",
				found_bar3_off == ~0ULL ? "FB" : "BAR3",
				found_bar3_off, pd3[0], pd2_pa,
				pd2_ap == BAR1_AP_FB ? "FB" : "SYS",
				win->sparse, win->vnz, vgpu->bars[1].size);
		}
		return true;
	}

	if (vgpu->bar1_log_count < 8u) {
		vgpu->bar1_log_count++;
		pr_info("vgsp-bar1: latch miss #%u pdb=0x%llx bar1_base=0x%llx bar1_sz=0x%llx p1=%s(e0=0x%llx sp=%u vnz=%u bad=%u) p2_cands=%u best_off=0x%llx best=%s(e0=0x%llx sp=%u vnz=%u bad=%u)\n",
			vgpu->bar1_log_count, pdb_gpa, bar1_base,
			vgpu->bars[1].size,
			p1_diag.reason, p1_diag.e0, p1_diag.sparse,
			p1_diag.vnz, p1_diag.bad,
			p2_cands, best_p2_off, best_p2.reason, best_p2.e0,
			best_p2.sparse, best_p2.vnz, best_p2.bad);
	}
	return false;
}

/*
 * ============================================================
 * BAR1 page-table walker and snapshot builder
 * ============================================================
 */

static void bar1_walk_pd2(struct nv_vgpu_device *vgpu, u64 pd2_pa, u32 pd2_ap,
			  u64 bar1_off, bool allow_vfio_rw,
			  struct bar1_translation *out)
{
	u64 fb_size = nv_vgpu_fb_emul_size(vgpu);
	u64 e2 = 0, e1 = 0, pd1_pa, pd0_pa;
	u64 dual[2] = { 0, 0 };
	u64 big, small;
	int ap1, ap0, sap, bap, lap;

	out->kind = BAR1_TGT_SPARSE;
	out->pa = 0;

	if (!bar1_pa_valid(pd2_pa, (int)pd2_ap))
		return;

	/* PD2 -> PD1 */
	if (bar1_read_mem(vgpu, pd2_pa + ((bar1_off >> 38) & 0x1ffULL) * 8ULL,
			  pd2_ap, &e2, sizeof(e2), allow_vfio_rw))
		return;
	if (!e2 || (e2 & 1ULL))
		return;
	ap1 = gmmu_v2_pde_ap(e2);
	if (ap1 < 0)
		return;
	pd1_pa = gmmu_v2_addr_4k(e2, ap1 == BAR1_AP_FB);
	if (!bar1_pa_valid(pd1_pa, ap1))
		return;

	/* PD1 -> PD0 */
	if (bar1_read_mem(vgpu, pd1_pa + ((bar1_off >> 29) & 0x1ffULL) * 8ULL,
			  (u32)ap1, &e1, sizeof(e1), allow_vfio_rw))
		return;
	if (!e1 || (e1 & 1ULL))
		return;
	ap0 = gmmu_v2_pde_ap(e1);
	if (ap0 < 0)
		return;
	pd0_pa = gmmu_v2_addr_4k(e1, ap0 == BAR1_AP_FB);
	if (!bar1_pa_valid(pd0_pa, ap0))
		return;

	/* PD0: 16B DUAL_PDE (big at +0, small at +8). */
	if (bar1_read_mem(vgpu, pd0_pa + ((bar1_off >> 21) & 0xffULL) * 16ULL,
			  (u32)ap0, dual, sizeof(dual), allow_vfio_rw))
		return;
	big = dual[0];
	small = dual[1];

	/* 1. 4 KiB PT_SMALL takes precedence. */
	sap = gmmu_v2_pde_ap(small);
	if (!(small & 1ULL) && sap >= 0) {
		u64 pt = gmmu_v2_addr_4k(small, sap == BAR1_AP_FB);
		u64 pte = 0;

		if (bar1_pa_valid(pt, sap) && !bar1_read_mem(vgpu,
				pt + ((bar1_off >> 12) & 0x1ffULL) * 8ULL,
				(u32)sap, &pte, sizeof(pte), allow_vfio_rw) &&
		    (pte & 1ULL)) {
			lap = gmmu_v2_pte_ap(pte);
			if (lap >= 0) {
				u64 pa = gmmu_v2_addr_4k(pte,
							 lap == BAR1_AP_FB) +
					 (bar1_off & 0xfffULL);

				if (lap == BAR1_AP_FB) {
					if (pa < fb_size) {
						out->kind = BAR1_TGT_VIDMEM;
						out->pa = pa;
					}
				} else {
					out->kind = BAR1_TGT_SYSMEM;
					out->pa = pa;
				}
				return;
			}
		}
	}

	/* 2. 2 MiB leaf in big half. */
	if (big & 1ULL) {
		lap = gmmu_v2_pte_ap(big);
		if (lap >= 0) {
			u64 pa = gmmu_v2_addr_4k(big, lap == BAR1_AP_FB) +
				 (bar1_off & 0x1fffffULL);

			if (lap == BAR1_AP_FB) {
				if (pa < fb_size) {
					out->kind = BAR1_TGT_VIDMEM;
					out->pa = pa;
				}
			} else {
				out->kind = BAR1_TGT_SYSMEM;
				out->pa = pa;
			}
			return;
		}
	}

	/* 3. 64 KiB PT_BIG (256 B aligned: shift-8 decode). */
	bap = gmmu_v2_pde_ap(big);
	if (!(big & 1ULL) && bap >= 0) {
		u64 pt = gmmu_v2_dual_pde_big_addr(big, bap == BAR1_AP_FB);
		u64 pte = 0;

		if (bar1_pa_valid(pt, bap) && !bar1_read_mem(vgpu,
				pt + ((bar1_off >> 16) & 0x1fULL) * 8ULL,
				(u32)bap, &pte, sizeof(pte), allow_vfio_rw) &&
		    (pte & 1ULL)) {
			lap = gmmu_v2_pte_ap(pte);
			if (lap >= 0) {
				u64 pa = gmmu_v2_addr_4k(pte,
							 lap == BAR1_AP_FB) +
					 (bar1_off & 0xffffULL);

				if (lap == BAR1_AP_FB) {
					if (pa < fb_size) {
						out->kind = BAR1_TGT_VIDMEM;
						out->pa = pa;
					}
				} else {
					out->kind = BAR1_TGT_SYSMEM;
					out->pa = pa;
				}
				return;
			}
		}
	}
}

/*
 * Caller holds down_read(&vgpu->bar1_mmu_sem).
 * NEVER calls vfio_dma_rw(): uses direct guest-RAM access when active, else
 * reads the snapshot refreshed in gsp_emu_thread on MMU_INVALIDATE.
 */
static void nv_vgpu_bar1_translate_locked(struct nv_vgpu_device *vgpu,
					  u64 bar1_off,
					  struct bar1_translation *out)
{
	if (!vgpu->bar1_pd2_valid) {
		if (bar1_off < nv_vgpu_fb_emul_size(vgpu)) {
			out->kind = BAR1_TGT_VIDMEM;
			out->pa = bar1_off;
		} else {
			out->kind = BAR1_TGT_SPARSE;
			out->pa = 0;
		}
		return;
	}

	if (gsp_phys_guest_ram_active_vgpu(vgpu)) {
		bar1_walk_pd2(vgpu, vgpu->bar1_pd2_pa, vgpu->bar1_pd2_ap,
			      bar1_off, false, out);
		return;
	}

	if (vgpu->bar1_snap) {
		u32 pg_idx = (u32)(bar1_off >> PAGE_SHIFT);

		if (pg_idx < vgpu->bar1_snap_pages) {
			u64 ent = vgpu->bar1_snap[pg_idx];

			out->kind = (enum bar1_target_kind)(ent & BAR1_SNAP_KIND_MASK);
			if (out->kind != BAR1_TGT_SPARSE)
				out->pa = (ent & BAR1_SNAP_PA_MASK) +
					  (bar1_off & ~PAGE_MASK);
			else
				out->pa = 0;
			return;
		}
	}

	out->kind = BAR1_TGT_SPARSE;
	out->pa = 0;
}

/*
 * Unlocked translation for VFIO read/write paths (sleepable, outside
 * mmap_lock). Snapshots pd2 under down_read and drops bar1_mmu_sem before
 * walking so vfio_dma_rw() never runs while bar1_mmu_sem is held.
 */
#ifdef CONFIG_VFIO_VGSP_EXP_HOST_VIDEO
bool nv_vgpu_bar1_resolve_vidmem_atomic(struct nv_vgpu_device *vgpu,
					u64 bar1_off, u64 size,
					u64 *fb_pa_out)
{
	u64 pd2_pa, fb_sz, base_pa = 0, off;
	u32 pd2_ap;

	if (!vgpu || !vgpu->bars[1].vaddr || !size || !fb_pa_out)
		return false;
	if (!READ_ONCE(vgpu->bar1_pd2_valid))
		return false;

	pd2_pa = READ_ONCE(vgpu->bar1_pd2_pa);
	pd2_ap = READ_ONCE(vgpu->bar1_pd2_ap);
	fb_sz = nv_vgpu_fb_emul_size(vgpu);

	for (off = 0; off < size; off += PAGE_SIZE) {
		struct bar1_translation tr;

		bar1_walk_pd2(vgpu, pd2_pa, pd2_ap, bar1_off + off, false, &tr);
		if (tr.kind != BAR1_TGT_VIDMEM || tr.pa >= fb_sz)
			return false;
		if (off == 0)
			base_pa = tr.pa;
		else if (tr.pa != base_pa + off)
			return false;
	}

	if (base_pa + size > fb_sz)
		return false;
	gsp_phys_verbatim_fb_pin_bar1_atomic(vgpu, base_pa, size);
	*fb_pa_out = base_pa;
	return true;
}

bool nv_vgpu_bar1_resolve_page_atomic(struct nv_vgpu_device *vgpu,
				      u64 bar1_off, unsigned long *pfn_out)
{
	struct bar1_translation tr;
	u64 pd2_pa, fb_sz, hpa = 0;
	u32 pd2_ap;

	if (!vgpu || !vgpu->bars[1].vaddr || !pfn_out)
		return false;

	fb_sz = nv_vgpu_fb_emul_size(vgpu);
	if (!READ_ONCE(vgpu->bar1_pd2_valid)) {
		if (bar1_off + PAGE_SIZE <= fb_sz) {
			u64 pa = bar1_off & PAGE_MASK;

			gsp_phys_verbatim_fb_pin_bar1_atomic(vgpu, pa,
							     PAGE_SIZE);
			*pfn_out = vmalloc_to_pfn((u8 *)vgpu->bars[1].vaddr +
						  pa);
			return true;
		}
		if (vgpu->bar1_sparse_page)
			*pfn_out = page_to_pfn(vgpu->bar1_sparse_page);
		return false;
	}

	pd2_pa = READ_ONCE(vgpu->bar1_pd2_pa);
	pd2_ap = READ_ONCE(vgpu->bar1_pd2_ap);
	bar1_walk_pd2(vgpu, pd2_pa, pd2_ap, bar1_off & PAGE_MASK, false, &tr);

	if (tr.kind == BAR1_TGT_VIDMEM &&
	    tr.pa + PAGE_SIZE >= tr.pa && tr.pa + PAGE_SIZE <= fb_sz) {
		gsp_phys_verbatim_fb_pin_bar1_atomic(vgpu, tr.pa, PAGE_SIZE);
		*pfn_out = vmalloc_to_pfn((u8 *)vgpu->bars[1].vaddr + tr.pa);
		return true;
	}
	if (tr.kind == BAR1_TGT_SYSMEM &&
	    !vgsp_host_iova_to_hpa(tr.pa & PAGE_MASK, &hpa, NULL)) {
		*pfn_out = (unsigned long)(hpa >> PAGE_SHIFT);
		return true;
	}
	if (vgpu->bar1_sparse_page)
		*pfn_out = page_to_pfn(vgpu->bar1_sparse_page);
	return false;
}
#endif

static void nv_vgpu_bar1_translate(struct nv_vgpu_device *vgpu, u64 bar1_off,
				   bool allow_vfio_rw,
				   struct bar1_translation *out)
{
	bool valid;
	u64 pd2_pa;
	u32 pd2_ap;

	down_read(&vgpu->bar1_mmu_sem);
	valid = vgpu->bar1_pd2_valid;
	pd2_pa = vgpu->bar1_pd2_pa;
	pd2_ap = vgpu->bar1_pd2_ap;
	if (!allow_vfio_rw) {
		nv_vgpu_bar1_translate_locked(vgpu, bar1_off, out);
		up_read(&vgpu->bar1_mmu_sem);
		return;
	}
	up_read(&vgpu->bar1_mmu_sem);

	if (!valid) {
		if (bar1_off < nv_vgpu_fb_emul_size(vgpu)) {
			out->kind = BAR1_TGT_VIDMEM;
			out->pa = bar1_off;
		} else {
			out->kind = BAR1_TGT_SPARSE;
			out->pa = 0;
		}
		return;
	}

	bar1_walk_pd2(vgpu, pd2_pa, pd2_ap, bar1_off, true, out);
}

static inline void bar1_snap_store_pte(u64 *snap, u32 idx, int lap,
				       u64 pa, u64 fb_size)
{
	if (lap == BAR1_AP_FB) {
		if (pa + PAGE_SIZE <= fb_size)
			snap[idx] = (pa & BAR1_SNAP_PA_MASK) | BAR1_TGT_VIDMEM;
	} else {
		snap[idx] = (pa & BAR1_SNAP_PA_MASK) | BAR1_TGT_SYSMEM;
	}
}

static void bar1_snap_walk_pt_small(struct nv_vgpu_device *vgpu,
				    struct bar1_snap_scratch *sc,
				    u64 *snap, u32 base_pg, u32 pg_lim,
				    u64 small, u64 fb_size)
{
	int sap = gmmu_v2_pde_ap(small);
	u64 pt;
	u32 s;

	if ((small & 1ULL) || sap < 0)
		return;
	pt = gmmu_v2_addr_4k(small, sap == BAR1_AP_FB);
	if (!bar1_pa_valid(pt, sap) ||
	    bar1_read_mem(vgpu, pt, (u32)sap, sc->pt4k, sizeof(sc->pt4k), true))
		return;

	for (s = 0; s < pg_lim; s++) {
		u64 pte = sc->pt4k[s];
		int lap;
		u64 pa;

		if (!(pte & 1ULL))
			continue;
		lap = gmmu_v2_pte_ap(pte);
		if (lap < 0)
			continue;
		pa = gmmu_v2_addr_4k(pte, lap == BAR1_AP_FB);
		bar1_snap_store_pte(snap, base_pg + s, lap, pa, fb_size);
	}
}

static void bar1_snap_walk_pt_big(struct nv_vgpu_device *vgpu,
				  struct bar1_snap_scratch *sc,
				  u64 *snap, u32 base_pg, u32 pg_lim,
				  u64 big, u64 fb_size)
{
	int bap;
	u64 pt;
	u32 k, j, s;

	if (big & 1ULL) {
		int lap = gmmu_v2_pte_ap(big);
		u64 base_pa;

		if (lap < 0)
			return;
		base_pa = gmmu_v2_addr_4k(big, lap == BAR1_AP_FB);
		for (s = 0; s < pg_lim; s++) {
			if (snap[base_pg + s])
				continue;
			bar1_snap_store_pte(snap, base_pg + s, lap,
					    base_pa + ((u64)s << PAGE_SHIFT),
					    fb_size);
		}
		return;
	}

	bap = gmmu_v2_pde_ap(big);
	if (bap < 0)
		return;
	pt = gmmu_v2_dual_pde_big_addr(big, bap == BAR1_AP_FB);
	if (!bar1_pa_valid(pt, bap) ||
	    bar1_read_mem(vgpu, pt, (u32)bap, sc->pt64k, sizeof(sc->pt64k),
			  true))
		return;

	for (k = 0; k < 32u; k++) {
		u64 pte = sc->pt64k[k];
		int lap;
		u64 base_pa;

		if (!(pte & 1ULL))
			continue;
		lap = gmmu_v2_pte_ap(pte);
		if (lap < 0)
			continue;
		base_pa = gmmu_v2_addr_4k(pte, lap == BAR1_AP_FB);
		for (j = 0; j < 16u; j++) {
			s = k * 16u + j;
			if (s >= pg_lim)
				break;
			if (snap[base_pg + s])
				continue;
			bar1_snap_store_pte(snap, base_pg + s, lap,
					    base_pa + ((u64)j << PAGE_SHIFT),
					    fb_size);
		}
	}
}

/**
 * bar1_build_snap - Build a page-indexed BAR1 GMMU translation snapshot
 * @vgpu: Target vGPU mediated device
 * @pd2_pa: Physical address of the guest BAR1 PD2 root
 * @pd2_ap: Aperture of @pd2_pa (FB or SYS)
 * @pages_out: Receives the number of 4 KiB BAR1 pages covered by the snapshot
 *
 * Walks the guest's BAR1 GMMU hierarchy in bulk outside BAR1 locks so
 * demand-paged VMA faults can resolve translations locklessly.
 *
 * Return: Allocated snapshot array of @pages_out entries, or NULL on failure.
 */
static u64 *bar1_build_snap(struct nv_vgpu_device *vgpu, u64 pd2_pa, u32 pd2_ap,
			    u32 *pages_out)
{
	u64 bar1_size = vgpu->bars[1].size;
	u64 fb_size = nv_vgpu_fb_emul_size(vgpu);
	u32 n_pages = (u32)(bar1_size >> PAGE_SHIFT);
	u32 n_pd1, i1, i0;
	u64 e2 = 0, pd1_pa;
	int ap1;
	u64 *snap;
	struct bar1_snap_scratch *sc;

	*pages_out = 0;
	if (!n_pages || !bar1_pa_valid(pd2_pa, (int)pd2_ap))
		return NULL;

	snap = kvcalloc(n_pages, sizeof(u64), GFP_KERNEL);
	if (!snap)
		return NULL;

	sc = kvmalloc(sizeof(*sc), GFP_KERNEL);
	if (!sc) {
		kvfree(snap);
		return NULL;
	}

	if (bar1_read_mem(vgpu, pd2_pa, pd2_ap, &e2, sizeof(e2), true) ||
	    !e2 || (e2 & 1ULL))
		goto out;
	ap1 = gmmu_v2_pde_ap(e2);
	if (ap1 < 0)
		goto out;
	pd1_pa = gmmu_v2_addr_4k(e2, ap1 == BAR1_AP_FB);
	if (!bar1_pa_valid(pd1_pa, ap1))
		goto out;

	n_pd1 = min_t(u32, 512u,
		      max_t(u32, 1u,
			    (u32)((bar1_size + (1ULL << 29) - 1ULL) >> 29)));
	if (bar1_read_mem(vgpu, pd1_pa, (u32)ap1, sc->pd1,
			  (size_t)n_pd1 * sizeof(u64), true))
		goto out;

	for (i1 = 0; i1 < n_pd1; i1++) {
		u64 e1 = sc->pd1[i1];
		u64 pd0_pa;
		int ap0;

		if (!e1 || (e1 & 1ULL))
			continue;
		ap0 = gmmu_v2_pde_ap(e1);
		if (ap0 < 0)
			continue;
		pd0_pa = gmmu_v2_addr_4k(e1, ap0 == BAR1_AP_FB);
		if (!bar1_pa_valid(pd0_pa, ap0))
			continue;
		if (bar1_read_mem(vgpu, pd0_pa, (u32)ap0, sc->pd0,
				  sizeof(sc->pd0), true))
			continue;

		for (i0 = 0; i0 < 256u; i0++) {
			u32 base_pg = (i1 << 17) + (i0 << 9);
			u32 pg_lim;
			u64 big, small;

			if (base_pg >= n_pages)
				break;
			pg_lim = min_t(u32, 512u, n_pages - base_pg);
			big = sc->pd0[2u * i0];
			small = sc->pd0[2u * i0 + 1u];

			if ((!big || big == 0x8ULL) &&
			    (!small || small == 0x8ULL))
				continue;

			/* 1. 4 KiB PT_SMALL */
			bar1_snap_walk_pt_small(vgpu, sc, snap, base_pg,
						pg_lim, small, fb_size);
			/* 2 & 3. 2 MiB leaf or 64 KiB PT_BIG in big half */
			bar1_snap_walk_pt_big(vgpu, sc, snap, base_pg,
					      pg_lim, big, fb_size);
		}
	}

out:
	kvfree(sc);
	*pages_out = n_pages;
	return snap;
}

/*
 * ============================================================
 * BAR1 demand-paged VMA operations
 * ============================================================
 */

static void nv_vgpu_bar1_vma_open(struct vm_area_struct *vma)
{
	struct nv_vgpu_device *vgpu = vma->vm_private_data;

	if (!vgpu)
		return;
	mutex_lock(&vgpu->bar1_mapping_lock);
	if (vma->vm_file)
		vgpu->bar1_mapping = vma->vm_file->f_mapping;
	nv_vgpu_mm_track_add_locked(&vgpu->bar1_mm_track, vma->vm_mm);
	WRITE_ONCE(vgpu->bar1_vma_count, vgpu->bar1_vma_count + 1);
	mutex_unlock(&vgpu->bar1_mapping_lock);
}

static void nv_vgpu_bar1_vma_close(struct vm_area_struct *vma)
{
	struct nv_vgpu_device *vgpu = vma->vm_private_data;
	struct mm_struct *drop_mm;

	if (!vgpu)
		return;
	mutex_lock(&vgpu->bar1_mapping_lock);
	drop_mm = nv_vgpu_mm_track_del_locked(&vgpu->bar1_mm_track, vma->vm_mm);
	if (vgpu->bar1_vma_count > 0)
		WRITE_ONCE(vgpu->bar1_vma_count, vgpu->bar1_vma_count - 1);
	if (vgpu->bar1_vma_count == 0) {
		vgpu->bar1_mapping = NULL;
		vgpu->bar1_mm_track.overflow = false;
	}
	mutex_unlock(&vgpu->bar1_mapping_lock);
	if (drop_mm)
		mmdrop(drop_mm);
}

/*
 * Finish a fault that mapped a page into a VMA we may zap at any moment.
 *
 * KVM looks the PTE up again after fixup_user_fault(). If a zap (TLB
 * invalidate, GDDR6 promotion, PRAMIN window move) removed it in between, the
 * second lookup fails, KVM_RUN returns -EFAULT and QEMU stops the VM. Report
 * the first attempt as VM_FAULT_RETRY with the mmap lock dropped: KVM then
 * starts its lookup over instead of trusting the PTE.
 */
vm_fault_t nv_vgpu_fault_done(struct nv_vgpu_device *vgpu,
			      struct vm_fault *vmf, vm_fault_t ret)
{
	if (ret != VM_FAULT_NOPAGE)
		return ret;
	if (!fault_flag_allow_retry_first(vmf->flags) ||
	    (vmf->flags & (FAULT_FLAG_RETRY_NOWAIT | FAULT_FLAG_VMA_LOCK)))
		return ret;
	mmap_read_unlock(vmf->vma->vm_mm);
	return VM_FAULT_RETRY;
}

/*
 * A BAR1 page of video memory is mapped only when no block of it is in GDDR6
 * (the shadow would hold old data) and it is pinned for the current BAR1
 * epoch (a promotion could otherwise move it while the guest maps it). A
 * failed copy back from GDDR6 is retried a few times; a pin that keeps
 * racing BAR1 invalidates gets more tries. After that the fault fails:
 * mapping the page anyway would show the guest stale memory.
 */
#define BAR1_FAULT_GDDR6_TRIES	8
#define BAR1_FAULT_PIN_TRIES	64

static DEFINE_RATELIMIT_STATE(bar1_fault_rs, 5 * HZ, 10);
static DEFINE_RATELIMIT_STATE(bar2_access_rs, 5 * HZ, 10);

/*
 * Demotion attempts of one BAR1 fault: all of them, and those made while a
 * block of the page was in GDDR6 (a later translation may name another page).
 */
struct bar1_fault_try {
	int tries;
	int gddr6_tries;
	int last_ret;
};

static bool bar1_fault_may_retry(struct nv_vgpu_device *vgpu, u64 fb_off,
				 const struct bar1_fault_try *t, bool in_gddr6)
{
	if (in_gddr6 && t->gddr6_tries < BAR1_FAULT_GDDR6_TRIES)
		return true;
	if (!in_gddr6 && t->tries < BAR1_FAULT_PIN_TRIES)
		return true;
	if (__ratelimit(&bar1_fault_rs))
		nv_vgpu_err(vgpu,
			    "BAR1 page at video memory 0x%llx not mapped: %s after %d tries (last error %d)\n",
			    fb_off, in_gddr6 ? "still in GDDR6" : "not pinned",
			    in_gddr6 ? t->gddr6_tries : t->tries, t->last_ret);
	return false;
}

/*
 * Called with bar1_mmu_sem held for reading. Returns 0 when the video memory
 * page at @fb_off can be mapped now. Otherwise bar1_mmu_sem has been dropped
 * and the return value is -EAGAIN (demoted or pinned: fault again) or
 * -EIO (give up).
 */
static int bar1_fault_vidmem_ready(struct nv_vgpu_device *vgpu, u64 fb_off,
				   u64 bar1_epoch, struct bar1_fault_try *t)
{
	bool in_gddr6;

	if (!gsp_phys_verbatim_fb_needs_sysmem_epoch(vgpu, fb_off, PAGE_SIZE,
						     true, bar1_epoch))
		return 0;
	up_read(&vgpu->bar1_mmu_sem);
	in_gddr6 = gsp_phys_verbatim_fb_needs_sysmem(vgpu, fb_off, PAGE_SIZE,
						     false);
	if (!bar1_fault_may_retry(vgpu, fb_off, t, in_gddr6))
		return -EIO;
	t->last_ret = gsp_phys_verbatim_fb_require_sysmem_epoch(vgpu, fb_off,
								PAGE_SIZE, true,
								bar1_epoch);
	t->tries++;
	if (in_gddr6)
		t->gddr6_tries++;
	return -EAGAIN;
}

static vm_fault_t nv_vgpu_bar1_vma_fault(struct vm_fault *vmf)
{
	struct vm_area_struct *vma = vmf->vma;
	struct nv_vgpu_device *vgpu = vma->vm_private_data;
	u64 region_base = VFIO_PCI_INDEX_TO_OFFSET(VFIO_PCI_BAR1_REGION_INDEX);
	u64 file_off = (u64)vmf->pgoff << PAGE_SHIFT;
	u64 bar1_off;
	u64 fb_size;
	unsigned long pfn;
	struct bar1_translation tr;
	vm_fault_t ret;
	u64 bar1_epoch;
	struct bar1_fault_try demote = { 0 };
	int busy;

	if (!vgpu || !vgpu->bars[1].vaddr || !vgpu->bar1_sparse_page)
		return VM_FAULT_SIGBUS;
	if (file_off < region_base ||
	    file_off - region_base >= vgpu->bars[1].size)
		return VM_FAULT_SIGBUS;

	bar1_off = file_off - region_base;
	fb_size = nv_vgpu_fb_emul_size(vgpu);
	atomic64_inc(&vgpu->bar1_faults);

retry_fault:
	down_read(&vgpu->bar1_mmu_sem);
	bar1_epoch = (u64)atomic64_read(&vgpu->bar1_invals);

	if (!READ_ONCE(nv_vgpu_bar1_mmu) || !vgpu->bar1_pd2_valid) {
		if (bar1_off + PAGE_SIZE <= fb_size) {
			busy = bar1_fault_vidmem_ready(vgpu, bar1_off,
						       bar1_epoch, &demote);
			if (busy)
				goto not_ready;
			pfn = vmalloc_to_pfn((u8 *)vgpu->bars[1].vaddr +
					     bar1_off);
		} else {
			pfn = page_to_pfn(vgpu->bar1_sparse_page);
		}
	} else {
		nv_vgpu_bar1_translate_locked(vgpu, bar1_off, &tr);
		if (tr.kind == BAR1_TGT_VIDMEM &&
		    tr.pa + PAGE_SIZE >= tr.pa &&
		    tr.pa + PAGE_SIZE <= fb_size) {
			busy = bar1_fault_vidmem_ready(vgpu, tr.pa,
						       bar1_epoch, &demote);
			if (busy)
				goto not_ready;
			pfn = vmalloc_to_pfn((u8 *)vgpu->bars[1].vaddr + tr.pa);
		} else if (tr.kind == BAR1_TGT_SYSMEM &&
			   gsp_phys_guest_ram_active_vgpu(vgpu)) {
			u64 hpa = 0;
			struct page *pg = NULL;

			if (!gsp_phys_gpa_pin_vgpu_direct(vgpu,
							  tr.pa & PAGE_MASK,
							  &hpa, &pg)) {
				if (bar1_sys_pin_record(vgpu, pg)) {
					put_page(pg);
					up_read(&vgpu->bar1_mmu_sem);
					return VM_FAULT_OOM;
				}
				pfn = (unsigned long)(hpa >> PAGE_SHIFT);
			} else {
				pfn = page_to_pfn(vgpu->bar1_sparse_page);
			}
		} else {
			pfn = page_to_pfn(vgpu->bar1_sparse_page);
		}
	}

	ret = vmf_insert_pfn(vma, vmf->address & PAGE_MASK, pfn);
	up_read(&vgpu->bar1_mmu_sem);
	return nv_vgpu_fault_done(vgpu, vmf, ret);

not_ready:
	/* bar1_mmu_sem was dropped. */
	if (busy == -EAGAIN)
		goto retry_fault;
	return VM_FAULT_SIGBUS;
}

static const struct vm_operations_struct nv_vgpu_bar1_vm_ops = {
	.open  = nv_vgpu_bar1_vma_open,
	.close = nv_vgpu_bar1_vma_close,
	.fault = nv_vgpu_bar1_vma_fault,
};

/*
 * ============================================================
 * Public BAR1 MMU interface
 * ============================================================
 */

bool nv_vgpu_bar1_mmu_active(const struct nv_vgpu_device *vgpu)
{
	return READ_ONCE(nv_vgpu_bar1_mmu) && vgpu &&
	       READ_ONCE(vgpu->bar1_pd2_valid);
}

int nv_vgpu_bar1_mmap(struct nv_vgpu_device *vgpu, struct vm_area_struct *vma)
{
	u64 region_base = VFIO_PCI_INDEX_TO_OFFSET(VFIO_PCI_BAR1_REGION_INDEX);
	u64 region_size = vgpu->bars[1].size;
	u64 offset = (u64)vma->vm_pgoff << PAGE_SHIFT;
	unsigned long size = vma->vm_end - vma->vm_start;

	if (!vgpu->bars[1].vaddr || region_size == 0)
		return -ENODEV;
	if (offset < region_base || offset + size < offset ||
	    offset + size > region_base + region_size)
		return -EINVAL;

	if (!READ_ONCE(nv_vgpu_bar1_mmu)) {
		unsigned long vram_off = (unsigned long)(offset - region_base);
		unsigned long pos;

		vm_flags_set(vma, VM_DONTEXPAND | VM_DONTDUMP);
		vma->vm_page_prot = pgprot_writecombine(vma->vm_page_prot);
		for (pos = 0; pos < size; pos += PAGE_SIZE) {
			unsigned long pfn =
				vmalloc_to_pfn((u8 *)vgpu->bars[1].vaddr +
					       vram_off + pos);

			if (remap_pfn_range(vma, vma->vm_start + pos, pfn,
					    PAGE_SIZE, vma->vm_page_prot))
				return -EAGAIN;
		}
		return 0;
	}

	if (!vgpu->bar1_sparse_page)
		return -ENODEV;

	/*
	 * Demand-paged PFNMAP VMA: keep default WB vm_page_prot to match
	 * vzalloc and guest shmem backing pages without PAT aliasing.
	 */
	vm_flags_set(vma, VM_IO | VM_PFNMAP | VM_DONTEXPAND | VM_DONTDUMP);
	vma->vm_private_data = vgpu;
	vma->vm_ops = &nv_vgpu_bar1_vm_ops;

	mutex_lock(&vgpu->bar1_mapping_lock);
	if (vma->vm_file)
		vgpu->bar1_mapping = vma->vm_file->f_mapping;
	nv_vgpu_mm_track_add_locked(&vgpu->bar1_mm_track, vma->vm_mm);
	WRITE_ONCE(vgpu->bar1_vma_count, vgpu->bar1_vma_count + 1);
	mutex_unlock(&vgpu->bar1_mapping_lock);

	return 0;
}

int nv_vgpu_bar1_read(struct nv_vgpu_device *vgpu, u64 bar1_off,
		      void *dst, size_t count)
{
	u64 fb_size = nv_vgpu_fb_emul_size(vgpu);
	size_t done = 0;

	if (!vgpu || !vgpu->bars[1].vaddr || !dst)
		return -ENODEV;
	if (bar1_off + count < bar1_off || bar1_off + count > vgpu->bars[1].size)
		return -EINVAL;

	memset(dst, 0, count);

	if (!nv_vgpu_bar1_mmu_active(vgpu)) {
		if (bar1_off + count <= fb_size)
			return gsp_phys_verbatim_fb_access(vgpu, bar1_off, dst,
							   count, false);
		return 0;
	}

	while (done < count) {
		u64 cur = bar1_off + done;
		size_t chunk = min_t(size_t, count - done,
				     (size_t)(PAGE_SIZE - (cur & (PAGE_SIZE - 1))));
		struct bar1_translation tr;

		nv_vgpu_bar1_translate(vgpu, cur, true, &tr);
		if (tr.kind == BAR1_TGT_VIDMEM) {
			if (tr.pa + chunk >= tr.pa && tr.pa + chunk <= fb_size) {
				int ret;

				ret = gsp_phys_verbatim_fb_access(vgpu, tr.pa,
								  (u8 *)dst + done,
								  chunk, false);
				if (ret)
					return ret;
			}
		} else if (tr.kind == BAR1_TGT_SYSMEM) {
			if (vgsp_is_host_client(vgpu))
				(void)vgsp_host_mem_rw(tr.pa,
					(u8 *)dst + done, chunk, false);
			else if (gsp_phys_guest_ram_active_vgpu(vgpu))
				(void)gsp_phys_gpa_read_vgpu_direct(vgpu, tr.pa,
					(u8 *)dst + done, chunk);
			else
				(void)vfio_dma_rw(&vgpu->vfio_dev, tr.pa,
					(u8 *)dst + done, chunk, false);
		}
		done += chunk;
	}
	return 0;
}

int nv_vgpu_bar1_write(struct nv_vgpu_device *vgpu, u64 bar1_off,
		       const void *src, size_t count)
{
	u64 fb_size = nv_vgpu_fb_emul_size(vgpu);
	size_t done = 0;

	if (!vgpu || !vgpu->bars[1].vaddr || !src)
		return -ENODEV;
	if (bar1_off + count < bar1_off || bar1_off + count > vgpu->bars[1].size)
		return -EINVAL;

	if (!nv_vgpu_bar1_mmu_active(vgpu)) {
		if (bar1_off + count <= fb_size)
			return gsp_phys_verbatim_fb_access(vgpu, bar1_off,
							   (void *)src, count,
							   true);
		return 0;
	}

	while (done < count) {
		u64 cur = bar1_off + done;
		size_t chunk = min_t(size_t, count - done,
				     (size_t)(PAGE_SIZE - (cur & (PAGE_SIZE - 1))));
		struct bar1_translation tr;

		nv_vgpu_bar1_translate(vgpu, cur, true, &tr);
		if (tr.kind == BAR1_TGT_VIDMEM) {
			if (tr.pa + chunk >= tr.pa && tr.pa + chunk <= fb_size) {
				int ret;

				ret = gsp_phys_verbatim_fb_access(vgpu, tr.pa,
								  (u8 *)src + done,
								  chunk, true);
				if (ret)
					return ret;
			}
		} else if (tr.kind == BAR1_TGT_SYSMEM) {
			if (vgsp_is_host_client(vgpu))
				(void)vgsp_host_mem_rw(tr.pa,
					(void *)((const u8 *)src + done),
					chunk, true);
			else if (gsp_phys_guest_ram_active_vgpu(vgpu))
				(void)gsp_phys_gpa_write_vgpu_direct(vgpu, tr.pa,
					(const u8 *)src + done, chunk);
			else
				(void)vfio_dma_rw(&vgpu->vfio_dev, tr.pa,
					(void *)((const u8 *)src + done),
					chunk, true);
		}
		done += chunk;
	}
	return 0;
}

void nv_vgpu_bar1_on_mmu_invalidate(struct nv_vgpu_device *vgpu, u64 pdb_gpa,
				    bool pdb_sys, bool all_pdb, u32 val)
{
	u64 bar1_base;
	bool is_bar1;
	u64 *new_snap = NULL, *old_snap = NULL;
	u32 new_snap_pages = 0;
	u64 snap_pd2_pa = 0;
	u32 snap_pd2_ap = 0;
	struct page **old_pins = NULL;
	u32 old_pin_count = 0;
	u64 new_epoch;

	(void)val;

	if (!vgpu || !vgpu->bar1_sparse_page || !READ_ONCE(nv_vgpu_bar1_mmu))
		return;

	bar1_base = nv_vgpu_bar1_pde_base(vgpu);
	is_bar1 = all_pdb || (!pdb_sys && bar1_base && pdb_gpa == bar1_base);
	if (!is_bar1)
		return;

	if (!READ_ONCE(vgpu->bar1_pd2_valid)) {
		if (!nv_vgpu_bar1_latch_root(vgpu, pdb_gpa))
			return;
	}

	/*
	 * When guest-RAM direct backing is not active, build a fresh snapshot
	 * outside all BAR1 locks so vfio_dma_rw() never nests under
	 * bar1_mmu_sem.
	 */
	if (!gsp_phys_guest_ram_active_vgpu(vgpu)) {
		bool valid;

		down_read(&vgpu->bar1_mmu_sem);
		valid = vgpu->bar1_pd2_valid;
		snap_pd2_pa = vgpu->bar1_pd2_pa;
		snap_pd2_ap = vgpu->bar1_pd2_ap;
		up_read(&vgpu->bar1_mmu_sem);

		if (valid)
			new_snap = bar1_build_snap(vgpu, snap_pd2_pa,
						   snap_pd2_ap,
						   &new_snap_pages);
	}

	/*
	 * Fault barrier: wait for any in-flight .fault to finish installing
	 * its PTE (and recording any sysmem pin), advance bar1_invals epoch,
	 * swap in the fresh snapshot if built, and steal the previous pin
	 * vector BEFORE zapping VMAs. Dropping bar1_mmu_sem before
	 * unmap_mapping_range() preserves the acyclic lock order; bumping
	 * bar1_invals inside bar1_mmu_sem guarantees any fault that runs
	 * after bar1_zap_vmas() stamps >= new_epoch and cannot be unpinned
	 * by fb_unpin_bar1_before(new_epoch).
	 */
	down_write(&vgpu->bar1_mmu_sem);
	new_epoch = (u64)atomic64_inc_return(&vgpu->bar1_invals);
	if (new_snap) {
		if (vgpu->bar1_pd2_valid &&
		    vgpu->bar1_pd2_pa == snap_pd2_pa &&
		    vgpu->bar1_pd2_ap == snap_pd2_ap) {
			old_snap = vgpu->bar1_snap;
			vgpu->bar1_snap = new_snap;
			vgpu->bar1_snap_pages = new_snap_pages;
			new_snap = NULL;
		}
	}
	bar1_sys_pins_steal(vgpu, &old_pins, &old_pin_count);
	up_write(&vgpu->bar1_mmu_sem);

	kvfree(new_snap);
	kvfree(old_snap);

	bar1_zap_vmas(vgpu);
	gsp_phys_verbatim_fb_unpin_bar1_before(vgpu, new_epoch);
	bar1_sys_pins_release(old_pins, old_pin_count);
}

/*
 * Release stale BAR1_PIN marks for guest drivers (such as nvdriver) that
 * maintain a static 1:1 BAR1 window and zero newly allocated VRAM via BAR1
 * before mapping it into a user GPU VAS without issuing a BAR1-PDB
 * MMU_INVALIDATE. Zapping the BAR1 VMAs first preserves strict coherence: any
 * subsequent CPU access through BAR1 transparently faults and demotes the
 * touched 64 KiB block back from physical GDDR6.
 */
void nv_vgpu_bar1_unpin_for_gddr6(struct nv_vgpu_device *vgpu)
{
	u64 new_epoch;

	if (!vgpu || !vgpu->bar1_sparse_page || !READ_ONCE(nv_vgpu_bar1_mmu) ||
	    !gsp_phys_verbatim_fb_has_bar1_pins(vgpu))
		return;

	down_write(&vgpu->bar1_mmu_sem);
	new_epoch = (u64)atomic64_inc_return(&vgpu->bar1_invals);
	up_write(&vgpu->bar1_mmu_sem);

	bar1_zap_vmas(vgpu);
	gsp_phys_verbatim_fb_unpin_bar1_before(vgpu, new_epoch);
}

void nv_vgpu_bar1_reset(struct nv_vgpu_device *vgpu)
{
	u64 *old_snap = NULL;
	struct page **old_pins = NULL;
	u32 old_pin_count = 0;
	bool was_valid;

	if (!vgpu || !vgpu->bar1_sparse_page)
		return;

	down_write(&vgpu->bar1_mmu_sem);
	was_valid = vgpu->bar1_pd2_valid;

	if (vgpu->bar1_pdb_bar3_off != ~0ULL && vgpu->bars[3].vaddr &&
	    vgpu->bar1_pdb_bar3_off + 32ULL <= vgpu->bars[3].size)
		memset((u8 *)vgpu->bars[3].vaddr + vgpu->bar1_pdb_bar3_off,
		       0, 32);

	if (vgpu->bars[1].vaddr) {
		u64 bar1_base = nv_vgpu_bar1_pde_base(vgpu);

		if (bar1_base && bar1_base + 32ULL <= nv_vgpu_fb_emul_size(vgpu))
			memset((u8 *)vgpu->bars[1].vaddr + bar1_base, 0, 32);
	}

	WRITE_ONCE(vgpu->bar1_pd2_valid, false);
	vgpu->bar1_pd2_pa = 0;
	vgpu->bar1_pd2_ap = 0;
	vgpu->bar1_pdb_bar3_off = ~0ULL;
	vgpu->bar1_log_count = 0;

	old_snap = vgpu->bar1_snap;
	vgpu->bar1_snap = NULL;
	vgpu->bar1_snap_pages = 0;

	bar1_sys_pins_steal(vgpu, &old_pins, &old_pin_count);
	up_write(&vgpu->bar1_mmu_sem);

	bar1_zap_vmas(vgpu);
	nv_vgpu_pramin_zap_vmas(vgpu);
	bar1_sys_pins_release(old_pins, old_pin_count);
	kvfree(old_snap);
	clear_page(page_address(vgpu->bar1_sparse_page));

	if (was_valid || old_pin_count) {
		pr_info("vgsp-bar1: reset (faults=%lld invals=%lld released_pins=%u)\n",
			(long long)atomic64_read(&vgpu->bar1_faults),
			(long long)atomic64_read(&vgpu->bar1_invals),
			old_pin_count);
	}
}

int nv_vgpu_bar1_mmu_init(struct nv_vgpu_device *vgpu)
{
	if (!vgpu)
		return -EINVAL;

	init_rwsem(&vgpu->bar1_mmu_sem);
	mutex_init(&vgpu->bar1_mapping_lock);
	mutex_init(&vgpu->bar1_sys_pin_lock);
	vgpu->bar1_mapping = NULL;
	vgpu->bar1_vma_count = 0;
	memset(&vgpu->bar1_mm_track, 0, sizeof(vgpu->bar1_mm_track));
	vgpu->bar1_pd2_valid = false;
	vgpu->bar1_pd2_pa = 0;
	vgpu->bar1_pd2_ap = 0;
	vgpu->bar1_pdb_bar3_off = ~0ULL;
	vgpu->bar1_snap = NULL;
	vgpu->bar1_snap_pages = 0;
	vgpu->bar1_sys_pins = NULL;
	vgpu->bar1_sys_pin_count = 0;
	vgpu->bar1_sys_pin_cap = 0;
	atomic64_set(&vgpu->bar1_faults, 0);
	atomic64_set(&vgpu->bar1_invals, 0);
	vgpu->bar1_log_count = 0;

	vgpu->bar1_sparse_page = alloc_page(GFP_KERNEL | __GFP_ZERO);
	if (!vgpu->bar1_sparse_page)
		return -ENOMEM;

	nv_vgpu_info(vgpu,
		     "BAR1 MMU initialized (bar1_mmu=%d bar1_pde_base=0x%llx bar2_pde_base=0x%llx)",
		     nv_vgpu_bar1_mmu ? 1 : 0,
		     nv_vgpu_bar1_pde_base(vgpu),
		     nv_vgpu_bar2_pde_base(vgpu));
	return 0;
}

void nv_vgpu_bar1_mmu_cleanup(struct nv_vgpu_device *vgpu)
{
	if (!vgpu || !vgpu->bar1_sparse_page)
		return;

	nv_vgpu_bar1_reset(vgpu);
	nv_vgpu_mm_track_drain(&vgpu->bar1_mm_track, &vgpu->bar1_mapping_lock);

	__free_page(vgpu->bar1_sparse_page);
	vgpu->bar1_sparse_page = NULL;
}

/*
 * ============================================================
 * GA10x guest BAR2 (PCI BAR3) translation
 * ============================================================
 *
 * The guest RM maps its RM-internal vidmem (VAS page tables, instance
 * blocks, ...) through BAR2 and writes it with the CPU. A flat BAR3
 * shadow keeps those bytes out of the emulated FB, so nothing that reads
 * FB (the semaphore service's GMMU walks, CE emulation) ever sees them.
 * Like GSP-RM, take the BAR2 root from the guest's UPDATE_BAR_PDE and
 * translate every trapped BAR3 access through the guest's own BAR2 page
 * tables (GMMU v2, same walker as BAR1). Offsets with no root or no
 * mapping fall back to the shadow, so bootstrap accesses still work.
 */
void nv_vgpu_bar2_set_root(struct nv_vgpu_device *vgpu, u64 pd3_entry)
{
	int ap;

	if (!vgpu)
		return;
	ap = gmmu_v2_pde_ap(pd3_entry);
	if (!pd3_entry || (pd3_entry & 1ULL) || ap < 0) {
		WRITE_ONCE(vgpu->bar2_root_valid, false);
		pr_info("vgsp-bar2: BAR2 root cleared (pd3e=0x%llx)\n",
			pd3_entry);
		return;
	}
	vgpu->bar2_pd2_ap = (u32)ap;
	vgpu->bar2_pd2_pa = gmmu_v2_addr_4k(pd3_entry, ap == BAR1_AP_FB);
	/* Publish pd2_ap/pd2_pa before bar2_root_valid; pairs with nv_vgpu_bar2_rw(). */
	smp_wmb();
	WRITE_ONCE(vgpu->bar2_root_valid, true);
	pr_info("vgsp-bar2: BAR2 root pd3e=0x%llx -> PD2 %s 0x%llx (BAR3 accesses now translated)\n",
		pd3_entry, ap == BAR1_AP_FB ? "FB" : "SYS",
		vgpu->bar2_pd2_pa);
}

void nv_vgpu_bar2_rw(struct nv_vgpu_device *vgpu, u64 off, void *buf,
		     size_t len, bool write)
{
	u8 *shadow = vgpu->bars[3].vaddr;
	struct bar1_translation tr = { .kind = BAR1_TGT_SPARSE };

	if (READ_ONCE(vgpu->bar2_root_valid)) {
		u64 pd2_pa;
		u32 pd2_ap;

		/* Read pd2_ap/pd2_pa after the flag; pairs with the smp_wmb() above. */
		smp_rmb();
		pd2_pa = vgpu->bar2_pd2_pa;
		pd2_ap = vgpu->bar2_pd2_ap;
		if (vgsp_arch_is_blackwell(vgpu->arch)) {
			/*
			 * Blackwell 57-bit VER3: UPDATE_BAR_PDE passes PD4[0]
			 * (pageShift=56) pointing to PD3; read PD3[0] -> PD2.
			 */
			u64 e3 = 0;
			int ap2 = -ENODEV;

			if (!bar1_read_mem(vgpu, pd2_pa, pd2_ap, &e3,
					   sizeof(e3), true) &&
			    e3 && !(e3 & 1ULL))
				ap2 = gmmu_v2_pde_ap(e3);
			if (ap2 >= 0) {
				pd2_pa = gmmu_v2_addr_4k(e3, ap2 == BAR1_AP_FB);
				pd2_ap = (u32)ap2;
			} else {
				pd2_pa = 0;
				pd2_ap = BAR1_AP_SYS;
			}
		}
		bar1_walk_pd2(vgpu, pd2_pa, pd2_ap, off, true, &tr);
	}
	if (tr.kind == BAR1_TGT_VIDMEM &&
	    tr.pa + len <= nv_vgpu_fb_emul_size(vgpu) && vgpu->bars[1].vaddr) {
		int ret = gsp_phys_verbatim_fb_access(vgpu, tr.pa, buf, len,
						      write);

		/* A failed access must not show old memory: all ones. */
		if (ret) {
			if (!write)
				memset(buf, 0xff, len);
			if (__ratelimit(&bar2_access_rs))
				nv_vgpu_err(vgpu,
					    "BAR2 %s of video memory 0x%llx failed (%d)\n",
					    write ? "write" : "read", tr.pa,
					    ret);
		}
		return;
	}
	if (tr.kind == BAR1_TGT_SYSMEM) {
		int ret;

		if (gsp_phys_guest_ram_active_vgpu(vgpu))
			ret = write ?
			      gsp_phys_gpa_write_vgpu_direct(vgpu, tr.pa, buf, len) :
			      gsp_phys_gpa_read_vgpu_direct(vgpu, tr.pa, buf, len);
		else
			ret = vfio_dma_rw(&vgpu->vfio_dev, tr.pa, buf, len,
					  write);
		if (!ret)
			return;
	}
	/* No root yet, unmapped page or failed sysmem access: shadow. */
	if (!shadow || off + len > vgpu->bars[3].size) {
		if (!write)
			memset(buf, 0, len);
		return;
	}
	if (write)
		memcpy(shadow + off, buf, len);
	else
		memcpy(buf, shadow + off, len);
}
