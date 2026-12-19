// SPDX-License-Identifier: GPL-2.0
/* Exercise the exact execution-plane policy with deterministic mirror fixtures.
 * This supplies RAM, lists and OS primitives only. No fake admission callback.
 * It cannot test kernel scheduling, VFIO, actual translations or invalidation.
 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include "../../kernel/vgsp_open_kv_core.h"

typedef __u64 u64;
typedef __u32 u32;
typedef __u16 u16;

#define PAGE_SIZE 4096
#define U32_MAX (~0u)
#define U64_MAX (~0ULL)
#define ARRAY_SIZE(x) (sizeof(x) / sizeof((x)[0]))
#define READ_ONCE(x) (x)
#define WRITE_ONCE(x, v) ((x) = (v))
#define le64_to_cpu(x) (x)
#define atomic_read(x) (*(x))
#define cond_resched() ((void)0)
#define dma_wmb() ((void)0)
#define wmb() ((void)0)
#define struct_size(g, member, n) (sizeof(*g) + sizeof((g)->member[0]) * (n))
#define kvzalloc(n, flags) calloc(1, n)
#define kvfree free
#define sysfs_emit(buf, ...) snprintf(buf, PAGE_SIZE, __VA_ARGS__)
#define sysfs_emit_at(buf, pos, ...) snprintf(buf + pos, PAGE_SIZE - pos, __VA_ARGS__)
#define GSP_PHYS_HW_CHILD_COMPUTE 16
#define GSP_VERBATIM_AP_SYS 1
#define VERBATIM_LANE_FREE 0
#define VERBATIM_LANE_READY 2

static int verbatim_lock;
static void mutex_lock(int *lock) { assert(!(*lock)++); }
static void mutex_unlock(int *lock) { assert(--(*lock) == 0); }
static u64 get_random_u64(void) { static u64 id; return ++id; }
static bool vgsp_exp_kv_isolation = true, gsp_phys_verb_full_mirror = true;
static bool gsp_phys_hw_is_gb10b(void) { return true; }
static bool gsp_phys_verbatim_active(void) { return true; }
static unsigned int hw_tlb_inval_calls, hw_dma_unmap_calls;
static int hw_tlb_inval_rc;
static int gsp_phys_hw_tlb_invalidate(u32 h_vas)
{
	assert(h_vas != 0);
	hw_tlb_inval_calls++;
	return hw_tlb_inval_rc;
}
struct nv_vgpu_device { bool is_gb10b, is_wddm_guest, host; };
static bool vgsp_is_host_client(struct nv_vgpu_device *v) { return v->host; }

struct list_head { struct list_head *next, *prev; };
#define LIST_HEAD(x) struct list_head x = { &(x), &(x) }
/* Both fixture lists have the link at offset zero. */
#define list_for_each_entry(x, h, field) \
	for (x = (void *)(h)->next; (void *)x != (h); x = (void *)x->field.next)
#define list_for_each_entry_safe(x, t, h, field) \
	for (x = (void *)(h)->next; (void *)x != (h) && (t = (void *)x->field.next); x = t)
static void list_add_tail(struct list_head *n, struct list_head *h)
{
	n->next = h; n->prev = h->prev; n->prev->next = n; h->prev = n;
}
static void list_del(struct list_head *n) { n->prev->next = n->next; n->next->prev = n->prev; }
static LIST_HEAD(verbatim_vas_list);

struct page { int refs, mapcount; unsigned char data[PAGE_SIZE]; };
static struct page memory[2048];
static void *kv_frames[ARRAY_SIZE(memory)];
#define PageReserved(pg) false
#define page_to_pfn(pg) ((pg) - memory)
#define get_page(pg) ((pg)->refs++)
#define put_page(pg) assert(--(pg)->refs >= 0)
#define xa_insert(x, i, g, flags) (kv_frames[i] ? -EBUSY : (kv_frames[i] = (g), 0))
#define xa_load(x, i) kv_frames[i]
#define xa_erase(x, i) (kv_frames[i] = NULL)
#define xa_destroy(x) ((void)0)

static bool kv_scrub_page(struct page *pg)
{
	unsigned int i;

	memset(pg->data, 0, PAGE_SIZE);
	for (i = 0; i < PAGE_SIZE; i++)
		if (pg->data[i])
			return false;
	return true;
}

static bool kv_page_cpu_clear(struct page *pg)
{
	return pg->refs == 1 && pg->mapcount == 0;
}

