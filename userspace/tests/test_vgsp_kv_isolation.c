/*
 * SPDX-License-Identifier: BSD-3-Clause
 * Copyright (c) 2026 Open-IOV contributors
 *
 * Host-side unit & isolation-enforcement tests for vGSP <-> vllm-fort
 * per-tenant KV cache GMMU protection (kernel/vgsp_kv_isolation_core.h).
 * Runs without root or GPU hardware.
 */
#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../kernel/vgsp_kv_isolation_core.h"

static void test_abi_layout_and_crc(void)
{
	struct vgsp_kv_mailbox_header hdr;
	struct vgsp_kv_mailbox_record rec;
	uint32_t crc;

	assert(sizeof(struct vgsp_kv_mailbox_header) == 64u);
	assert(sizeof(struct vgsp_kv_mailbox_record) == 80u);
	assert(offsetof(struct vgsp_kv_mailbox_record, magic) == 0x00u);
	assert(offsetof(struct vgsp_kv_mailbox_record, record_type) == 0x04u);
	assert(offsetof(struct vgsp_kv_mailbox_record, seq) == 0x08u);
	assert(offsetof(struct vgsp_kv_mailbox_record, tenant_id) == 0x10u);
	assert(offsetof(struct vgsp_kv_mailbox_record, worker_id) == 0x18u);
	assert(offsetof(struct vgsp_kv_mailbox_record, generation) == 0x20u);
	assert(offsetof(struct vgsp_kv_mailbox_record, gpu_va) == 0x28u);
	assert(offsetof(struct vgsp_kv_mailbox_record, size) == 0x30u);
	assert(offsetof(struct vgsp_kv_mailbox_record, access) == 0x38u);
	assert(offsetof(struct vgsp_kv_mailbox_record, flags) == 0x3cu);
	assert(offsetof(struct vgsp_kv_mailbox_record, tag_cookie) == 0x40u);
	assert(offsetof(struct vgsp_kv_mailbox_record, abi_version) == 0x48u);
	assert(offsetof(struct vgsp_kv_mailbox_record, crc32) == 0x4cu);

	/* Standard IEEE 802.3 CRC32 check vector: "123456789" -> 0xcbf43926 */
	assert(vgsp_kv_crc32_ieee("123456789", 9u) == 0xcbf43926u);

	memset(&hdr, 0, sizeof(hdr));
	hdr.magic = VGSP_KV_MAILBOX_HDR_MAGIC;
	hdr.abi_version = VGSP_KV_ABI_VERSION;
	hdr.ring_capacity = 64u;
	hdr.record_size = sizeof(rec);
	hdr.tenant_id = 101ULL;
	hdr.worker_id = 1ULL;
	hdr.generation = 1ULL;
	hdr.crc32 = vgsp_kv_mailbox_header_crc(&hdr);
	assert(hdr.crc32 == vgsp_kv_mailbox_header_crc(&hdr));

	memset(&rec, 0, sizeof(rec));
	rec.magic = VGSP_KV_MAILBOX_REC_MAGIC;
	rec.record_type = VGSP_KV_REC_BIND;
	rec.seq = 1ULL;
	rec.tenant_id = 101ULL;
	rec.worker_id = 1ULL;
	rec.generation = 1ULL;
	rec.abi_version = VGSP_KV_ABI_VERSION;
	crc = vgsp_kv_mailbox_record_crc(&rec);
	rec.crc32 = crc;
	assert(vgsp_kv_mailbox_record_crc(&rec) == crc);
	printf("[PASS] ABI v1 struct layout, offsets, and IEEE CRC32\n");
}

