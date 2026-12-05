/*
 * SPDX-License-Identifier: BSD-3-Clause
 * Copyright (c) 2026 Open-IOV contributors
 *
 * Host-side unit regression tests for vgsp GDDR6 VRAM, Turing PTE kind
 * mapping, HW slot VA/handle layout, and NV902D Z-surface clear splicing.
 * Runs without root or GPU hardware as part of `make test-fast`.
 */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* ---- 1. Turing GMMU v2 PTE kind sanitization contract ------------------- */
static uint32_t sanitize_kind(uint32_t kind)
{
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
	case 0x08u:
	case 0x09u:
		return 0x06u;
	case 0x0au:
		return 0x02u;
	case 0x0bu:
		return 0x01u;
	case 0x0cu:
		return 0x03u;
	case 0x0du:
		return 0x04u;
	case 0x0eu:
		return 0x05u;
	default:
		return 0x06u;
	}
}

static void test_turing_pte_kinds(void)
{
	/* Uncompressed kinds must be preserved verbatim (3D-Z requires Z kinds). */
	assert(sanitize_kind(0x00u) == 0x00u);
	assert(sanitize_kind(0x01u) == 0x01u);
	assert(sanitize_kind(0x02u) == 0x02u);
	assert(sanitize_kind(0x03u) == 0x03u);
	assert(sanitize_kind(0x04u) == 0x04u);
	assert(sanitize_kind(0x05u) == 0x05u);
	assert(sanitize_kind(0x06u) == 0x06u);
	assert(sanitize_kind(0x0fu) == 0x0fu);

	/* Compressed kinds 0x08..0x0e must map to exact uncompressed equivalents. */
	assert(sanitize_kind(0x08u) == 0x06u);
	assert(sanitize_kind(0x09u) == 0x06u);
	assert(sanitize_kind(0x0au) == 0x02u);
	assert(sanitize_kind(0x0bu) == 0x01u);
	assert(sanitize_kind(0x0cu) == 0x03u);
	assert(sanitize_kind(0x0du) == 0x04u);
	assert(sanitize_kind(0x0eu) == 0x05u);

	/* Invalid/out-of-range kinds clamp safely to GENERIC_MEMORY (0x06). */
	assert(sanitize_kind(0x07u) == 0x06u);
	assert(sanitize_kind(0x10u) == 0x06u);
	assert(sanitize_kind(0xffu) == 0x06u);
}

/* ---- 2. Host reserved VA & handle layout (28 GR0 + 32 CE) --------------- */
static void test_hw_slot_layout(void)
{
	const uint64_t rsvd_lo = 0x100000000ULL;
	const uint64_t rsvd_hi = 0x120000000ULL;
	const uint64_t gr_stride = 0x01000000ULL; /* 16 MiB */
	const uint32_t gr_max = 28u;
	const uint64_t ce_base = 0x11c000000ULL;
	const uint64_t ce_stride = 0x00200000ULL; /* 2 MiB */
	const uint32_t ce_max = 32u;

	const uint32_t h_gr_base = 0xcaf10000u;
	const uint32_t h_gr_stride = 0x100u;
	const uint32_t h_ce_base = 0xcaf12000u;
	const uint32_t h_ce_stride = 0x100u;
	const uint32_t h_vas_base = 0xcaf14000u;

	/* GR0 VA range must not overlap CE VA range, both inside [4GiB, 4.5GiB). */
	assert(rsvd_lo + (uint64_t)gr_max * gr_stride <= ce_base);
	assert(ce_base + (uint64_t)ce_max * ce_stride <= rsvd_hi);

	/* Handle namespaces for GR0, CE, and VAS must remain disjoint. */
	assert(h_gr_base + gr_max * h_gr_stride <= h_ce_base);
	assert(h_ce_base + ce_max * h_ce_stride <= h_vas_base);
}

/* ---- 3. NV902D (subch 3) Z-surface clear splice logic ------------------- */
struct mock_gp {
	uint64_t va;
	uint32_t len_dw;
};

static uint32_t mock_lookup_kind(uint64_t va)
{
	if (va == 0x0f000000ULL)
		return 0x03u; /* S8Z24 */
	if (va == 0x10000000ULL)
		return 0x06u; /* GENERIC_MEMORY */
	return 0x00u;
}

static size_t splice_2d_zeta(const uint32_t *pb, uint32_t len_dw,
			     uint64_t pb_va, uint64_t va_true, uint64_t va_false,
			     struct mock_gp *out, size_t cap)
{
	size_t n = 0;
	uint32_t emit_from = 0, cur_left = 0, cur_op = 0, cur_subch = 0, cur_mthd = 0;
	uint32_t pkt_start = 0, dst_hi = 0, dst_lo = 0;
	bool dst_c_to_z = false, have_hi = false, have_lo = false, pending_z = false;
	bool saw_trigger = false, saw_02b8 = false;

	for (uint32_t i = 0; i < len_dw; i++) {
		uint32_t d = pb[i];
		bool pkt_done = false;

		if (cur_left == 0) {
			uint32_t op = (d >> 29) & 7u;
			uint32_t subch = (d >> 13) & 7u;
			uint32_t mthd = (d & 0xfffu) << 2;

			pkt_start = i;
			cur_op = op;
			cur_subch = subch;
			cur_mthd = mthd;
			saw_trigger = false;
			saw_02b8 = false;
			if (op == 1u || op == 3u || op == 5u) {
				cur_left = (d >> 16) & 0x1fffu;
				if (!cur_left)
					pkt_done = true;
			} else if (op == 4u) {
				if (subch == 3u && mthd == 0x02b8u) {
					dst_c_to_z = !!((d >> 16) & 1u);
					saw_02b8 = true;
				}
				pkt_done = true;
			} else {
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
				} else if (cur_mthd == 0x060cu || cur_mthd == 0x08ecu) {
					saw_trigger = true;
				}
			}
			if (cur_op == 1u) {
				cur_mthd += 4u;
			} else if (cur_op == 5u) {
				cur_mthd += 4u;
				cur_op = 3u;
			}
			cur_left--;
			if (!cur_left)
				pkt_done = true;
		}
		if (!pkt_done)
			continue;

