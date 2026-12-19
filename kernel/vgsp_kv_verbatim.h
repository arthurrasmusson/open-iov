/* SPDX-License-Identifier: GPL-2.0 */
/* Private to gsp_phys_verbatim.c. Lock order: port -> verbatim_lock (L1)
 * -> one mirror_lock (L2). No allocation, scan or port lock at submission.
 * Only the 4K-page, coherent GB10 system-memory mirror is admitted here.
 */
#ifndef VGSP_KV_VERBATIM_H
#define VGSP_KV_VERBATIM_H

struct vgsp_kv_guard {
	struct list_head list;
	struct vgsp_okv_session session;
	struct nv_vgpu_device *vgpu;
	struct gsp_verbatim_vas *vas;
	u64 guest_root, hw_root;
	u32 pid, client, space, hw_space, root_slot;
	u32 count, submissions;
	u16 compute, copy, transport;
	bool invalid;
	bool gpu_tlb_inval, dma_unmapped, scrubbed, pre_destroy_inval;
	struct page *frames[];
};

#define VGSP_KV_HISTORY_MAX 64u
struct vgsp_kv_retired {
	struct vgsp_okv_domain domain;
	u64 lease;
	u32 pages, submissions;
	u16 transport;
	bool gpu_tlb_inval, dma_unmapped, scrubbed, cpu_clear;
};

static LIST_HEAD(kv_guards); /* includes active, draining and quarantined guards */
static struct vgsp_kv_retired kv_history[VGSP_KV_HISTORY_MAX];
static unsigned int kv_history_count;
static u32 kv_reserved_pages;
static unsigned int kv_guard_count;
static u64 kv_retired_guards, kv_quarantined_guards;
static u64 kv_retired_pages, kv_scrubbed_pages, kv_tlb_invals, kv_dma_unmaps;

#ifdef __KERNEL__
static bool kv_scrub_page(struct page *pg)
{
	void *addr = kmap_local_page(pg);
	bool clean;

	memzero_explicit(addr, PAGE_SIZE);
	clean = memchr_inv(addr, 0, PAGE_SIZE) == NULL;
	kunmap_local(addr);
	return clean;
}

static bool kv_page_cpu_clear(struct page *pg)
{
	return page_count(pg) == 1 && !folio_mapped(page_folio(pg));
}
#endif

static void kv_lane_lost(struct gsp_verbatim_lane *lane)
{
	struct vgsp_kv_guard *g = lane->vas ? lane->vas->kv : NULL;

	if (g && g->session.state != VGSP_OKV_DRAINING)
		WRITE_ONCE(g->invalid, true);
}

static bool kv_matches_lane(const struct vgsp_kv_guard *g,
			    const struct gsp_verbatim_lane *l)
{
	return l->state == VERBATIM_LANE_READY && l->hw.ready &&
		l->hw.h_channel && l->h_channel && l->process_id == g->pid &&
		l->h_client == g->client && l->h_vaspace == g->space &&
		l->hw.h_vas == g->hw_space && l->vgpu == g->vgpu &&
		l->vas == g->vas && l->is_ce == l->hw.is_ce &&
		(l->is_ce || (l->child_mask & GSP_PHYS_HW_CHILD_COMPUTE));
}

static bool kv_root_live(const struct vgsp_kv_guard *g)
{
	const struct gsp_verbatim_vas *vas = g->vas;

	return !READ_ONCE(g->invalid) && vas && !vas->dead &&
		vas->guest_pdb_pa == g->guest_root && !vas->guest_pdb_vidmem &&
		vas->hw_vas.active && vas->hw_vas.root.dma == g->hw_root &&
		vas->hw_vas.h_vas == g->hw_space && vas->h_client == g->client &&
		vas->h_vaspace == g->space;
}