static void test_ver2_vs_ver3_pte_decoder(void)
{
	struct vgsp_kv_pte_decoded v2, v3;
	/*
	 * Bit 6 set on BOTH formats:
	 *   - Turing/Ampere VER2: bit 6 == READ_ONLY (kind in [63:56], PA in [35:8]<<4)
	 *   - Blackwell/GB10 VER3: bits [7:3] == PCF (bit 6 is PCF bit 3, NOT ver2_read_only!)
	 */
	uint64_t pte_v2 = 0x1ULL | (0ULL << 1) | (1ULL << 3) | (1ULL << 5) |
			  (1ULL << 6) | ((0x0012345000ULL >> 12) << 8) |
			  (0x06ULL << 56);
	uint64_t pte_v3 = 0x1ULL | (2ULL << 1) | (0x08ULL << 3) |
			  (0x06ULL << 8) | 0x000012345000ULL;

	assert(vgsp_kv_decode_pte(pte_v2, VGSP_KV_GMMU_FMT_VER2, &v2) == VGSP_KV_OK);
	assert(v2.valid == 1u);
	assert(v2.aperture == VGSP_KV_AP_VIDMEM);
	assert(v2.ver2_volatile == 1u);
	assert(v2.ver2_privilege == 1u);
	assert(v2.ver2_read_only == 1u);
	assert(v2.ver3_pcf == 0u);
	assert(v2.kind == 0x06u);
	assert(v2.phys_addr == 0x0012345000ULL);
	assert(v2.ro_enforced_proven == 0u);

	assert(vgsp_kv_decode_pte(pte_v3, VGSP_KV_GMMU_FMT_VER3, &v3) == VGSP_KV_OK);
	assert(v3.valid == 1u);
	assert(v3.aperture == VGSP_KV_AP_SYS_COH);
	assert(v3.ver3_pcf == 0x08u); /* bit 6 lives inside PCF [7:3] */
	assert(v3.ver2_read_only == 0u); /* MUST NOT conflate VER2 bit 6! */
	assert(v3.kind == 0x06u);
	assert(v3.phys_addr == 0x000012345000ULL);
	assert(v3.ro_enforced_proven == 0u);

	assert(vgsp_kv_decode_pte(pte_v2, 99u, &v2) == VGSP_KV_ERR_INVAL);
	printf("[PASS] VER2 (Turing) vs VER3 (Blackwell/GB10) PTE bit-6/PCF separation\n");
}

static uint64_t make_v2_vidmem_pte(uint64_t pa)
{
	return 0x1ULL | ((pa >> 12) << 8) | (0x06ULL << 56);
}

static void test_root_collision_and_cross_tenant_pa_refusal(void)
{
	struct vgsp_kv_iso_ctx *ctx = calloc(1, sizeof(*ctx));
	const uint64_t mdev = 0xdeadbeef0001ULL;
	const uint64_t pdb_t1 = 0x10000000ULL;
	const uint64_t pdb_t2 = 0x20000000ULL;
	const uint64_t shared_va = 0x7f0000000000ULL; /* same numeric VA! */
	const uint64_t pa_t1 = 0x04000000ULL;
	const uint64_t pa_t2 = 0x08000000ULL;

	assert(ctx != NULL);
	vgsp_kv_ctx_init(ctx);

	/* Bind Tenant 1 to pdb_t1. */
	assert(vgsp_kv_bind_vas(ctx, mdev, 0xc1u, 0x10u, pdb_t1, 1u, 1u, 1u, 1u) == VGSP_KV_OK);

	/* Trap: "Two worker IDs, one root" -> Tenant 2 tries same pdb_t1 -> REFUSED! */
	assert(vgsp_kv_bind_vas(ctx, mdev, 0xc2u, 0x20u, pdb_t1, 2u, 2u, 1u, 1u) ==
	       VGSP_KV_ERR_ROOT_COLLISION);
	assert(ctx->stats.root_collision_rejects == 1u);
	assert(ctx->stats.distinct_pdb_roots == 1u);

	/* Now bind Tenant 2 to its own distinct pdb_t2 -> ALLOWED! */
	assert(vgsp_kv_bind_vas(ctx, mdev, 0xc2u, 0x20u, pdb_t2, 2u, 2u, 1u, 1u) == VGSP_KV_OK);
	assert(ctx->stats.distinct_pdb_roots == 2u);

	/* Both tenants use the SAME numeric GPU VA with DISJOINT physical pages -> OK. */
	assert(vgsp_kv_check_and_claim_page(ctx, mdev, 0xc1u, 0x10u, pdb_t1,
					    shared_va, make_v2_vidmem_pte(pa_t1),
					    VGSP_KV_GMMU_FMT_VER2) == VGSP_KV_OK);
	assert(vgsp_kv_check_and_claim_page(ctx, mdev, 0xc2u, 0x20u, pdb_t2,
					    shared_va, make_v2_vidmem_pte(pa_t2),
					    VGSP_KV_GMMU_FMT_VER2) == VGSP_KV_OK);

	/* Cross-tenant PA attack: Tenant 2 attempts to map Tenant 1's pa_t1 -> REFUSED! */
	assert(vgsp_kv_check_and_claim_page(ctx, mdev, 0xc2u, 0x20u, pdb_t2,
					    shared_va + 0x1000ULL,
					    make_v2_vidmem_pte(pa_t1),
					    VGSP_KV_GMMU_FMT_VER2) ==
	       VGSP_KV_ERR_CROSS_TENANT_PA);
	assert(ctx->stats.cross_tenant_pa_rejects == 1u);

	/* Verify Tenant 1's own mapping & channel still succeed. */
	assert(vgsp_kv_bind_channel(ctx, mdev, 0xc1u, 0x100u, 0x10u, 1u, 1u, 1u) == VGSP_KV_OK);
	assert(vgsp_kv_check_dispatch(ctx, mdev, 0xc1u, 0x100u, 0x10u, pdb_t1, 1u) == VGSP_KV_OK);

	/* Teardown must zero all active/owned/root counters. */
	vgsp_kv_purge_mdev(ctx, mdev);
	assert(ctx->stats.active_bindings == 0u);
	assert(ctx->stats.distinct_pdb_roots == 0u);
	assert(ctx->stats.owned_pages == 0u);
	assert(ctx->stats.quarantined_pages == 0u);
	free(ctx);
	printf("[PASS] Root-collision refusal, disjoint physical pages, cross-tenant PA refusal\n");
}