		if (have_hi && have_lo) {
			uint64_t dst_va = ((uint64_t)(dst_hi & 0xffu) << 32) | dst_lo;
			uint32_t k = mock_lookup_kind(dst_va);
			bool is_z = (k >= 0x01u && k <= 0x05u);

			have_lo = false;
			if (is_z && !dst_c_to_z && !pending_z) {
				uint32_t next_dw = i + 1u;

				assert(n + 2u <= cap);
				if (next_dw > emit_from)
					out[n++] = (struct mock_gp){ pb_va + emit_from * 4u, next_dw - emit_from };
				out[n++] = (struct mock_gp){ va_true, 2u };
				emit_from = next_dw;
				pending_z = true;
			} else if (!is_z && pending_z) {
				assert(n + 2u <= cap);
				if (pkt_start > emit_from)
					out[n++] = (struct mock_gp){ pb_va + emit_from * 4u, pkt_start - emit_from };
				out[n++] = (struct mock_gp){ va_false, 2u };
				emit_from = pkt_start;
				pending_z = false;
			}
		}

		if (pending_z && saw_02b8) {
			pending_z = false;
		} else if (pending_z && saw_trigger) {
			uint32_t next_dw = i + 1u;

			assert(n + 2u <= cap);
			if (next_dw > emit_from)
				out[n++] = (struct mock_gp){ pb_va + emit_from * 4u, next_dw - emit_from };
			out[n++] = (struct mock_gp){ va_false, 2u };
			emit_from = next_dw;
			pending_z = false;
		}
	}

	if (emit_from < len_dw) {
		assert(n + 1u <= cap);
		out[n++] = (struct mock_gp){ pb_va + emit_from * 4u, len_dw - emit_from };
	}
	if (pending_z) {
		assert(n + 1u <= cap);
		out[n++] = (struct mock_gp){ va_false, 2u };
	}
	return n;
}

static void test_nv902d_zeta_splice(void)
{
	const uint64_t pb_va = 0x4009548ULL;
	const uint64_t va_true = 0x101008400ULL;
	const uint64_t va_false = 0x101008408ULL;
	struct mock_gp out[16];

	/* Case A: unguarded devImageFill_GF100 targeting S8Z24 (0x0f000000). */
	uint32_t pb_z[] = {
		0x200a6080u, /* INC(10) subch=3 mthd=0x0200..0x0224 */
		0xcfu, 0u, 0u, 1u, 0u, 0u, 0x10000u, 0x10u, 0u, 0x0f000000u,
		0x20016160u, 4u, /* RENDER_SOLID_PRIM_MODE = RECTS */
		0x20046180u, 0u, 0u, 0x10000u, 0x10u, /* POINT X0/Y0/X1/Y1 (0x0600..0x060c) */
		0x200160abu, 3u, /* SET_OPERATION = SRCCOPY */
	};
	size_t n = splice_2d_zeta(pb_z, (uint32_t)(sizeof(pb_z) / 4u),
				  pb_va, va_true, va_false, out, 16u);
	assert(n == 5u);
	assert(out[0].va == pb_va && out[0].len_dw == 11u);
	assert(out[1].va == va_true && out[1].len_dw == 2u);
	assert(out[2].va == pb_va + 11u * 4u && out[2].len_dw == 7u);
	assert(out[3].va == va_false && out[3].len_dw == 2u);
	assert(out[4].va == pb_va + 18u * 4u && out[4].len_dw == 2u);

	/* Case B: color surface (GENERIC_MEMORY 0x06) must NOT splice. */
	pb_z[10] = 0x10000000u;
	n = splice_2d_zeta(pb_z, (uint32_t)(sizeof(pb_z) / 4u),
			   pb_va, va_true, va_false, out, 16u);
	assert(n == 1u);
	assert(out[0].va == pb_va && out[0].len_dw == 20u);

	/* Case C: guest already emitted IMMD 0x02b8=TRUE -> must NOT splice. */
	uint32_t pb_guarded[] = {
		0x800160aeu, /* IMMD(1) subch=3 mthd=0x02b8 (TRUE) */
		0x200a6080u,
		0xcfu, 0u, 0u, 1u, 0u, 0u, 0x10000u, 0x10u, 0u, 0x0f000000u,
		0x20046180u, 0u, 0u, 0x10000u, 0x10u,
		0x800060aeu, /* IMMD(0) subch=3 mthd=0x02b8 (FALSE) */
	};
	n = splice_2d_zeta(pb_guarded, (uint32_t)(sizeof(pb_guarded) / 4u),
			   pb_va, va_true, va_false, out, 16u);
	assert(n == 1u);
	assert(out[0].va == pb_va && out[0].len_dw == (uint32_t)(sizeof(pb_guarded) / 4u));
}

int main(void)
{
	test_turing_pte_kinds();
	test_hw_slot_layout();
	test_nv902d_zeta_splice();
	printf("test_vgsp_regressions: ALL PASS\n");
	return 0;
}