static bool kv_allow_submit(struct gsp_verbatim_lane *lane)
{
	struct vgsp_kv_guard *g = lane->vas->kv;

	/* A lazy GR/CE stream joins only via the same live hardware VAS. */
	if (g->session.state != VGSP_OKV_ACTIVE || !kv_root_live(g) ||
	    !kv_matches_lane(g, lane) ||
	    (lane->kv_lease && lane->kv_lease != g->session.lease)) {
		WRITE_ONCE(g->invalid, true);
		return false;
	}
	lane->kv_lease = g->session.lease;
	return true;
}

static int kv_channels_locked(struct vgsp_kv_guard *g)
{
	unsigned int i;
	u16 compute = 0, copy = 0;

	if (!kv_root_live(g) || atomic_read(&g->vas->inflight_lanes))
		return -EBUSY;
	for (i = 0; i < ARRAY_SIZE(verbatim_lanes); i++) {
		struct gsp_verbatim_lane *l = &verbatim_lanes[i];

		if (l->state == VERBATIM_LANE_FREE || l->vas != g->vas)
			continue;
		if (!kv_matches_lane(g, l) || l->inflight || l->pipe_cnt || l->burst_active ||
		    (l->kv_lease && l->kv_lease != g->session.lease))
			return -EACCES;
		if (l->is_ce)
			copy++;
		else
			compute++;
	}
	if (!compute || !copy || compute < g->compute || copy < g->copy)
		return -ENXIO;
	g->compute = compute;
	g->copy = copy;
	return 0;
}

/* A protected KV allocation is fixed for the lease. Removal, replacement,
 * subtree loss or partial DMA unmap fences it; none transfers ownership.
 */
static void kv_changed_locked(struct gsp_verbatim_vas *vas,
			      struct gsp_verbatim_win *w, const u64 *new_ptes)
{
	struct vgsp_kv_guard *g = vas->kv;
	unsigned int s;

	/* Post-STOP draining already revoked GPU submissions and KV PTEs;
	 * normal unmap during worker exit is expected, but any valid re-map
	 * of a protected PFN still fences the binding.
	 */
	if (g->session.state == VGSP_OKV_DRAINING) {
		if (!new_ptes)
			return;
		for (s = 0; s < 512; s++) {
			if (w->pinned[s] && (new_ptes[s] & 1) &&
			    xa_load(&kv_frames, page_to_pfn(w->pinned[s])) == g) {
				WRITE_ONCE(g->invalid, true);
				return;
			}
		}
		return;
	}
	for (s = 0; s < 512; s++) {
		if (!w->pinned[s] || (new_ptes && !w->gb10b_huge &&
				     new_ptes[s] == w->guest_pte[s]))
			continue;
		if (xa_load(&kv_frames, page_to_pfn(w->pinned[s])) == g) {
			WRITE_ONCE(g->invalid, true);
			return;
		}
	}
}

static void kv_dma_unmap_locked(struct gsp_verbatim_vas *vas,
				struct gsp_verbatim_win *w, u64 start, u64 end)
{
	unsigned int s;

	if (vas->kv->session.state == VGSP_OKV_DRAINING)
		return;
	for (s = 0; s < 512; s++) {
		if (w->pinned[s] && start <= w->pinned_pa[s] && w->pinned_pa[s] < end &&
		    xa_load(&kv_frames, page_to_pfn(w->pinned[s])) == vas->kv) {
			WRITE_ONCE(vas->kv->invalid, true);
			return;
		}
	}
}

static void kv_drop_frames(struct vgsp_kv_guard *g)
{
	while (g->count) {
		struct page *pg = g->frames[--g->count];

		xa_erase(&kv_frames, page_to_pfn(pg));
		put_page(pg);
		if (!(g->count & 4095))
			cond_resched();
	}
}

static int kv_scrub_frames(struct vgsp_kv_guard *g)
{
	unsigned int i;

	for (i = 0; i < g->count; i++) {
		if (!kv_scrub_page(g->frames[i]))
			return -EIO;
		if (!(i & 4095))
			cond_resched();
	}
	wmb();
	if (!g->scrubbed)
		kv_scrubbed_pages += g->count;
	g->scrubbed = true;
	return 0;
}