static void test_mailbox_crc_seq_and_share_refusal(void)
{
	struct vgsp_kv_iso_ctx *ctx = calloc(1, sizeof(*ctx));
	struct vgsp_kv_mailbox_record rec;
	const uint64_t mdev = 0xdeadbeef0002ULL;
	const uint64_t pdb_t1 = 0x30000000ULL;

	assert(ctx != NULL);
	vgsp_kv_ctx_init(ctx);

	memset(&rec, 0, sizeof(rec));
	rec.magic = VGSP_KV_MAILBOX_REC_MAGIC;
	rec.record_type = VGSP_KV_REC_BIND;
	rec.seq = 1ULL;
	rec.tenant_id = 10ULL;
	rec.worker_id = 1ULL;
	rec.generation = 1ULL;
	rec.abi_version = VGSP_KV_ABI_VERSION;
	rec.crc32 = vgsp_kv_mailbox_record_crc(&rec);

	/* Corrupted CRC -> rejected. */
	rec.crc32 ^= 0x1u;
	assert(vgsp_kv_ingest_mailbox_record(ctx, mdev, 0x1u, 0x2u, pdb_t1, &rec) ==
	       VGSP_KV_ERR_BAD_CRC);
	assert(ctx->stats.mailbox_crc_errors == 1u);

	/* Valid BIND -> accepted. */
	rec.crc32 ^= 0x1u;
	assert(vgsp_kv_ingest_mailbox_record(ctx, mdev, 0x1u, 0x2u, pdb_t1, &rec) == VGSP_KV_OK);

	/* Replayed seq=1 -> rejected. */
	assert(vgsp_kv_ingest_mailbox_record(ctx, mdev, 0x1u, 0x2u, pdb_t1, &rec) ==
	       VGSP_KV_ERR_BAD_SEQ);
	assert(ctx->stats.mailbox_seq_errors == 1u);

	/* Valid TAG_RANGE seq=2 -> accepted. */
	rec.record_type = VGSP_KV_REC_TAG_RANGE;
	rec.seq = 2ULL;
	rec.gpu_va = 0x700000000000ULL;
	rec.size = 2ULL * 1024ULL * 1024ULL;
	rec.access = VGSP_KV_ACCESS_READ | VGSP_KV_ACCESS_WRITE;
	rec.flags = VGSP_KV_FLAG_KV_BLOCK;
	rec.tag_cookie = 0xfeedfaceULL;
	rec.crc32 = vgsp_kv_mailbox_record_crc(&rec);
	assert(vgsp_kv_ingest_mailbox_record(ctx, mdev, 0x1u, 0x2u, pdb_t1, &rec) == VGSP_KV_OK);
	assert(ctx->stats.active_ranges == 1u);

	/* Cross-tenant SHARE record -> refused until M7 proves HW RO enforcement. */
	rec.record_type = VGSP_KV_REC_SHARE;
	rec.seq = 3ULL;
	rec.crc32 = vgsp_kv_mailbox_record_crc(&rec);
	assert(vgsp_kv_ingest_mailbox_record(ctx, mdev, 0x1u, 0x2u, pdb_t1, &rec) ==
	       VGSP_KV_ERR_SHARE_DISABLED);
	assert(ctx->stats.share_rejects == 1u);

	vgsp_kv_purge_mdev(ctx, mdev);
	assert(ctx->stats.active_ranges == 0u);
	assert(ctx->stats.active_bindings == 0u);
	free(ctx);
	printf("[PASS] Design A mailbox CRC32, monotonic seq, and M7 share refusal\n");
}

