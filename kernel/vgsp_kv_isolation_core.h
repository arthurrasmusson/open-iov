/* SPDX-License-Identifier: BSD-3-Clause OR GPL-2.0 */
/*
 * vgsp_kv_isolation_core.h - Portable core state machine for vGSP per-tenant
 * KV cache protection (Design A / M6 research).
 *
 * Compiled identically into both vgsp.ko (kernel/vgsp_kv_isolation.c) and the
 * host-side unit regression suite (userspace/tests/test_vgsp_kv_isolation.c)
 * so policy invariants, PTE decoders, CRC32 verification, lifecycle transitions,
 * and quarantine logic stay byte-for-byte synchronized.
 */

#ifndef _VGSP_KV_ISOLATION_CORE_H_
#define _VGSP_KV_ISOLATION_CORE_H_

#include "include/vgsp_kv_isolation_abi.h"

#ifdef __KERNEL__
#include <linux/string.h>
#include <linux/types.h>
#else
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#endif

#define VGSP_KV_MAX_BINDINGS	64u
#define VGSP_KV_MAX_RANGES	256u
#define VGSP_KV_MAX_PAGES	4096u
#define VGSP_KV_MAX_CHANNELS	256u
#define VGSP_KV_PAGE_SIZE	4096ULL
#define VGSP_KV_PAGE_MASK	(~(VGSP_KV_PAGE_SIZE - 1ULL))

struct vgsp_kv_binding {
	bool used;
	vgsp_kv_u64 mdev_key;		/* opaque per-mdev key (pointer or ID) */
	vgsp_kv_u32 h_client;
	vgsp_kv_u32 h_vaspace;
	vgsp_kv_u64 pdb_pa;		/* guest page directory root PA */
	vgsp_kv_u64 tenant_id;
	vgsp_kv_u64 worker_id;
	vgsp_kv_u64 generation;
	vgsp_kv_u64 last_seq;
	vgsp_kv_u32 state;		/* VGSP_KV_STATE_* */
	vgsp_kv_u32 ranks_expected;
	vgsp_kv_u32 ranks_drained;
	vgsp_kv_u64 rank_mask;
	bool inval_acked;
	bool bar1_aliases_zapped;
	bool scrubbed;
};

struct vgsp_kv_range {
	bool used;
	vgsp_kv_u64 mdev_key;
	vgsp_kv_u32 h_client;
	vgsp_kv_u32 h_vaspace;
	vgsp_kv_u32 access;
	vgsp_kv_u32 flags;
	vgsp_kv_u32 state;
	vgsp_kv_u64 tenant_id;
	vgsp_kv_u64 worker_id;
	vgsp_kv_u64 generation;
	vgsp_kv_u64 gpu_va;
	vgsp_kv_u64 size;
	vgsp_kv_u64 tag_cookie;
};

struct vgsp_kv_page_owner {
	bool used;
	vgsp_kv_u64 mdev_key;
	vgsp_kv_u32 aperture;
	vgsp_kv_u32 state;		/* ACTIVE / DRAINING / QUARANTINED */
	vgsp_kv_u64 pa_page;		/* 4 KiB-aligned physical/FB page */
	vgsp_kv_u64 tenant_id;
	vgsp_kv_u64 worker_id;
	vgsp_kv_u64 generation;
	vgsp_kv_u64 pdb_pa;
};

struct vgsp_kv_channel_bind {
	bool used;
	vgsp_kv_u64 mdev_key;
	vgsp_kv_u32 h_client;
	vgsp_kv_u32 h_channel;
	vgsp_kv_u32 h_vaspace;
	vgsp_kv_u32 reserved;
	vgsp_kv_u64 tenant_id;
	vgsp_kv_u64 worker_id;
	vgsp_kv_u64 generation;
	vgsp_kv_u64 pdb_pa;
};

struct vgsp_kv_iso_ctx {
	struct vgsp_kv_binding bindings[VGSP_KV_MAX_BINDINGS];
	struct vgsp_kv_range ranges[VGSP_KV_MAX_RANGES];
	struct vgsp_kv_page_owner pages[VGSP_KV_MAX_PAGES];
	struct vgsp_kv_channel_bind channels[VGSP_KV_MAX_CHANNELS];
	struct vgsp_kv_iso_stats stats;
};

/* Standard IEEE 802.3 CRC32 (reflected poly 0xedb88320). */
static inline vgsp_kv_u32 vgsp_kv_crc32_ieee(const void *data, size_t len)
{
	const unsigned char *p = (const unsigned char *)data;
	vgsp_kv_u32 crc = 0xffffffffu;
	size_t i;

	for (i = 0; i < len; i++) {
		unsigned int b;

		crc ^= (vgsp_kv_u32)p[i];
		for (b = 0; b < 8u; b++)
			crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1u)));
	}
	return ~crc;
}

static inline vgsp_kv_u32
vgsp_kv_mailbox_record_crc(const struct vgsp_kv_mailbox_record *rec)
{
	struct vgsp_kv_mailbox_record tmp = *rec;

	tmp.crc32 = 0u;
	return vgsp_kv_crc32_ieee(&tmp, sizeof(tmp));
}