static bool kv_cpu_aliases_clear(const struct vgsp_kv_guard *g)
{
	unsigned int i;

	for (i = 0; i < g->count; i++) {
		if (!kv_page_cpu_clear(g->frames[i]))
			return false;
		if (!(i & 4095))
			cond_resched();
	}
	return true;
}

/* Revoke all host GPU PTEs + SMMU/IOMMU DMA mappings for every protected span
 * in @g->vas and require an explicit hardware TLB invalidation before return.
 */
static int kv_revoke_vas_locked(struct vgsp_kv_guard *g)
{
	const struct vgsp_okv_request *q = &g->session.first;
	struct gsp_verbatim_vas *vas = g->vas;
	unsigned int i;
	u32 last_full_pde = U32_MAX;
	u64 unmapped = 0;
	int rc;

	if (!vas || !vas->hw_vas.active || !vas->hw_vas.h_vas)
		return -ESTALE;

	for (i = 0; i < vgsp_okv_spans(q); i++) {
		u64 va = q->span[i].base, end = va + q->span[i].bytes;

		while (va < end) {
			u32 pde = (u32)(va >> 21);
			u64 next_win = ((u64)(pde + 1u)) << 21;
			u64 seg_end = end < next_win ? end : next_win;
			struct gsp_verbatim_win *w;

			if (pde == last_full_pde) {
				va = seg_end;
				continue;
			}
			w = verbatim_vas_find_win(vas, pde);
			if (!w || !w->live)
				return -ESTALE;
			if (w->gb10b_huge) {
				unmapped += verbatim_gb10b_demote_huge_win_locked(vas, w, false);
				w->live = false;
				if (vas->live_wins)
					vas->live_wins--;
				last_full_pde = pde;
				va = seg_end;
			} else if (w->gb10b_batch_pinned) {
				if (w->installed && w->pt.va) {
					memset(w->pt.va, 0, PAGE_SIZE);
					dma_wmb();
				}
				rc = gsp_phys_hw_tlb_invalidate(vas->hw_vas.h_vas);
				if (rc)
					return rc;
				unmapped += verbatim_gb10b_unmap_4k_batch_pinned(
					vas->vgpu, w, 0, U64_MAX);
				w->live = false;
				w->fast_shape = 0;
				w->pte_hash = 0;
				if (vas->live_wins)
					vas->live_wins--;
				last_full_pde = pde;
				va = seg_end;
			} else {
				unsigned int s0 = (unsigned int)((va >> 12) & 511u);
				unsigned int s1 = s0 + (unsigned int)((seg_end - va) >> 12);
				unsigned int s;

				for (s = s0; s < s1; s++) {
					if (w->installed && w->pt.va)
						((__le64 *)w->pt.va)[s] = 0;
					w->host_pte[s] = 0;
					w->guest_pte[s] = 0;
				}
				dma_wmb();
				rc = gsp_phys_hw_tlb_invalidate(vas->hw_vas.h_vas);
				if (rc)
					return rc;
				for (s = s0; s < s1; s++) {
					if (!w->pinned[s])
						continue;
					if (w->pinned_ap[s])
						verbatim_page_own_del(vas->vgpu,
								      w->pinned_pa[s],
								      w->pinned_ap[s]);
					verbatim_gb10b_unmap_and_unpin(vas->vgpu,
								       w->pinned_pa[s],
								       w->pinned_dma[s],
								       w->pinned[s]);
					w->pinned[s] = NULL;
					w->pinned_dma[s] = 0;
					w->pinned_pa[s] = 0;
					w->pinned_ap[s] = 0;
					unmapped++;
				}
				w->fast_shape = 0;
				w->pte_hash = 0;
				va = seg_end;
			}
			cond_resched();
		}
	}
	rc = gsp_phys_hw_tlb_invalidate(vas->hw_vas.h_vas);
	if (rc)
		return rc;
	g->gpu_tlb_inval = true;
	g->dma_unmapped = true;
	kv_tlb_invals++;
	kv_dma_unmaps += unmapped;
	return 0;
}