static void test_lifecycle_retirement_and_quarantine(void)
{
	struct vgsp_kv_iso_ctx *ctx = calloc(1, sizeof(*ctx));
	const uint64_t mdev = 0xdeadbeef0003ULL;
	const uint64_t pdb_t1 = 0x40000000ULL;
	const uint64_t pdb_t2 = 0x50000000ULL;
	const uint64_t pa_reclaim = 0x09000000ULL;
	const uint64_t pa_quarantine = 0x0a000000ULL;
	const uint64_t pa_t2_ctrl = 0x0b000000ULL;

	assert(ctx != NULL);
	vgsp_kv_ctx_init(ctx);

	/* Undeclared channel dispatch -> blocked. */
	assert(vgsp_kv_check_dispatch(ctx, mdev, 0x99u, 0x999u, 0x1u, pdb_t1, 1u) ==
	       VGSP_KV_ERR_UNDECLARED);

	/* Bind T1 (2 ranks) and T2 (1 rank control). */
	assert(vgsp_kv_bind_vas(ctx, mdev, 0x1u, 0x10u, pdb_t1, 1u, 1u, 1u, 2u) == VGSP_KV_OK);
	assert(vgsp_kv_bind_channel(ctx, mdev, 0x1u, 0x100u, 0x10u, 1u, 1u, 1u) == VGSP_KV_OK);
	assert(vgsp_kv_bind_vas(ctx, mdev, 0x2u, 0x20u, pdb_t2, 2u, 2u, 1u, 1u) == VGSP_KV_OK);
	assert(vgsp_kv_bind_channel(ctx, mdev, 0x2u, 0x200u, 0x20u, 2u, 2u, 1u) == VGSP_KV_OK);

	/* Stale generation dispatch -> blocked. */
	assert(vgsp_kv_check_dispatch(ctx, mdev, 0x1u, 0x100u, 0x10u, pdb_t1, 2u) ==
	       VGSP_KV_ERR_STALE_GEN);

	/* Claim pages for T1 and T2. */
	assert(vgsp_kv_check_and_claim_page(ctx, mdev, 0x1u, 0x10u, pdb_t1,
					    0x100000ULL, make_v2_vidmem_pte(pa_reclaim),
					    VGSP_KV_GMMU_FMT_VER2) == VGSP_KV_OK);
	assert(vgsp_kv_check_and_claim_page(ctx, mdev, 0x2u, 0x20u, pdb_t2,
					    0x100000ULL, make_v2_vidmem_pte(pa_t2_ctrl),
					    VGSP_KV_GMMU_FMT_VER2) == VGSP_KV_OK);

	/* Full ordered retirement for T1 (both ranks + GPU TLB + BAR1 + scrub). */
	assert(vgsp_kv_retire_begin(ctx, mdev, 0x1u, 0x10u) == VGSP_KV_OK);
	/* Admission stopped: T1 dispatch MUST now be blocked! */
	assert(vgsp_kv_check_dispatch(ctx, mdev, 0x1u, 0x100u, 0x10u, pdb_t1, 1u) ==
	       VGSP_KV_ERR_STALE_GEN);
	assert(vgsp_kv_retire_ack_rank(ctx, mdev, 0x1u, 0x10u, 0) == VGSP_KV_OK);
	assert(vgsp_kv_retire_ack_rank(ctx, mdev, 0x1u, 0x10u, 0) == VGSP_KV_ERR_INVAL);
	assert(vgsp_kv_retire_ack_rank(ctx, mdev, 0x1u, 0x10u, 1) == VGSP_KV_OK);
	assert(vgsp_kv_retire_ack_inval(ctx, mdev, 0x1u, 0x10u, true, true) == VGSP_KV_OK);
	assert(vgsp_kv_retire_ack_scrub(ctx, mdev, 0x1u, 0x10u) == VGSP_KV_OK);
	assert(vgsp_kv_retire_finalize(ctx, mdev, 0x1u, 0x10u) == VGSP_KV_OK);
	assert(ctx->stats.retirements_completed == 1u);
	assert(ctx->stats.scrubs_completed == 1u);

	/* Reclaimed page pa_reclaim can now be safely owned by T2! */
	assert(vgsp_kv_check_and_claim_page(ctx, mdev, 0x2u, 0x20u, pdb_t2,
					    0x200000ULL, make_v2_vidmem_pte(pa_reclaim),
					    VGSP_KV_GMMU_FMT_VER2) == VGSP_KV_OK);

	/* Re-bind T1 at generation 2 (2 ranks) and simulate INCOMPLETE rank barrier! */
	assert(vgsp_kv_bind_vas(ctx, mdev, 0x1u, 0x10u, pdb_t1, 1u, 1u, 2u, 2u) == VGSP_KV_OK);
	assert(vgsp_kv_check_and_claim_page(ctx, mdev, 0x1u, 0x10u, pdb_t1,
					    0x300000ULL, make_v2_vidmem_pte(pa_quarantine),
					    VGSP_KV_GMMU_FMT_VER2) == VGSP_KV_OK);
	assert(vgsp_kv_retire_begin(ctx, mdev, 0x1u, 0x10u) == VGSP_KV_OK);
	/* Only 1 of 2 ranks acks! */
	assert(vgsp_kv_retire_ack_rank(ctx, mdev, 0x1u, 0x10u, 0) == VGSP_KV_OK);
	assert(vgsp_kv_retire_ack_inval(ctx, mdev, 0x1u, 0x10u, true, true) == VGSP_KV_ERR_INVAL);
	assert(vgsp_kv_retire_ack_scrub(ctx, mdev, 0x1u, 0x10u) == VGSP_KV_ERR_INVAL);
	/* Finalize MUST fail closed and QUARANTINE pa_quarantine! */
	assert(vgsp_kv_retire_finalize(ctx, mdev, 0x1u, 0x10u) == VGSP_KV_ERR_QUARANTINED);
	assert(ctx->stats.quarantined_pages == 1u);
	assert(ctx->stats.barrier_incomplete_quarantines == 1u);

	/* T2 trying to reuse quarantined pa_quarantine MUST be refused! */
	assert(vgsp_kv_check_and_claim_page(ctx, mdev, 0x2u, 0x20u, pdb_t2,
					    0x400000ULL, make_v2_vidmem_pte(pa_quarantine),
					    VGSP_KV_GMMU_FMT_VER2) == VGSP_KV_ERR_QUARANTINED);

	/* Sibling T2 continues completely unaffected on its own control path! */
	assert(vgsp_kv_check_dispatch(ctx, mdev, 0x2u, 0x200u, 0x20u, pdb_t2, 1u) == VGSP_KV_OK);

	/* Multi-mdev scoping: another mdev using same handles & pa_quarantine is independent. */
	assert(vgsp_kv_bind_vas(ctx, mdev + 1u, 0x1u, 0x10u, pdb_t1, 1u, 1u, 1u, 1u) == VGSP_KV_OK);
	assert(vgsp_kv_check_and_claim_page(ctx, mdev + 1u, 0x1u, 0x10u, pdb_t1,
					    0x300000ULL, make_v2_vidmem_pte(pa_quarantine),
					    VGSP_KV_GMMU_FMT_VER2) == VGSP_KV_OK);

	vgsp_kv_purge_mdev(ctx, mdev);
	assert(ctx->stats.quarantined_pages == 0u);
	assert(ctx->stats.active_bindings == 1u); /* mdev+1 still alive */
	vgsp_kv_purge_mdev(ctx, mdev + 1u);
	assert(ctx->stats.active_bindings == 0u);
	assert(ctx->stats.distinct_pdb_roots == 0u);
	assert(ctx->stats.owned_pages == 0u);
	free(ctx);
	printf("[PASS] Ordered retirement, incomplete-barrier quarantine, sibling continuity, multi-mdev scoping\n");
}

int main(void)
{
	test_abi_layout_and_crc();
	test_ver2_vs_ver3_pte_decoder();
	test_root_collision_and_cross_tenant_pa_refusal();
	test_mailbox_crc_seq_and_share_refusal();
	test_lifecycle_retirement_and_quarantine();
	printf("ALL VGSP KV ISOLATION KERNEL-CORE TESTS PASSED\n");
	return 0;
}