struct gsp_verbatim_win {
	bool live, installed, gb10b_huge, gb10b_batch_pinned;
	u32 pde_index, fast_shape;
	u64 pte_hash;
	struct page *pinned[512];
	u32 pinned_ap[512];
	u64 host_pte[512], guest_pte[512], pinned_pa[512], huge_pte, huge_dma, pinned_dma[512];
	struct { void *sgl; } huge_sgt;
	struct { void *va; } pt;
};
struct gsp_verbatim_vas {
	struct list_head list;
	struct vgsp_kv_guard *kv;
	struct nv_vgpu_device *vgpu;
	bool dead, guest_pdb_vidmem;
	u64 guest_pdb_pa;
	u32 h_client, h_vaspace, live_wins, lane_refs, nwins;
	int inflight_lanes, mirror_lock;
	struct { bool active; struct { u64 dma; } root; u32 h_vas, vas_slot; } hw_vas;
	struct gsp_verbatim_win win_ht[2];
};
struct gsp_verbatim_lane {
	u32 state, h_client, h_channel, process_id, h_vaspace, child_mask, pipe_cnt;
	bool inflight, burst_active, is_ce;
	u64 kv_lease;
	struct nv_vgpu_device *vgpu;
	struct gsp_verbatim_vas *vas;
	struct { bool is_ce, ready; u32 h_channel, h_vas; } hw;
};
static struct gsp_verbatim_lane verbatim_lanes[4];
#define hash_for_each(table, i, w, node) \
	for (i = 0; i < ARRAY_SIZE(table) && (w = &(table)[i]); i++)
static struct gsp_verbatim_win *verbatim_vas_find_win(struct gsp_verbatim_vas *v, u32 index)
{
	return index == 1 || index == 2 ? &v->win_ht[index - 1] : NULL;
}

static void verbatim_page_own_del(struct nv_vgpu_device *vgpu, u64 pa, u32 ap)
{
	(void)vgpu; (void)pa; (void)ap;
}

static void verbatim_gb10b_unmap_and_unpin(struct nv_vgpu_device *vgpu, u64 pa,
					   u64 dma, struct page *pg)
{
	(void)vgpu; (void)pa; (void)dma; (void)pg;
	hw_dma_unmap_calls++;
}

static u32 verbatim_gb10b_demote_huge_win_locked(struct gsp_verbatim_vas *vas,
						 struct gsp_verbatim_win *w,
						 bool use_sparse)
{
	unsigned int j;

	(void)use_sparse;
	assert(gsp_phys_hw_tlb_invalidate(vas->hw_vas.h_vas) == 0);
	w->installed = false;
	w->gb10b_huge = false;
	w->huge_sgt.sgl = NULL;
	w->huge_pte = 0;
	for (j = 0; j < 512; j++) {
		w->pinned[j] = NULL;
		w->pinned_dma[j] = 0;
		w->host_pte[j] = 0;
		w->guest_pte[j] = 0;
	}
	hw_dma_unmap_calls += 512;
	return 512;
}

static u32 verbatim_gb10b_unmap_4k_batch_pinned(struct nv_vgpu_device *vgpu,
						struct gsp_verbatim_win *w,
						u64 start, u64 end)
{
	unsigned int j;

	(void)vgpu; (void)start; (void)end;
	w->gb10b_batch_pinned = false;
	for (j = 0; j < 512; j++) {
		w->pinned[j] = NULL;
		w->pinned_dma[j] = 0;
		w->host_pte[j] = 0;
		w->guest_pte[j] = 0;
	}
	hw_dma_unmap_calls += 512;
	return 512;
}

#include "../../kernel/vgsp_kv_verbatim.h"

static struct nv_vgpu_device dev[2];
static struct gsp_verbatim_vas roots[2];

static void remap_windows(unsigned int id)
{
	struct gsp_verbatim_vas *v = &roots[id];
	unsigned int i, j;

	v->live_wins = 2;
	v->nwins = 2;
	v->lane_refs = 0;
	for (i = 0; i < 2; i++) {
		struct gsp_verbatim_win *w = &v->win_ht[i];

		w->live = w->installed = true;
		w->pde_index = i + 1;
		w->gb10b_huge = i == 0;
		w->gb10b_batch_pinned = false;
		w->huge_sgt.sgl = w;
		w->huge_dma = (1 + i) << 21;
		w->huge_pte = w->huge_dma | 5;
		w->pt.va = w->host_pte;
		for (j = 0; j < 512; j++) {
			w->pinned[j] = &memory[id * 1024 + i * 512 + j];
			w->pinned_ap[j] = GSP_VERBATIM_AP_SYS;
			w->pinned_pa[j] = w->pinned_dma[j] = w->huge_dma + (j << 12);
			w->host_pte[j] = w->guest_pte[j] = w->pinned_dma[j] | 5;
		}
	}
}