static inline vgsp_kv_u32
vgsp_kv_mailbox_header_crc(const struct vgsp_kv_mailbox_header *hdr)
{
	struct vgsp_kv_mailbox_header tmp = *hdr;

	tmp.crc32 = 0u;
	return vgsp_kv_crc32_ieee(&tmp, sizeof(tmp));
}

/*
 * Architecture-aware GMMU leaf PTE decoder.
 *
 * Trap guarded explicitly: Turing/Ampere VER2 bit 6 is READ_ONLY; Blackwell
 * GB10/GB202 VER3 encodes Page Control Field (PCF) in bits [7:3]. Never read
 * bit 6 as a portable read-only policy across generations.
 */
static inline int vgsp_kv_decode_pte(vgsp_kv_u64 raw_pte, vgsp_kv_u32 fmt,
				     struct vgsp_kv_pte_decoded *out)
{
	if (!out)
		return VGSP_KV_ERR_INVAL;
	memset(out, 0, sizeof(*out));
	out->fmt = fmt;
	out->valid = (vgsp_kv_u32)(raw_pte & 1ULL);
	out->aperture = (vgsp_kv_u32)((raw_pte >> 1) & 3ULL);
	out->ro_enforced_proven = 0u; /* M7 hardware RO enforcement unproven */

	if (fmt == VGSP_KV_GMMU_FMT_VER2) {
		out->ver2_volatile = (vgsp_kv_u32)((raw_pte >> 3) & 1ULL);
		out->ver2_encrypted = (vgsp_kv_u32)((raw_pte >> 4) & 1ULL);
		out->ver2_privilege = (vgsp_kv_u32)((raw_pte >> 5) & 1ULL);
		out->ver2_read_only = (vgsp_kv_u32)((raw_pte >> 6) & 1ULL);
		out->ver2_atomic_disable = (vgsp_kv_u32)((raw_pte >> 7) & 1ULL);
		out->kind = (vgsp_kv_u32)((raw_pte >> 56) & 0xffULL);
		if (out->aperture == VGSP_KV_AP_VIDMEM)
			out->phys_addr = ((raw_pte >> 8) & 0x01ffffffULL) << 12;
		else
			out->phys_addr = ((raw_pte >> 8) & 0x3fffffffffffULL) << 12;
		return VGSP_KV_OK;
	}
	if (fmt == VGSP_KV_GMMU_FMT_VER3) {
		out->ver3_pcf = (vgsp_kv_u32)((raw_pte >> 3) & 0x1fULL);
		out->kind = (vgsp_kv_u32)((raw_pte >> 8) & 0x0fULL);
		out->phys_addr = raw_pte & (out->aperture == VGSP_KV_AP_VIDMEM ?
			0x000000fffffff000ULL : 0x000ffffffffff000ULL);
		return VGSP_KV_OK;
	}
	return VGSP_KV_ERR_INVAL;
}

static inline void vgsp_kv_ctx_init(struct vgsp_kv_iso_ctx *ctx)
{
	if (!ctx)
		return;
	memset(ctx, 0, sizeof(*ctx));
}

static inline void vgsp_kv_recompute_distinct_roots(struct vgsp_kv_iso_ctx *ctx)
{
	vgsp_kv_u32 i, j;
	vgsp_kv_u64 roots = 0;

	for (i = 0; i < VGSP_KV_MAX_BINDINGS; i++) {
		bool dup = false;

		if (!ctx->bindings[i].used || !ctx->bindings[i].pdb_pa)
			continue;
		for (j = 0; j < i; j++) {
			if (!ctx->bindings[j].used || !ctx->bindings[j].pdb_pa)
				continue;
			if (ctx->bindings[j].mdev_key == ctx->bindings[i].mdev_key &&
			    ctx->bindings[j].pdb_pa == ctx->bindings[i].pdb_pa) {
				dup = true;
				break;
			}
		}
		if (!dup)
			roots++;
	}
	ctx->stats.distinct_pdb_roots = roots;
}

static inline struct vgsp_kv_binding *
vgsp_kv_find_binding(struct vgsp_kv_iso_ctx *ctx, vgsp_kv_u64 mdev_key,
		     vgsp_kv_u32 h_client, vgsp_kv_u32 h_vaspace)
{
	vgsp_kv_u32 i;

	for (i = 0; i < VGSP_KV_MAX_BINDINGS; i++) {
		struct vgsp_kv_binding *b = &ctx->bindings[i];

		if (!b->used || b->mdev_key != mdev_key)
			continue;
		if (b->h_client == h_client && b->h_vaspace == h_vaspace)
			return b;
	}
	return NULL;
}

static inline struct vgsp_kv_binding *
vgsp_kv_find_binding_by_tenant(struct vgsp_kv_iso_ctx *ctx,
			       vgsp_kv_u64 mdev_key, vgsp_kv_u64 tenant_id,
			       vgsp_kv_u64 worker_id)
{
	vgsp_kv_u32 i;

	for (i = 0; i < VGSP_KV_MAX_BINDINGS; i++) {
		struct vgsp_kv_binding *b = &ctx->bindings[i];

		if (!b->used || b->mdev_key != mdev_key)
			continue;
		if (b->tenant_id == tenant_id && b->worker_id == worker_id)
			return b;
	}
	return NULL;
}