static void kv_record_retired_locked(const struct vgsp_kv_guard *g, bool cpu_clear)
{
	unsigned int i, slot = kv_history_count;
	const struct vgsp_okv_domain *d = &g->session.first.domain;

	/* Update existing watermark for the same (tenant, session, namespace, rank)
	 * so history stays bounded without ever losing the highest generation.
	 */
	for (i = 0; i < kv_history_count; i++) {
		const struct vgsp_okv_domain *h = &kv_history[i].domain;

		if (h->tenant_id == d->tenant_id &&
		    h->logical_namespace == d->logical_namespace &&
		    h->agent_session_id == d->agent_session_id &&
		    h->rank == d->rank) {
			slot = i;
			break;
		}
	}
	if (slot >= VGSP_KV_HISTORY_MAX)
		slot = (unsigned int)(kv_retired_guards % VGSP_KV_HISTORY_MAX);
	else if (slot == kv_history_count)
		kv_history_count++;

	kv_history[slot].domain = *d;
	kv_history[slot].lease = g->session.lease;
	kv_history[slot].pages = g->count;
	kv_history[slot].submissions = g->submissions;
	kv_history[slot].transport = g->transport;
	kv_history[slot].gpu_tlb_inval = g->gpu_tlb_inval;
	kv_history[slot].dma_unmapped = g->dma_unmapped;
	kv_history[slot].scrubbed = g->scrubbed;
	kv_history[slot].cpu_clear = cpu_clear;
}

static void kv_retire_guard_locked(struct vgsp_kv_guard *g, bool cpu_clear)
{
	u32 pages = g->count;

	kv_record_retired_locked(g, cpu_clear);
	list_del(&g->list);
	if (kv_reserved_pages >= pages)
		kv_reserved_pages -= pages;
	if (kv_guard_count)
		kv_guard_count--;
	kv_retired_guards++;
	kv_retired_pages += pages;
	kv_drop_frames(g);
	kvfree(g);
}

static void kv_reap_deferred_locked(void)
{
	struct vgsp_kv_guard *g, *tmp;

	list_for_each_entry_safe(g, tmp, &kv_guards, list) {
		if (g->vas || g->session.state != VGSP_OKV_DRAINING ||
		    READ_ONCE(g->invalid) || !g->gpu_tlb_inval ||
		    !g->dma_unmapped || !g->scrubbed)
			continue;
		if (g->transport == VGSP_OKV_HOST) {
			if (!kv_cpu_aliases_clear(g))
				continue;
			if (kv_scrub_frames(g)) {
				g->session.state = VGSP_OKV_QUARANTINED;
				kv_quarantined_guards++;
				continue;
			}
			kv_retire_guard_locked(g, true);
		}
	}
}

void vgsp_kv_reap_deferred(void)
{
	mutex_lock(&verbatim_lock);
	kv_reap_deferred_locked();
	mutex_unlock(&verbatim_lock);
}

static void kv_pre_destroy_locked(struct gsp_verbatim_vas *vas)
{
	struct vgsp_kv_guard *g = vas->kv;

	if (!g)
		return;
	if (vas->hw_vas.active && vas->hw_vas.h_vas &&
	    gsp_phys_hw_tlb_invalidate(vas->hw_vas.h_vas) == 0) {
		g->pre_destroy_inval = true;
		kv_tlb_invals++;
	}
}