static void setup(unsigned int id)
{
	struct gsp_verbatim_vas *v = &roots[id];
	unsigned int i;

	dev[id].is_gb10b = true;
	dev[id].host = !id;
	list_add_tail(&v->list, &verbatim_vas_list);
	v->vgpu = &dev[id];
	v->guest_pdb_pa = 0x1000; /* same numbers are legal across devices */
	v->h_client = 1;
	v->h_vaspace = 2;
	v->hw_vas.active = true;
	v->hw_vas.root.dma = 4096 * (id + 1);
	v->hw_vas.h_vas = id + 10;
	v->hw_vas.vas_slot = id;
	for (i = 0; i < 2; i++) {
		struct gsp_verbatim_lane *l = &verbatim_lanes[2 * id + i];

		l->state = VERBATIM_LANE_READY;
		l->is_ce = l->hw.is_ce = i != 0;
		l->child_mask = GSP_PHYS_HW_CHILD_COMPUTE;
		l->h_client = v->h_client;
		l->h_vaspace = v->h_vaspace;
		l->h_channel = i + 1;
		l->process_id = 123;
		l->vas = v;
		l->vgpu = v->vgpu;
		l->hw.h_channel = 4 * id + i + 1;
		l->hw.h_vas = v->hw_vas.h_vas;
		l->hw.ready = true;
	}
	remap_windows(id);
}

static int run_gen(unsigned int id, u64 *lease, u16 op, u32 seq, u64 tenant, u64 gen)
{
	struct vgsp_okv_receipt r = {0};
	struct vgsp_okv_request q = {
		.magic = VGSP_OKV_MAGIC, .op = op, .seq = seq, .used = 72, .lease = *lease,
		.nonce = seq + 9 + gen * 100,
		.rank_mask = op == VGSP_OKV_COMMIT || op == VGSP_OKV_STOP,
		.domain = { VGSP_OKV_DOMAIN, 68, 123, tenant, 4, 5, 6, gen, 0, 1, 0 },
		.span = {{ 1 << 21, 1 << 22 }},
	};
	__u32 pages;
	int rc;

	q.crc32 = vgsp_okv_crc(&q);
	assert(vgsp_okv_validate(&q, &pages) == 0);
	rc = vgsp_kv_execute(&dev[id], lease, 123, &q, pages, &r);
	if (!rc)
		assert(r.compute == 1 && r.copy == 1 && r.lease == *lease && r.pages == 1024);
	return rc;
}

static int run(unsigned int id, u64 *lease, u16 op, u32 seq)
{
	return run_gen(id, lease, op, seq, 1 + id, 7);
}