/*
 * Bind (mdev, h_client, h_vaspace, pdb_pa) -> (tenant_id, worker_id, generation).
 *
 * Fail-closed invariants:
 *   1. tenant_id == 0, generation == 0, or pdb_pa == 0 -> rejected.
 *   2. "Two worker IDs, one root" check: if another tenant on the same mdev
 *      already owns pdb_pa -> rejected (VGSP_KV_ERR_ROOT_COLLISION).
 *   3. Stale generation regression -> rejected (VGSP_KV_ERR_STALE_GEN).
 */
static inline int
vgsp_kv_bind_vas(struct vgsp_kv_iso_ctx *ctx, vgsp_kv_u64 mdev_key,
		 vgsp_kv_u32 h_client, vgsp_kv_u32 h_vaspace, vgsp_kv_u64 pdb_pa,
		 vgsp_kv_u64 tenant_id, vgsp_kv_u64 worker_id,
		 vgsp_kv_u64 generation, vgsp_kv_u32 ranks_expected)
{
	struct vgsp_kv_binding *existing;
	vgsp_kv_u32 i;

	if (!ctx || !mdev_key || !h_client || !h_vaspace || !tenant_id ||
	    !worker_id || !generation || !pdb_pa || !ranks_expected || ranks_expected > 64u)
		return VGSP_KV_ERR_INVAL;

	/* Reject two distinct tenants sharing one page-directory root. */
	for (i = 0; i < VGSP_KV_MAX_BINDINGS; i++) {
		struct vgsp_kv_binding *b = &ctx->bindings[i];

		if (!b->used || b->mdev_key != mdev_key)
			continue;
		if (b->pdb_pa == pdb_pa &&
		    (b->h_client != h_client || b->h_vaspace != h_vaspace)) {
			ctx->stats.root_collision_rejects++;
			return VGSP_KV_ERR_ROOT_COLLISION;
		}
	}

	existing = vgsp_kv_find_binding(ctx, mdev_key, h_client, h_vaspace);
	if (existing) {
		if (existing->state == VGSP_KV_STATE_QUARANTINED) {
			ctx->stats.quarantine_rejects++;
			return VGSP_KV_ERR_QUARANTINED;
		}
		if (existing->tenant_id != tenant_id || existing->pdb_pa != pdb_pa) {
			ctx->stats.root_collision_rejects++;
			return VGSP_KV_ERR_ROOT_COLLISION;
		}
		if (existing->state != VGSP_KV_STATE_ACTIVE ||
		    generation != existing->generation || worker_id != existing->worker_id ||
		    ranks_expected != existing->ranks_expected) {
			ctx->stats.stale_gen_rejects++;
			return VGSP_KV_ERR_STALE_GEN;
		}
		/* A duplicate observation must never restart a draining binding. */
		return VGSP_KV_OK;
	}

	for (i = 0; i < VGSP_KV_MAX_BINDINGS; i++) {
		if (!ctx->bindings[i].used) {
			struct vgsp_kv_binding *b = &ctx->bindings[i];

			memset(b, 0, sizeof(*b));
			b->used = true;
			b->mdev_key = mdev_key;
			b->h_client = h_client;
			b->h_vaspace = h_vaspace;
			b->pdb_pa = pdb_pa;
			b->tenant_id = tenant_id;
			b->worker_id = worker_id;
			b->generation = generation;
			b->state = VGSP_KV_STATE_ACTIVE;
			b->ranks_expected = ranks_expected ? ranks_expected : 1u;
			ctx->stats.active_bindings++;
			vgsp_kv_recompute_distinct_roots(ctx);
			return VGSP_KV_OK;
		}
	}
	return VGSP_KV_ERR_CAPACITY;
}