static void kv_detach_locked(struct gsp_verbatim_vas *vas)
{
	struct vgsp_kv_guard *g = vas->kv;

	if (!g)
		return;
	g->vas = NULL;
	g->vgpu = NULL;
	vas->kv = NULL;

	/* Clean retirement requires prior STOP (DRAINING), zero faults/tamper,
	 * completed GPU-TLB invalidation, SMMU/IOMMU DMA unmap, verified
	 * zero-scrub, and zero remaining lanes on this VAS. Host placements
	 * additionally require all CPU VMA aliases to be gone (page_count == 1,
	 * mapcount == 0) before releasing frames for reuse.
	 */
	if (g->session.state == VGSP_OKV_DRAINING && !READ_ONCE(g->invalid) &&
	    g->gpu_tlb_inval && g->dma_unmapped && g->scrubbed &&
	    vas->lane_refs == 0 && !atomic_read(&vas->inflight_lanes)) {
		if (g->transport == VGSP_OKV_HOST) {
			if (kv_cpu_aliases_clear(g) && kv_scrub_frames(g) == 0)
				kv_retire_guard_locked(g, true);
			/* Else stay DRAINING (detached) until host VMA exit. */
			return;
		}
		kv_retire_guard_locked(g, false);
		return;
	}

	/* Abnormal teardown, fault, ABORT or missing scrub: quarantine frames
	 * and PFN exclusions until backend shutdown. Never infer clean reuse.
	 */
	if (g->session.state != VGSP_OKV_QUARANTINED)
		kv_quarantined_guards++;
	g->session.state = VGSP_OKV_QUARANTINED;
}

/* Validate the installed host mirror, including all 512 subpages of a huge
 * mapping. Guest PTEs and SMMU IOVAs alone do not identify a physical frame.
 */
static int kv_frames_locked(struct vgsp_kv_guard *g, bool reserve)
{
	const struct vgsp_okv_request *q = &g->session.first;
	struct gsp_verbatim_vas *vas = g->vas;
	unsigned int i, n = 0;

	for (i = 0; i < vgsp_okv_spans(q); i++) {
		u64 va = q->span[i].base, end = va + q->span[i].bytes;

		for (; va < end; va += PAGE_SIZE, n++) {
			struct gsp_verbatim_win *w = verbatim_vas_find_win(vas, va >> 21);
			unsigned int s = (va >> 12) & 511;
			struct page *pg;
			u64 pte, dma;
			int rc;

			if (!w || !w->live || !w->installed || !w->pinned[s] ||
			    w->pinned_ap[s] != GSP_VERBATIM_AP_SYS)
				return -ENXIO;
			pg = w->pinned[s];
			pte = le64_to_cpu(w->host_pte[s]);
			if (!(pte & 1) || ((pte >> 1) & 3) < 2 || PageReserved(pg))
				return -EACCES;
			if (w->gb10b_huge) {
				dma = w->huge_dma + (s << 12);
				if (!w->huge_sgt.sgl || w->huge_pte != (pte - (s << 12)))
					return -EACCES;
			} else {
				dma = w->pinned_dma[s];
				if (!w->pt.va || ((__le64 *)w->pt.va)[s] != w->host_pte[s])
					return -EACCES;
			}
			if (!dma || (pte & 0x000ffffffffff000ULL) != dma)
				return -EACCES;
			if (reserve) {
				rc = xa_insert(&kv_frames, page_to_pfn(pg), g, GFP_KERNEL);
				if (rc)
					return rc;
				get_page(pg);
				g->frames[g->count++] = pg;
			} else if (n >= g->count || g->frames[n] != pg ||
				   xa_load(&kv_frames, page_to_pfn(pg)) != g) {
				return -ESTALE;
			}
			if (!(n & 4095))
				cond_resched();
		}
	}
	return n == g->count ? 0 : -ESTALE;
}

/* Reserve first, then serialize once with each mirror. A racing installer
 * either saw the PFN guard or its completed mapping is visible in this scan.
 */