int main(void)
{
	struct gsp_verbatim_win *w = &roots[1].win_ht[0];
	u64 a = 0, b = 0, c = 0;
	unsigned int i;
	char buf[PAGE_SIZE];

	setup(0);
	setup(1);
	verbatim_lanes[1].process_id++;
	assert(run(0, &a, VGSP_OKV_PREPARE, 1) < 0);
	verbatim_lanes[1].process_id--;
	roots[0].hw_vas.root.dma = roots[1].hw_vas.root.dma;
	assert(run(0, &a, VGSP_OKV_PREPARE, 1) == -EEXIST);
	roots[0].hw_vas.root.dma = 4096;
	w->pinned[511] = &memory[511]; /* alias at the last page of a huge leaf */
	assert(run(0, &a, VGSP_OKV_PREPARE, 1) == -EEXIST);
	w->pinned[511] = &memory[1535];
	roots[0].win_ht[1].pinned[511] = NULL;
	assert(run(0, &a, VGSP_OKV_PREPARE, 1) == -ENXIO);
	for (i = 0; i < ARRAY_SIZE(memory); i++)
		assert(memory[i].refs == 0 && !kv_frames[i]);
	roots[0].win_ht[1].pinned[511] = &memory[1023];

	/* Seed non-zero tenant KV markers before PREPARE/COMMIT. */
	for (i = 0; i < 1024; i++)
		memset(memory[i].data, 0xA5, PAGE_SIZE);
	assert(!run(0, &a, VGSP_OKV_PREPARE, 1));
	assert(!run(0, &a, VGSP_OKV_COMMIT, 2));
	assert(!run(1, &b, VGSP_OKV_PREPARE, 1));
	assert(!run(1, &b, VGSP_OKV_COMMIT, 2));
	for (i = 0; i < 4; i++)
		assert(kv_allow_submit(&verbatim_lanes[i]));
	assert(!run(0, &a, VGSP_OKV_AUDIT, 3));

	/* Simulate a live host CPU VMA alias during STOP + VAS teardown. */
	memory[0].mapcount = 1;
	memory[0].refs++;
	assert(!run(0, &a, VGSP_OKV_STOP, 4));
	assert(hw_tlb_inval_calls >= 3 && hw_dma_unmap_calls >= 1024);
	/* Every protected byte must be scrubbed to zero synchronously at STOP. */
	for (i = 0; i < 1024; i++)
		assert(memory[i].data[0] == 0 && memory[i].data[PAGE_SIZE - 1] == 0);
	/* Normal post-STOP unmap during worker exit must not falsely quarantine. */
	kv_pre_destroy_locked(&roots[0]);
	kv_detach_locked(&roots[0]);
	/* Host CPU alias still mapped -> guard remains draining, frames held. */
	assert(kv_frames[0] != NULL && kv_retired_guards == 0);
	/* CPU alias writes a residual byte before VMA teardown; deferred reaper
	 * must re-scrub and retire once refs==1 && mapcount==0.
	 */
	memory[0].data[7] = 0x5A;
	memory[0].mapcount = 0;
	memory[0].refs--;
	vgsp_kv_reap_deferred();
	assert(memory[0].data[7] == 0 && memory[0].refs == 0 && !kv_frames[0]);
	assert(kv_retired_guards == 1 && kv_retired_pages == 1024);

	/* Stale generation must remain rejected even after clean retirement. */
	remap_windows(0);
	verbatim_lanes[0].kv_lease = 0;
	verbatim_lanes[1].kv_lease = 0;
	assert(run_gen(0, &c, VGSP_OKV_PREPARE, 1, 1, 7) == -ESTALE);
	/* Clean reuse of the exact same physical pages with generation+1 succeeds. */
	assert(!run_gen(0, &c, VGSP_OKV_PREPARE, 1, 1, 8));
	assert(!run_gen(0, &c, VGSP_OKV_COMMIT, 2, 1, 8));
	assert(!run_gen(0, &c, VGSP_OKV_STOP, 3, 1, 8));
	/* Attempting a GPU submission after STOP must fail AND quarantine. */
	assert(!kv_allow_submit(&verbatim_lanes[0]));
	kv_pre_destroy_locked(&roots[0]);
	kv_detach_locked(&roots[0]);
	assert(kv_retired_guards == 1 && kv_quarantined_guards == 1);
	assert(memory[0].refs == 1 && kv_frames[0] != NULL);

	/* Sibling guest domain (id=1) continues unaffected; tampering quarantines it. */
	assert(kv_allow_submit(&verbatim_lanes[2]));
	kv_dma_unmap_locked(&roots[1], w, w->pinned_pa[511], w->pinned_pa[511] + PAGE_SIZE);
	assert(!kv_allow_submit(&verbatim_lanes[3]));
	assert(run(1, &b, VGSP_OKV_AUDIT, 3) < 0);
	kv_lane_lost(&verbatim_lanes[2]);
	kv_changed_locked(&roots[1], w, NULL);
	kv_pre_destroy_locked(&roots[1]);
	kv_detach_locked(&roots[1]);
	assert(kv_quarantined_guards == 2 && kv_reserved_pages == 2048);
	assert(memory[1024].refs == 1 && kv_frames[1024] != NULL);
	assert(vgsp_kv_evidence(buf) > 0 && vgsp_kv_retired(buf) > 0);

	vgsp_kv_shutdown();
	for (i = 0; i < ARRAY_SIZE(memory); i++)
		assert(memory[i].refs == 0 && !kv_frames[i]);
	puts("PASS: execution guard, GPU-TLB/DMA/CPU revocation, verified scrub, clean reuse and quarantine");
	return 0;
}