/* Bind a guest compute/copy channel to a declared tenant VAS. */
static inline int
vgsp_kv_bind_channel(struct vgsp_kv_iso_ctx *ctx, vgsp_kv_u64 mdev_key,
		     vgsp_kv_u32 h_client, vgsp_kv_u32 h_channel,
		     vgsp_kv_u32 h_vaspace, vgsp_kv_u64 tenant_id,
		     vgsp_kv_u64 worker_id, vgsp_kv_u64 generation)
{
	struct vgsp_kv_binding *b;
	vgsp_kv_u32 i;

	if (!ctx || !mdev_key || !h_channel || !tenant_id || !generation)
		return VGSP_KV_ERR_INVAL;

	b = vgsp_kv_find_binding(ctx, mdev_key, h_client, h_vaspace);
	if (!b || b->tenant_id != tenant_id || b->worker_id != worker_id) {
		ctx->stats.undeclared_rejects++;
		return VGSP_KV_ERR_UNDECLARED;
	}
	if (b->state == VGSP_KV_STATE_QUARANTINED) {
		ctx->stats.quarantine_rejects++;
		return VGSP_KV_ERR_QUARANTINED;
	}
	if (b->state != VGSP_KV_STATE_ACTIVE || b->generation != generation) {
		ctx->stats.stale_gen_rejects++;
		return VGSP_KV_ERR_STALE_GEN;
	}

	for (i = 0; i < VGSP_KV_MAX_CHANNELS; i++) {
		struct vgsp_kv_channel_bind *c = &ctx->channels[i];

		if (c->used && c->mdev_key == mdev_key &&
		    c->h_client == h_client && c->h_channel == h_channel) {
			if (c->tenant_id != tenant_id || c->worker_id != worker_id ||
			    c->h_vaspace != h_vaspace || c->generation != generation) {
				ctx->stats.root_collision_rejects++;
				return VGSP_KV_ERR_ROOT_COLLISION;
			}
			return VGSP_KV_OK;
		}
	}
	for (i = 0; i < VGSP_KV_MAX_CHANNELS; i++) {
		if (!ctx->channels[i].used) {
			struct vgsp_kv_channel_bind *c = &ctx->channels[i];

			memset(c, 0, sizeof(*c));
			c->used = true;
			c->mdev_key = mdev_key;
			c->h_client = h_client;
			c->h_channel = h_channel;
			c->h_vaspace = h_vaspace;
			c->tenant_id = tenant_id;
			c->worker_id = worker_id;
			c->generation = generation;
			c->pdb_pa = b->pdb_pa;
			return VGSP_KV_OK;
		}
	}
	return VGSP_KV_ERR_CAPACITY;
}

/*
 * Check whether a channel kick/dispatch is authorized.
 * Missing owner, stale generation, non-ACTIVE state, or PDB mismatch blocks dispatch.
 */
static inline int
vgsp_kv_check_dispatch(struct vgsp_kv_iso_ctx *ctx, vgsp_kv_u64 mdev_key,
		       vgsp_kv_u32 h_client, vgsp_kv_u32 h_channel,
		       vgsp_kv_u32 h_vaspace, vgsp_kv_u64 pdb_pa,
		       vgsp_kv_u64 expected_generation)
{
	struct vgsp_kv_binding *b;
	struct vgsp_kv_channel_bind *c = NULL;
	vgsp_kv_u32 i;

	if (!ctx || !mdev_key)
		return VGSP_KV_ERR_INVAL;

	for (i = 0; i < VGSP_KV_MAX_CHANNELS; i++) {
		if (ctx->channels[i].used &&
		    ctx->channels[i].mdev_key == mdev_key &&
		    ctx->channels[i].h_client == h_client &&
		    ctx->channels[i].h_channel == h_channel) {
			c = &ctx->channels[i];
			break;
		}
	}
	if (!c) {
		ctx->stats.undeclared_rejects++;
		return VGSP_KV_ERR_UNDECLARED;
	}

	b = vgsp_kv_find_binding(ctx, mdev_key, h_client, h_vaspace);
	if (!b || b->tenant_id != c->tenant_id || b->worker_id != c->worker_id ||
	    c->h_vaspace != h_vaspace) {
		ctx->stats.undeclared_rejects++;
		return VGSP_KV_ERR_UNDECLARED;
	}
	if (b->state == VGSP_KV_STATE_QUARANTINED) {
		ctx->stats.quarantine_rejects++;
		return VGSP_KV_ERR_QUARANTINED;
	}
	if (b->state != VGSP_KV_STATE_ACTIVE ||
	    b->generation != c->generation ||
	    (expected_generation && b->generation != expected_generation)) {
		ctx->stats.stale_gen_rejects++;
		return VGSP_KV_ERR_STALE_GEN;
	}
	if (!pdb_pa || b->pdb_pa != pdb_pa || c->pdb_pa != pdb_pa) {
		ctx->stats.root_collision_rejects++;
		return VGSP_KV_ERR_ROOT_COLLISION;
	}

	ctx->stats.dispatch_checks_ok++;
	return VGSP_KV_OK;
}

/*
 * Check and record physical-page ownership when mirroring a guest leaf PTE.
 * Enforces owner-exclusive physical pages across tenants on the same mdev.
 */