static int kv_no_aliases_locked(struct vgsp_kv_guard *g)
{
	struct gsp_verbatim_vas *v;
	u32 matches = 0;

	list_for_each_entry(v, &verbatim_vas_list, list) {
		struct gsp_verbatim_win *w;
		unsigned int b, s;

		mutex_lock(&v->mirror_lock);
		/* Skip inactive, lane-less, window-less DUP_OBJECT metadata
		 * aliases (e.g. nvidia-uvm's mirrored handle of the same CUDA
		 * client PDB); any active/mirrored VAS sharing a root collides.
		 */
		if (v != g->vas && (v->hw_vas.active || v->lane_refs || v->nwins) &&
		    ((v->vgpu == g->vgpu && v->guest_pdb_pa == g->guest_root) ||
		     (v->hw_vas.active && v->hw_vas.root.dma == g->hw_root)))
			goto collision;
		hash_for_each(v->win_ht, b, w, node) {
			for (s = 0; s < 512; s++) {
				if (!w->pinned[s] || xa_load(&kv_frames, page_to_pfn(w->pinned[s])) != g)
					continue;
				if (v != g->vas || ++matches > g->count)
					goto collision;
			}
			cond_resched();
		}
		mutex_unlock(&v->mirror_lock);
	}
	return matches == g->count ? 0 : -ESTALE;
collision:
	mutex_unlock(&v->mirror_lock);
	return -EEXIST;
}

static int kv_prepare_locked(struct nv_vgpu_device *vgpu, u32 pid,
			     const struct vgsp_okv_request *q, u32 pages,
			     struct vgsp_kv_guard **out)
{
	struct gsp_verbatim_vas *vas = NULL;
	struct vgsp_kv_guard *g;
	unsigned int i;
	int rc;

	kv_reap_deferred_locked();
	/* Bound references even if an issuer never comes back for STOP. */
	if (kv_guard_count >= 8 || pages > 2 * VGSP_OKV_MAX_PAGES - kv_reserved_pages)
		return -ENOSPC;
	list_for_each_entry(g, &kv_guards, list) {
		rc = vgsp_okv_generation(&g->session.first.domain, &q->domain, g->vas != NULL);
		if (rc)
			return rc;
	}
	for (i = 0; i < kv_history_count; i++) {
		rc = vgsp_okv_generation(&kv_history[i].domain, &q->domain, false);
		if (rc)
			return rc;
	}
	for (i = 0; i < ARRAY_SIZE(verbatim_lanes); i++) {
		struct gsp_verbatim_lane *l = &verbatim_lanes[i];

		if (l->state != VERBATIM_LANE_READY || l->vgpu != vgpu ||
		    l->process_id != pid || !l->vas)
			continue;
		if (vas && vas != l->vas)
			return -ENOTUNIQ;
		vas = l->vas;
	}
	if (!vas || !vas->guest_pdb_pa || !vas->hw_vas.root.dma || vas->kv ||
	    !vas->h_client || !vas->h_vaspace || !vas->hw_vas.h_vas)
		return -ENXIO;
	g = kvzalloc(struct_size(g, frames, pages), GFP_KERNEL);
	if (!g)
		return -ENOMEM;
	g->session.first = *q;
	g->session.lease = get_random_u64();
	{
		struct vgsp_kv_guard *other;

		list_for_each_entry(other, &kv_guards, list) {
			if (other->session.lease == g->session.lease) {
				kvfree(g);
				return -EAGAIN;
			}
		}
	}
	g->session.state = VGSP_OKV_PREPARED;
	g->transport = vgsp_is_host_client(vgpu) ? VGSP_OKV_HOST : VGSP_OKV_GUEST;
	g->vgpu = vgpu;
	g->vas = vas;
	g->pid = pid;
	g->client = vas->h_client;
	g->space = vas->h_vaspace;
	g->guest_root = vas->guest_pdb_pa;
	g->hw_root = vas->hw_vas.root.dma;
	g->hw_space = vas->hw_vas.h_vas;
	g->root_slot = vas->hw_vas.vas_slot;
	mutex_lock(&vas->mirror_lock);
	rc = g->session.lease ? kv_channels_locked(g) : -EAGAIN;
	if (!rc)
		rc = kv_frames_locked(g, true);
	if (!rc)
		vas->kv = g;
	mutex_unlock(&vas->mirror_lock);
	if (!rc)
		rc = kv_no_aliases_locked(g);
	if (rc || READ_ONCE(g->invalid)) {
		mutex_lock(&vas->mirror_lock);
		vas->kv = NULL;
		mutex_unlock(&vas->mirror_lock);
		kv_drop_frames(g);
		kvfree(g);
		return rc ?: -ESTALE;
	}
	list_add_tail(&g->list, &kv_guards);
	kv_reserved_pages += pages;
	kv_guard_count++;
	*out = g;
	return 0;
}