static inline int
vgsp_kv_check_and_claim_page(struct vgsp_kv_iso_ctx *ctx, vgsp_kv_u64 mdev_key,
			     vgsp_kv_u32 h_client, vgsp_kv_u32 h_vaspace,
			     vgsp_kv_u64 pdb_pa, vgsp_kv_u64 gpu_va,
			     vgsp_kv_u64 raw_pte, vgsp_kv_u32 gmmu_fmt)
{
	struct vgsp_kv_binding *b;
	struct vgsp_kv_pte_decoded dec;
	vgsp_kv_u64 pa_page;
	vgsp_kv_u32 i;
	int rc;

	if (!ctx || !mdev_key || (gpu_va & (VGSP_KV_PAGE_SIZE - 1)))
		return VGSP_KV_ERR_INVAL;

	rc = vgsp_kv_decode_pte(raw_pte, gmmu_fmt, &dec);
	if (rc != VGSP_KV_OK || !dec.valid)
		return VGSP_KV_ERR_INVAL;
	if (dec.aperture == VGSP_KV_AP_PEER)
		return VGSP_KV_ERR_CROSS_TENANT_PA;
	if (dec.aperture == VGSP_KV_AP_SYS_NCOH)
		dec.aperture = VGSP_KV_AP_SYS_COH;

	b = vgsp_kv_find_binding(ctx, mdev_key, h_client, h_vaspace);
	if (!b) {
		ctx->stats.undeclared_rejects++;
		return VGSP_KV_ERR_UNDECLARED;
	}
	if (b->state == VGSP_KV_STATE_QUARANTINED) {
		ctx->stats.quarantine_rejects++;
		return VGSP_KV_ERR_QUARANTINED;
	}
	if (b->state != VGSP_KV_STATE_ACTIVE) {
		ctx->stats.stale_gen_rejects++;
		return VGSP_KV_ERR_STALE_GEN;
	}
	if (b->pdb_pa != pdb_pa) {
		ctx->stats.root_collision_rejects++;
		return VGSP_KV_ERR_ROOT_COLLISION;
	}

	pa_page = dec.phys_addr & VGSP_KV_PAGE_MASK;
	for (i = 0; i < VGSP_KV_MAX_PAGES; i++) {
		struct vgsp_kv_page_owner *p = &ctx->pages[i];

		if (!p->used || p->mdev_key != mdev_key ||
		    p->aperture != dec.aperture || p->pa_page != pa_page)
			continue;
		if (p->state == VGSP_KV_STATE_QUARANTINED) {
			ctx->stats.quarantine_rejects++;
			return VGSP_KV_ERR_QUARANTINED;
		}
		if (p->tenant_id != b->tenant_id || p->worker_id != b->worker_id ||
		    p->pdb_pa != b->pdb_pa) {
			ctx->stats.cross_tenant_pa_rejects++;
			return VGSP_KV_ERR_CROSS_TENANT_PA;
		}
		if (p->generation != b->generation) {
			ctx->stats.stale_gen_rejects++;
			return VGSP_KV_ERR_STALE_GEN;
		}
		ctx->stats.pte_checks_ok++;
		return VGSP_KV_OK;
	}

	for (i = 0; i < VGSP_KV_MAX_PAGES; i++) {
		if (!ctx->pages[i].used) {
			struct vgsp_kv_page_owner *p = &ctx->pages[i];

			memset(p, 0, sizeof(*p));
			p->used = true;
			p->mdev_key = mdev_key;
			p->aperture = dec.aperture;
			p->state = VGSP_KV_STATE_ACTIVE;
			p->pa_page = pa_page;
			p->tenant_id = b->tenant_id;
			p->worker_id = b->worker_id;
			p->generation = b->generation;
			p->pdb_pa = b->pdb_pa;
			ctx->stats.owned_pages++;
			ctx->stats.pte_checks_ok++;
			return VGSP_KV_OK;
		}
	}
	return VGSP_KV_ERR_CAPACITY;
}

/* An unmap alone is not a retirement acknowledgement. */
static inline int vgsp_kv_retire_begin(struct vgsp_kv_iso_ctx *ctx,
	vgsp_kv_u64 mdev_key, vgsp_kv_u32 h_client, vgsp_kv_u32 h_vaspace);

/*
 * Process a Design A NV_VGPU_TAG_MAILBOX_RECORD.
 * Validates magic, ABI version, IEEE CRC32, and strictly monotonic seq.
 * Cross-tenant sharing (VGSP_KV_REC_SHARE) is rejected until M7 proves RO.
 */
static inline int
vgsp_kv_ingest_mailbox_record(struct vgsp_kv_iso_ctx *ctx, vgsp_kv_u64 mdev_key,
			      vgsp_kv_u32 h_client, vgsp_kv_u32 h_vaspace,
			      vgsp_kv_u64 pdb_pa,
			      const struct vgsp_kv_mailbox_record *rec)
{
	struct vgsp_kv_binding *b;
	vgsp_kv_u32 calc_crc;
	vgsp_kv_u32 i;
	int rc;

	if (!ctx || !mdev_key || !rec)
		return VGSP_KV_ERR_INVAL;
	if (rec->magic != VGSP_KV_MAILBOX_REC_MAGIC ||
	    rec->abi_version != VGSP_KV_ABI_VERSION)
		return VGSP_KV_ERR_INVAL;

	calc_crc = vgsp_kv_mailbox_record_crc(rec);
	if (calc_crc != rec->crc32) {
		ctx->stats.mailbox_crc_errors++;
		return VGSP_KV_ERR_BAD_CRC;
	}
	if (!rec->seq || !rec->tenant_id || !rec->worker_id || !rec->generation)
		return VGSP_KV_ERR_INVAL;

	if (rec->record_type == VGSP_KV_REC_SHARE ||
	    (rec->flags & VGSP_KV_FLAG_SHARED)) {
		ctx->stats.share_rejects++;
		return VGSP_KV_ERR_SHARE_DISABLED;
	}

	b = vgsp_kv_find_binding(ctx, mdev_key, h_client, h_vaspace);
	if (b && rec->seq <= b->last_seq) {
		ctx->stats.mailbox_seq_errors++;
		return VGSP_KV_ERR_BAD_SEQ;
	}
	if (rec->record_type != VGSP_KV_REC_BIND) {
		if (!b || b->pdb_pa != pdb_pa || b->tenant_id != rec->tenant_id ||
		    b->worker_id != rec->worker_id) {
			ctx->stats.undeclared_rejects++;
			return VGSP_KV_ERR_UNDECLARED;
		}
		if (b->state == VGSP_KV_STATE_QUARANTINED)
			return VGSP_KV_ERR_QUARANTINED;
		if (b->generation != rec->generation) {
			ctx->stats.stale_gen_rejects++;
			return VGSP_KV_ERR_STALE_GEN;
		}
	}

	switch (rec->record_type) {
	case VGSP_KV_REC_BIND:
		rc = vgsp_kv_bind_vas(ctx, mdev_key, h_client, h_vaspace,
				      pdb_pa, rec->tenant_id, rec->worker_id,
				      rec->generation, 1u);
		if (rc != VGSP_KV_OK)
			return rc;
		b = vgsp_kv_find_binding(ctx, mdev_key, h_client, h_vaspace);
		if (b)
			b->last_seq = rec->seq;
		ctx->stats.mailbox_records_ok++;
		return VGSP_KV_OK;

	case VGSP_KV_REC_TAG_RANGE:
		if (b->state != VGSP_KV_STATE_ACTIVE)
			return VGSP_KV_ERR_STALE_GEN;
		if (!rec->size || (rec->gpu_va & (VGSP_KV_PAGE_SIZE - 1ULL)) ||
		    (rec->size & (VGSP_KV_PAGE_SIZE - 1ULL)) || !rec->access ||
		    (rec->access & ~3u) || rec->gpu_va > ~0ULL - rec->size)
			return VGSP_KV_ERR_INVAL;
		for (i = 0; i < VGSP_KV_MAX_RANGES; i++) {
			struct vgsp_kv_range *r = &ctx->ranges[i];

			if (r->used && r->mdev_key == mdev_key && r->h_client == h_client &&
			    r->h_vaspace == h_vaspace && rec->gpu_va < r->gpu_va + r->size &&
			    r->gpu_va < rec->gpu_va + rec->size)
				return VGSP_KV_ERR_INVAL;
		}
		for (i = 0; i < VGSP_KV_MAX_RANGES; i++) {
			if (!ctx->ranges[i].used) {
				struct vgsp_kv_range *r = &ctx->ranges[i];

				memset(r, 0, sizeof(*r));
				r->used = true;
				r->mdev_key = mdev_key;
				r->h_client = h_client;
				r->h_vaspace = h_vaspace;
				r->tenant_id = rec->tenant_id;
				r->worker_id = rec->worker_id;
				r->generation = rec->generation;
				r->gpu_va = rec->gpu_va;
				r->size = rec->size;
				r->access = rec->access;
				r->flags = rec->flags;
				r->tag_cookie = rec->tag_cookie;
				r->state = VGSP_KV_STATE_ACTIVE;
				ctx->stats.active_ranges++;
				b->last_seq = rec->seq;
				ctx->stats.mailbox_records_ok++;
				return VGSP_KV_OK;
			}
		}
		return VGSP_KV_ERR_CAPACITY;

	case VGSP_KV_REC_RETIRE:
		rc = vgsp_kv_retire_begin(ctx, mdev_key, h_client, h_vaspace);
		if (rc)
			return rc;
		b->last_seq = rec->seq;
		ctx->stats.mailbox_records_ok++;
		return VGSP_KV_OK;

	case VGSP_KV_REC_UNTAG_RANGE:
		if (b->state != VGSP_KV_STATE_UNMAPPED)
			return VGSP_KV_ERR_INVAL;
		for (i = 0; i < VGSP_KV_MAX_RANGES; i++) {
			struct vgsp_kv_range *r = &ctx->ranges[i];

			if (r->used && r->mdev_key == mdev_key &&
			    r->h_client == h_client && r->h_vaspace == h_vaspace &&
			    r->tag_cookie == rec->tag_cookie &&
			    r->tenant_id == rec->tenant_id &&
			    r->gpu_va == rec->gpu_va && r->size == rec->size) {
				r->used = false;
				if (ctx->stats.active_ranges)
					ctx->stats.active_ranges--;
				b->last_seq = rec->seq;
				ctx->stats.mailbox_records_ok++;
				return VGSP_KV_OK;
			}
		}
		return VGSP_KV_ERR_UNDECLARED;

	case VGSP_KV_REC_QUARANTINE:
		b->state = VGSP_KV_STATE_QUARANTINED;
		b->last_seq = rec->seq;
		for (i = 0; i < VGSP_KV_MAX_PAGES; i++) {
			struct vgsp_kv_page_owner *p = &ctx->pages[i];

			if (p->used && p->mdev_key == mdev_key &&
			    p->tenant_id == b->tenant_id &&
			    p->pdb_pa == b->pdb_pa && p->generation == b->generation &&
			    p->state != VGSP_KV_STATE_QUARANTINED) {
				p->state = VGSP_KV_STATE_QUARANTINED;
				ctx->stats.quarantined_pages++;
			}
		}
		ctx->stats.barrier_incomplete_quarantines++;
		ctx->stats.mailbox_records_ok++;
		return VGSP_KV_OK;

	default:
		return VGSP_KV_ERR_INVAL;
	}
}