static struct vgsp_kv_guard *kv_find_locked(struct nv_vgpu_device *vgpu, u64 lease)
{
	struct vgsp_kv_guard *g;

	list_for_each_entry(g, &kv_guards, list)
		if (g->vgpu == vgpu && g->session.lease == lease)
			return g;
	return NULL;
}

int vgsp_kv_execute(struct nv_vgpu_device *vgpu, u64 *lease, u32 pid,
		    const struct vgsp_okv_request *q, u32 pages,
		    struct vgsp_okv_receipt *r)
{
	struct vgsp_kv_guard *g;
	int rc = 0, next;

	if (!vgsp_exp_kv_isolation || !vgpu->is_gb10b || vgpu->is_wddm_guest ||
	    !gsp_phys_hw_is_gb10b() || !gsp_phys_verbatim_active() || !gsp_phys_verb_full_mirror)
		return -EOPNOTSUPP;
	mutex_lock(&verbatim_lock);
	if (q->op == VGSP_OKV_PREPARE) {
		rc = *lease ? -EBUSY : kv_prepare_locked(vgpu, pid, q, pages, &g);
		if (rc)
			goto out;
		*lease = g->session.lease;
	} else {
		g = kv_find_locked(vgpu, *lease);
		if (!g || !g->vas || g->pid != pid) {
			rc = -ESTALE;
			goto out;
		}
		next = vgsp_okv_next(&g->session, q);
		if (next < 0) {
			rc = next;
			goto fail;
		}
		if (next != VGSP_OKV_QUARANTINED) {
			mutex_lock(&g->vas->mirror_lock);
			rc = kv_channels_locked(g);
			if (!rc)
				rc = kv_frames_locked(g, false);
			if (!rc && next == VGSP_OKV_DRAINING) {
				g->session.state = VGSP_OKV_DRAINING;
				rc = kv_revoke_vas_locked(g);
			}
			mutex_unlock(&g->vas->mirror_lock);
			if (rc)
				goto fail;
			if (next == VGSP_OKV_DRAINING) {
				rc = kv_scrub_frames(g);
				if (rc)
					goto fail;
			}
		} else if (g->session.state != VGSP_OKV_QUARANTINED) {
			kv_quarantined_guards++;
		}
		g->session.state = next;
	}
	g->session.seq = q->seq;
	g->session.nonce = q->nonce;
	r->lease = g->session.lease;
	r->state = g->session.state;
	r->pages = g->count;
	r->compute = g->compute;
	r->copy = g->copy;
	r->submissions = g->submissions;
	goto out;
fail:
	if (g->session.state != VGSP_OKV_QUARANTINED)
		kv_quarantined_guards++;
	g->session.state = VGSP_OKV_QUARANTINED;
out:
	mutex_unlock(&verbatim_lock);
	return rc;
}

void vgsp_kv_abandon(struct nv_vgpu_device *vgpu, u64 lease)
{
	struct vgsp_kv_guard *g;

	mutex_lock(&verbatim_lock);
	g = kv_find_locked(vgpu, lease);
	if (g && g->session.state != VGSP_OKV_DRAINING &&
	    g->session.state != VGSP_OKV_QUARANTINED) {
		g->session.state = VGSP_OKV_QUARANTINED;
		kv_quarantined_guards++;
	}
	mutex_unlock(&verbatim_lock);
}