/*
 * Explicit retirement lifecycle:
 *   1. vgsp_kv_retire_begin()      -> STOP_ADMISSION (blocks new dispatch)
 *   2. vgsp_kv_retire_ack_rank()   -> records per-rank drain acknowledgement
 *   3. vgsp_kv_retire_ack_inval()  -> records GPU TLB + BAR1 alias invalidation
 *   4. vgsp_kv_retire_ack_scrub()  -> records zero/poison scrub completion
 *   5. vgsp_kv_retire_finalize()   -> releases owned pages if ALL acks present;
 *      if ANY ack is missing, QUARANTINES the binding & all its pages!
 */
static inline int
vgsp_kv_retire_begin(struct vgsp_kv_iso_ctx *ctx, vgsp_kv_u64 mdev_key,
		     vgsp_kv_u32 h_client, vgsp_kv_u32 h_vaspace)
{
	struct vgsp_kv_binding *b;

	if (!ctx || !mdev_key)
		return VGSP_KV_ERR_INVAL;
	b = vgsp_kv_find_binding(ctx, mdev_key, h_client, h_vaspace);
	if (!b) {
		ctx->stats.undeclared_rejects++;
		return VGSP_KV_ERR_UNDECLARED;
	}
	if (b->state == VGSP_KV_STATE_QUARANTINED) {
		ctx->stats.quarantine_rejects++;
		return VGSP_KV_ERR_QUARANTINED;
	}
	if (b->state != VGSP_KV_STATE_ACTIVE)
		return VGSP_KV_ERR_INVAL;
	b->state = VGSP_KV_STATE_STOP_ADMISSION;
	b->rank_mask = 0;
	b->ranks_drained = 0u;
	b->inval_acked = false;
	b->bar1_aliases_zapped = false;
	b->scrubbed = false;
	ctx->stats.retirements_started++;
	return VGSP_KV_OK;
}

static inline int
vgsp_kv_retire_ack_rank(struct vgsp_kv_iso_ctx *ctx, vgsp_kv_u64 mdev_key,
			vgsp_kv_u32 h_client, vgsp_kv_u32 h_vaspace, vgsp_kv_u32 rank)
{
	struct vgsp_kv_binding *b = vgsp_kv_find_binding(ctx, mdev_key,
							 h_client, h_vaspace);

	if (!b)
		return VGSP_KV_ERR_UNDECLARED;
	if (b->state != VGSP_KV_STATE_STOP_ADMISSION &&
	    b->state != VGSP_KV_STATE_DRAINING)
		return VGSP_KV_ERR_INVAL;
	if (rank >= b->ranks_expected || (b->rank_mask & (1ULL << rank)))
		return VGSP_KV_ERR_INVAL;
	b->rank_mask |= 1ULL << rank;
	b->state = VGSP_KV_STATE_DRAINING;
	b->ranks_drained++;
	return VGSP_KV_OK;
}

static inline int
vgsp_kv_retire_ack_inval(struct vgsp_kv_iso_ctx *ctx, vgsp_kv_u64 mdev_key,
			 vgsp_kv_u32 h_client, vgsp_kv_u32 h_vaspace,
			 bool gpu_tlb_inval, bool bar1_aliases_zapped)
{
	struct vgsp_kv_binding *b = vgsp_kv_find_binding(ctx, mdev_key,
							 h_client, h_vaspace);

	if (!b)
		return VGSP_KV_ERR_UNDECLARED;
	if (b->state != VGSP_KV_STATE_DRAINING || b->ranks_drained != b->ranks_expected)
		return VGSP_KV_ERR_INVAL;
	b->inval_acked = gpu_tlb_inval;
	b->bar1_aliases_zapped = bar1_aliases_zapped;
	if (gpu_tlb_inval && bar1_aliases_zapped)
		b->state = VGSP_KV_STATE_UNMAPPED;
	return VGSP_KV_OK;
}

static inline int
vgsp_kv_retire_ack_scrub(struct vgsp_kv_iso_ctx *ctx, vgsp_kv_u64 mdev_key,
			 vgsp_kv_u32 h_client, vgsp_kv_u32 h_vaspace)
{
	struct vgsp_kv_binding *b = vgsp_kv_find_binding(ctx, mdev_key,
							 h_client, h_vaspace);

	if (!b)
		return VGSP_KV_ERR_UNDECLARED;
	if (b->state != VGSP_KV_STATE_UNMAPPED)
		return VGSP_KV_ERR_INVAL;
	b->scrubbed = true;
	b->state = VGSP_KV_STATE_SCRUBBED;
	ctx->stats.scrubs_completed++;
	return VGSP_KV_OK;
}