ssize_t vgsp_kv_evidence(char *buf)
{
	struct vgsp_kv_guard *g;
	ssize_t n;

	mutex_lock(&verbatim_lock);
	kv_reap_deferred_locked();
	n = sysfs_emit(buf,
		       "guards=%u reserved_pages=%u retired=%llu quarantined=%llu retired_pages=%llu scrubbed_pages=%llu tlb_invals=%llu dma_unmaps=%llu\n",
		       kv_guard_count, kv_reserved_pages, kv_retired_guards,
		       kv_quarantined_guards, kv_retired_pages, kv_scrubbed_pages,
		       kv_tlb_invals, kv_dma_unmaps);
	list_for_each_entry(g, &kv_guards, list) {
		const struct vgsp_okv_domain *d = &g->session.first.domain;

		n += sysfs_emit_at(buf, n, "lease=%llu transport=%u root_slot=%u tenant=%llu session=%llu namespace=%llu epoch=%llu generation=%llu rank=%u ranks=%u state=%u pages=%u compute=%u copy=%u submissions=%u\n",
				   g->session.lease, g->transport, g->root_slot, d->tenant_id, d->agent_session_id,
				   d->logical_namespace, d->epoch, d->generation, d->rank, d->ranks,
				   READ_ONCE(g->invalid) ? VGSP_OKV_QUARANTINED : g->session.state,
				   g->count, g->compute, g->copy, g->submissions);
	}
	mutex_unlock(&verbatim_lock);
	return n;
}

ssize_t vgsp_kv_retired(char *buf)
{
	unsigned int i;
	ssize_t n;

	mutex_lock(&verbatim_lock);
	kv_reap_deferred_locked();
	n = sysfs_emit(buf,
		       "retired=%llu quarantined=%llu retired_pages=%llu scrubbed_pages=%llu tlb_invals=%llu dma_unmaps=%llu\n",
		       kv_retired_guards, kv_quarantined_guards, kv_retired_pages,
		       kv_scrubbed_pages, kv_tlb_invals, kv_dma_unmaps);
	for (i = 0; i < kv_history_count; i++) {
		const struct vgsp_kv_retired *h = &kv_history[i];
		const struct vgsp_okv_domain *d = &h->domain;

		n += sysfs_emit_at(buf, n,
				   "lease=%llu transport=%u tenant=%llu session=%llu namespace=%llu epoch=%llu generation=%llu rank=%u ranks=%u pages=%u submissions=%u tlb_inval=%u dma_unmapped=%u scrubbed=%u cpu_clear=%u\n",
				   h->lease, h->transport, d->tenant_id, d->agent_session_id,
				   d->logical_namespace, d->epoch, d->generation, d->rank, d->ranks,
				   h->pages, h->submissions, h->gpu_tlb_inval, h->dma_unmapped,
				   h->scrubbed, h->cpu_clear);
	}
	mutex_unlock(&verbatim_lock);
	return n;
}

void vgsp_kv_shutdown(void)
{
	struct vgsp_kv_guard *g, *tmp;

	/* Only after all physical lanes and mdevs have gone away. This is a
	 * backend reset, never counted as a verified scrub or clean retirement.
	 */
	mutex_lock(&verbatim_lock);
	list_for_each_entry_safe(g, tmp, &kv_guards, list) {
		list_del(&g->list);
		kv_drop_frames(g);
		kvfree(g);
	}
	xa_destroy(&kv_frames);
	kv_reserved_pages = 0;
	kv_guard_count = 0;
	kv_history_count = 0;
	memset(kv_history, 0, sizeof(kv_history));
	kv_retired_guards = 0;
	kv_quarantined_guards = 0;
	kv_retired_pages = 0;
	kv_scrubbed_pages = 0;
	kv_tlb_invals = 0;
	kv_dma_unmaps = 0;
	mutex_unlock(&verbatim_lock);
}

#endif