static inline int
vgsp_kv_retire_finalize(struct vgsp_kv_iso_ctx *ctx, vgsp_kv_u64 mdev_key,
			vgsp_kv_u32 h_client, vgsp_kv_u32 h_vaspace)
{
	struct vgsp_kv_binding *b = vgsp_kv_find_binding(ctx, mdev_key,
							 h_client, h_vaspace);
	bool complete;
	vgsp_kv_u32 i;

	if (!b)
		return VGSP_KV_ERR_UNDECLARED;

	if (b->state == VGSP_KV_STATE_QUARANTINED)
		return VGSP_KV_ERR_QUARANTINED;
	complete = b->state == VGSP_KV_STATE_SCRUBBED &&
		   (b->ranks_drained == b->ranks_expected) &&
		   b->inval_acked && b->bar1_aliases_zapped && b->scrubbed;

	if (!complete) {
		/* Fail closed: quarantine all pages owned by this tenant/generation. */
		b->state = VGSP_KV_STATE_QUARANTINED;
		for (i = 0; i < VGSP_KV_MAX_PAGES; i++) {
			struct vgsp_kv_page_owner *p = &ctx->pages[i];

			if (p->used && p->mdev_key == mdev_key &&
			    p->tenant_id == b->tenant_id &&
			    p->pdb_pa == b->pdb_pa &&
			    p->generation == b->generation &&
			    p->state != VGSP_KV_STATE_QUARANTINED) {
				p->state = VGSP_KV_STATE_QUARANTINED;
				ctx->stats.quarantined_pages++;
			}
		}
		ctx->stats.barrier_incomplete_quarantines++;
		return VGSP_KV_ERR_QUARANTINED;
	}

	/* All barriers, invalidations, and scrubs verified: release pages & ranges. */
	for (i = 0; i < VGSP_KV_MAX_PAGES; i++) {
		struct vgsp_kv_page_owner *p = &ctx->pages[i];

		if (p->used && p->mdev_key == mdev_key &&
		    p->tenant_id == b->tenant_id &&
		    p->pdb_pa == b->pdb_pa &&
		    p->generation == b->generation &&
		    p->state != VGSP_KV_STATE_QUARANTINED) {
			p->used = false;
			if (ctx->stats.owned_pages)
				ctx->stats.owned_pages--;
		}
	}
	for (i = 0; i < VGSP_KV_MAX_RANGES; i++) {
		struct vgsp_kv_range *r = &ctx->ranges[i];

		if (r->used && r->mdev_key == mdev_key &&
		    r->h_client == h_client &&
		    r->h_vaspace == h_vaspace &&
		    r->tenant_id == b->tenant_id &&
		    r->generation == b->generation) {
			r->used = false;
			if (ctx->stats.active_ranges)
				ctx->stats.active_ranges--;
		}
	}
	for (i = 0; i < VGSP_KV_MAX_CHANNELS; i++) {
		struct vgsp_kv_channel_bind *c = &ctx->channels[i];

		if (c->used && c->mdev_key == mdev_key &&
		    c->h_client == h_client &&
		    c->h_vaspace == h_vaspace &&
		    c->tenant_id == b->tenant_id &&
		    c->generation == b->generation)
			c->used = false;
	}
	b->used = false;
	if (ctx->stats.active_bindings)
		ctx->stats.active_bindings--;
	ctx->stats.retirements_completed++;
	vgsp_kv_recompute_distinct_roots(ctx);
	return VGSP_KV_OK;
}

/* Purge all state scoped to one mdev on VM teardown / reset. */
static inline void
vgsp_kv_purge_mdev(struct vgsp_kv_iso_ctx *ctx, vgsp_kv_u64 mdev_key)
{
	vgsp_kv_u32 i;

	if (!ctx || !mdev_key)
		return;
	for (i = 0; i < VGSP_KV_MAX_BINDINGS; i++) {
		if (ctx->bindings[i].used &&
		    ctx->bindings[i].mdev_key == mdev_key) {
			ctx->bindings[i].used = false;
			if (ctx->stats.active_bindings)
				ctx->stats.active_bindings--;
		}
	}
	for (i = 0; i < VGSP_KV_MAX_RANGES; i++) {
		if (ctx->ranges[i].used &&
		    ctx->ranges[i].mdev_key == mdev_key) {
			ctx->ranges[i].used = false;
			if (ctx->stats.active_ranges)
				ctx->stats.active_ranges--;
		}
	}
	for (i = 0; i < VGSP_KV_MAX_PAGES; i++) {
		if (ctx->pages[i].used &&
		    ctx->pages[i].mdev_key == mdev_key) {
			if (ctx->pages[i].state == VGSP_KV_STATE_QUARANTINED &&
			    ctx->stats.quarantined_pages)
				ctx->stats.quarantined_pages--;
			ctx->pages[i].used = false;
			if (ctx->stats.owned_pages)
				ctx->stats.owned_pages--;
		}
	}
	for (i = 0; i < VGSP_KV_MAX_CHANNELS; i++) {
		if (ctx->channels[i].used &&
		    ctx->channels[i].mdev_key == mdev_key)
			ctx->channels[i].used = false;
	}
	vgsp_kv_recompute_distinct_roots(ctx);
}

#endif /* _VGSP_KV_ISOLATION_CORE_H_ */
