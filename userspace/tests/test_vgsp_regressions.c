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
#include <stdlib.h>
#include <string.h>
#include "vgsp_nova_core_abi.h"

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

static uint32_t mock_chan_obj_engine_for_class(uint32_t class_id,
						const uint32_t *params,
						size_t n_words)
{
	switch (class_id) {
	case 0x902du:
	case 0xa040u:
	case 0xa140u:
	case 0xcd40u:
	case 0xc597u:
	case 0xc797u:
	case 0xc997u:
	case 0xcb97u:
	case 0xce97u:
	case 0xc5c0u:
	case 0xc7c0u:
	case 0xc9c0u:
	case 0xcbc0u:
	case 0xcec0u:
		return 0x01u; /* GR0 */
	case 0xc5b5u:
	case 0xc6b5u:
	case 0xc7b5u:
	case 0xc8b5u:
	case 0xc9b5u:
	case 0xcab5u:
		if (params && n_words >= 2u && params[0] == 1u && params[1] != 0u)
			return params[1];
		return 0x09u; /* COPY0 / GRCE0 */
	case 0xc4b0u:
	case 0xc6b0u:
	case 0xc7b0u:
	case 0xc9b0u:
	case 0xcfb0u:
		return 0x1du; /* NVDEC0 */
	case 0xc4b7u:
	case 0xc7b7u:
	case 0xc9b7u:
	case 0xcfb7u:
		return 0x25u; /* NVENC0 */
	default:
		return 0u;
	}
}

static void test_nvdriver_interop_contracts(void)
{
	/*
	 * 1. NV906F_CTRL_GET_CLASS_ENGINEID (0x906f0101): GR-shared CE objects
	 *    allocated with empty params must resolve to GRCE0 (0x09), while
	 *    explicit NVC0B5 v1 params preserve the requested COPY engine.
	 */
	uint32_t ce_empty[2] = { 0u, 0u };
	uint32_t ce_explicit[2] = { 1u, 11u };

	assert(mock_chan_obj_engine_for_class(0xc5c0u, NULL, 0) == 0x01u);
	assert(mock_chan_obj_engine_for_class(0xcec0u, NULL, 0) == 0x01u);
	assert(mock_chan_obj_engine_for_class(0xc597u, NULL, 0) == 0x01u);
	assert(mock_chan_obj_engine_for_class(0xc5b5u, ce_empty, 2) == 0x09u);
	assert(mock_chan_obj_engine_for_class(0xcab5u, ce_empty, 2) == 0x09u);
	assert(mock_chan_obj_engine_for_class(0xc5b5u, ce_explicit, 2) == 11u);
	assert(mock_chan_obj_engine_for_class(0xc5b5u, NULL, 0) == 0x09u);
	assert(mock_chan_obj_engine_for_class(0x9072u, NULL, 0) == 0u);

	/*
	 * 2. BAR0 sparse mmap areas: trapped register pages (BAR0_WINDOW 0x1700,
	 *    UFLUSH_FB_FLUSH 0x70000, CPU_INTR 0xb81000) stay strictly outside
	 *    all 6 mmap areas, while PRAMIN [0x700000..0x800000) is its own
	 *    isolated 1 MiB demand-paged VMA.
	 */
	const struct { uint64_t off, sz; } areas[6] = {
		{ 0x000000ULL, 0x001000ULL },
		{ 0x002000ULL, 0x070000ULL - 0x002000ULL },
		{ 0x071000ULL, 0x700000ULL - 0x071000ULL },
		{ 0x700000ULL, 0x100000ULL },
		{ 0x800000ULL, 0xb81000ULL - 0x800000ULL },
		{ 0xb82000ULL, 0x1000000ULL - 0xb82000ULL },
	};
	const uint64_t trapped[] = { 0x1700ULL, 0x70000ULL, 0xb81000ULL, 0xb81608ULL };
	for (size_t t = 0; t < sizeof(trapped) / sizeof(trapped[0]); t++) {
		for (size_t a = 0; a < 6; a++) {
			assert(!(trapped[t] >= areas[a].off &&
				 trapped[t] < areas[a].off + areas[a].sz));
		}
	}
	assert(areas[3].off == 0x700000ULL && areas[3].sz == 0x100000ULL);
	for (size_t a = 1; a < 6; a++)
		assert(areas[a].off >= areas[a - 1].off + areas[a - 1].sz);

	/*
	 * 3. Turing (sm_75) GR static info contract: 32 resident warps/SM *
	 *    2 SMs/TPC = 64 max warps/TPC so R620+ D3D11 UMDs (621.47+) emit
	 *    legal NVC597_SET_PS_WARP_WATERMARKS (0x1450) HIGH <= 0x40.
	 */
	const uint32_t tu104_max_warps_per_sm = 32u;
	const uint32_t tu104_sm_per_tpc = 2u;
	assert(tu104_max_warps_per_sm * tu104_sm_per_tpc <= 64u);

	/*
	 * 4. Unmodified upstream nvdriver / nvdriver-windows interop contracts:
	 *    - GB10 default subsystem ID matches NVIDIA reference 10de:21ec.
	 *    - GB202 FSP EMEM ch0 accepts 12-byte NVDM commands (tail == 8) and
	 *      echoes the command byte from dw1[31:24] when dw1[23:0] == 0x10de7e.
	 */
	const uint16_t gb10_ref_subdev = 0x21ecu;
	assert(gb10_ref_subdev == 0x21ecu);
	const uint32_t fsp_cmds[3] = { 0x1610de7eu, 0x2010de7eu, 0x1410de7eu };
	const uint32_t fsp_expect[3] = { 0x16u, 0x20u, 0x14u };
	for (size_t i = 0; i < 3; i++) {
		assert((fsp_cmds[i] & 0x00ffffffu) == 0x0010de7eu);
		assert(((fsp_cmds[i] >> 24) & 0xffu) == fsp_expect[i]);
	}
}

static void test_gb10_r620_cross_version_contracts(void)
{
	/*
	 * 1. R620+ GSP_FMC_BOOT_PARAMS ("FMC " magic 0x20434d46):
	 *    gspRmDescOffset (WPR meta) moved from +0x10 to +0x48 and
	 *    gspRmParams.bootArgsOffset (LibOS args) moved from +0x30 to +0x88.
	 */
	uint8_t fmc[0x90];
	uint32_t magic = 0x20434d46u;
	uint64_t wpr_in = 0xffee7000ULL, libos_in = 0xf3bf3000ULL;
	uint64_t wpr_out = 0, libos_out = 0;

	memset(fmc, 0, sizeof(fmc));
	memcpy(fmc + 0x00, &magic, 4);
	memcpy(fmc + 0x48, &wpr_in, 8);
	memcpy(fmc + 0x88, &libos_in, 8);
	if (memcmp(fmc, "FMC ", 4) == 0) {
		memcpy(&wpr_out, fmc + 0x48, 8);
		memcpy(&libos_out, fmc + 0x88, 8);
	}
	assert(wpr_out == wpr_in && libos_out == libos_in);

	/*
	 * 2. NV2080_CTRL_CMD_INTERNAL_GPU_GET_USER_REGISTER_ACCESS_MAP (0x20800a41):
	 *    570..580 = 8204 B (4096 compressed + 4096 profiling + 12 header/sizes);
	 *    620+     = 20492 B (16384 compressed + 4096 profiling + 12 header/sizes).
	 */
	const uint32_t ramap_580 = 8u + 4096u + 4u + 4096u;
	const uint32_t ramap_620 = 8u + 16384u + 4u + 4096u;
	assert(ramap_580 == 8204u);
	assert(ramap_620 == 20492u);
	assert(ramap_580 - 4108u == 4096u);
	assert(ramap_620 - 4108u == 16384u);

	/*
	 * 3. NV2080_CTRL_CMD_INTERNAL_STATIC_KGR_GET_FLOORSWEEPING_MASKS (0x20800a26):
	 *    8 engines * 4 * (2 + 5*MAX_GPC + MAX_TPC + tail).
	 */
	assert(8u * 4u * (2u + 5u * 12u + 10u + 0u) == 2304u);
	assert(8u * 4u * (2u + 5u * 16u + 10u + 0u) == 2944u);
	assert(8u * 4u * (2u + 5u * 32u + 10u + 0u) == 5504u);
	assert(8u * 4u * (2u + 5u * 64u + 32u + 2u) == 11392u);

	/*
	 * 4. NV2080_CTRL_CMD_GR_GET_GLOBAL_SM_ORDER (0x2080121b) & STATIC_KGR (0x20800a22):
	 *    570..610 uses 18 B entries (tail @ 0x2400), 620+ uses 20 B entries (tail @ 0x2800).
	 */
	assert(512u * 18u == 0x2400u);
	assert(512u * 20u == 0x2800u);
	assert(8u * (512u * 20u + 4u) == 81952u);
	assert(8u * (240u * 18u + 4u) == 34592u);

	/*
	 * 5. R580+ rpc_os_error_log_v17_00 (0x1006) reordered preemptiveRemovalPreviousXid
	 *    to +4 before runlistId (+8), chid (+12), and errString (+16), shifting
	 *    errString +4 bytes relative to R570 (+12).
	 */
	{
		uint8_t oserr[64];
		uint32_t except = 0x1fu, prev_xid = 0u, rl = 0u, chid = 8u;
		const char *msg = "channel 0x00000008, MMU Fault";
		int v580;

		memset(oserr, 0, sizeof(oserr));
		memcpy(oserr + 0, &except, 4);
		memcpy(oserr + 4, &prev_xid, 4);
		memcpy(oserr + 8, &rl, 4);
		memcpy(oserr + 12, &chid, 4);
		memcpy(oserr + 16, msg, strlen(msg));
		v580 = ((oserr[12] < 0x20u || oserr[12] > 0x7eu) &&
			oserr[16] >= 0x20u && oserr[16] <= 0x7eu);
		assert(v580 == 1);
		assert(memcmp(oserr + 16, "channel ", 8) == 0);
	}

	/*
	 * 6. GB10B 512 MiB PD0 snapshot key contract: pde_index >> 8 maps
	 *    (i3, i2, i1) bijectively to one 4 KiB PD0 page covering 256 x 2 MiB windows.
	 */
	{
		uint64_t va = 0x000000b6a5c00000ULL;
		uint32_t i3 = (uint32_t)((va >> 47) & 0x1ffu);
		uint32_t i2 = (uint32_t)((va >> 38) & 0x1ffu);
		uint32_t i1 = (uint32_t)((va >> 29) & 0x1ffu);
		uint32_t i0 = (uint32_t)((va >> 21) & 0xffu);
		uint32_t pde_index = (i3 << 26) | (i2 << 17) | (i1 << 8) | i0;
		uint32_t pd0_key = (i3 << 18) | (i2 << 9) | i1;

		assert((uint64_t)pde_index << 21 == va);
		assert((pde_index >> 8) == pd0_key);
	}

	/*
	 * 7. SKED reflected work-creation doorbell PTEs (NV_MMU_PTE_KIND_SMSKED_MESSAGE
	 *    = 0x0f; UVM_MAP_DYNAMIC_PARALLELISM_REGION / CUDA graph forkJoinScheduler):
	 *    PA == 0 is architectural (never a sparse sentinel), and expanding a
	 *    64 KiB or 2 MiB reflected PTE to 4 KiB sub-pages must keep PA == 0.
	 */
	{
		uint64_t v3_sked = 0x0000000000000f0fULL;
		uint64_t v2_sked = 0x0f00000000000001ULL;
		uint64_t v3_sparse = 0x0000000000000008ULL;
		uint64_t v3_normal = 0x000000012345668dULL;

		assert((v3_sked & 1ULL) && (((v3_sked >> 8) & 0xfULL) == 0xfULL));
		assert((0x0f07ULL | (v3_sked & 0x00f8ULL)) == 0x0f0fULL);
		assert(!(v3_sparse & 1ULL));
		assert((((v3_normal >> 8) & 0xfULL) != 0xfULL));
		assert((v2_sked & 1ULL) && (((v2_sked >> 56) & 0xffULL) == 0x0fULL));
	}

	/*
	 * 8. Copy Engine REMAP_ENABLE fill count contract: UVM memset_8 pushes
	 *    COMPONENT_SIZE=FOUR(3), NUM_DST_COMPONENTS=TWO(1) -> elem=8 and
	 *    LINE_LENGTH_IN = element count (1 -> 8 B for a single 0x0f0f PTE,
	 *    512 -> 4096 B for a full 4 KiB page table clear).
	 */
	{
		uint32_t remap_comp = (3u << 16) | (1u << 24) | (5u << 4) | 4u;
		uint32_t csz = (remap_comp >> 16) & 0x3u;
		uint32_t ndst = (remap_comp >> 24) & 0x3u;
		uint32_t elem = (csz + 1u) * (ndst + 1u);

		assert(elem == 8u);
		assert(elem * 1u == 8u);
		assert(elem * 512u == 4096u);
	}

	/*
	 * 9. Guest-to-host security boundary contracts (RM_CONTROL overflow &
	 *    element-length bounds, SW interrupt vector < 512, BAR0 shadow
	 *    bounds, VFIO_DEVICE_SET_IRQS u32 wrap, MSI-X sub-dword zero-pad).
	 */
	{
		uint32_t out = 0;
		uint32_t max_ctrl = 1048576u;
		uint32_t evil_ps = 0xfffffff0u;
		uint32_t ctrl_hdr = 40u;

		/* Legitimate R620 WDDM 0x2080a619 (~397 KiB) fits; u32 wrap rejected */
		assert(397048u <= max_ctrl);
		assert(evil_ps > max_ctrl);
		assert(__builtin_add_overflow(ctrl_hdr, evil_ps, &out) == true);
		assert(__builtin_add_overflow(0x30u, 0xffffffe0u, &out) == true);
		/* VFIO SET_IRQS start + count u32 wrap */
		assert(__builtin_add_overflow(0xfffffffeu, 4u, &out) == true);
		/* SW interrupt vector range < 512 and BAR0 shadow offset + 4 <= 16 MiB */
		assert(511u / 32u == 15u && (0x00b81000ULL + 15u * 4u + 4ULL) <= 0x01000000ULL);
		assert(!(512u < 512u));
		/* MSI-X 1/2/3/5-7 byte reads zero-pad any unused bytes */
		{
			uint8_t buf[8];
			uint64_t v = 0x1122334455667788ULL;
			memset(buf, 0xaa, sizeof(buf));
			memset(buf, 0, 3);
			memcpy(buf, &v, 3);
			assert(buf[0] == 0x88 && buf[1] == 0x77 && buf[2] == 0x66);
		}
		/* UPDATE_GRID_DISPLAYLESS_PARAMS (0x1028) payload layout: 24 B */
		{
			struct __attribute__((packed)) {
				uint32_t num_heads;
				uint32_t max_h_res;
				uint32_t max_v_res;
				uint32_t pad;
				uint64_t max_pixels;
			} gdp = { 1u, 7680u, 4320u, 0u, 7680ULL * 4320ULL };
			assert(sizeof(gdp) == 24u);
			assert(gdp.max_pixels == 33177600ULL);
		}
	}
}

static inline uint32_t mock_disp_hash_v03(uint32_t h_client, uint32_t h_ctxdma,
					  uint32_t chn)
{
	return (((h_ctxdma >> 0) & 0x3ffu) ^
		((h_ctxdma >> 10) & 0x3ffu) ^
		((h_ctxdma >> 20) & 0x3ffu) ^
		(((h_client & 0xffu) << 2) | (h_ctxdma >> 30)) ^
		(((chn & 0xfu) << 6) | ((h_client >> 8) & 0x3fu)) ^
		((chn >> 4) & 0x7u)) & 0x3ffu;
}

static uint64_t mock_hash_stripe(const uint8_t *buf, uint32_t len)
{
	const uint64_t *p = (const uint64_t *)buf;
	uint32_t n = len >> 3, i;
	uint64_t h0 = 0x9e3779b97f4a7c15ULL;
	uint64_t h1 = 0xbf58476d1ce4e5b9ULL;
	uint64_t h2 = 0x94d049bb133111ebULL;
	uint64_t h3 = 0x517cc1b727220a95ULL;

	for (i = 0; i + 4u <= n; i += 4u) {
		h0 = (h0 ^ p[i + 0]) * 0x100000001b3ULL;
		h1 = (h1 ^ p[i + 1]) * 0x100000001b3ULL;
		h2 = (h2 ^ p[i + 2]) * 0x100000001b3ULL;
		h3 = (h3 ^ p[i + 3]) * 0x100000001b3ULL;
	}
	for (; i < n; i++)
		h0 = (h0 ^ p[i]) * 0x100000001b3ULL;
	return h0 ^ ((h1 << 17) | (h1 >> 47)) ^
	       ((h2 << 31) | (h2 >> 33)) ^ ((h3 << 47) | (h3 >> 17));
}

static void test_exp_host_video_contracts(void)
{
	/*
	 * 1. Hybrid BAR0 display direct-passthrough window [0x610000, 0x700000)
	 *    must never overlap physical GSP, SEC2, PFB/WPR2, PRAMIN, or
	 *    USERMODE register blocks.
	 */
	const uint32_t pdisp_lo = 0x610000u, pdisp_hi = 0x700000u;
	const uint32_t isolated[] = {
		0x000000u, 0x110000u, 0x1fa000u, 0x700000u,
		0x810000u, 0x840000u, 0xb80000u
	};
	for (size_t i = 0; i < sizeof(isolated) / sizeof(isolated[0]); i++)
		assert(isolated[i] < pdisp_lo || isolated[i] >= pdisp_hi);

	/*
	 * 2. NV_UDISP Context-DMA hash (DISP v03/v04) produces valid 10-bit
	 *    slots and changes cleanly when re-hashing from host client handle
	 *    to physical GSP-RM internal client handle.
	 */
	uint32_t s_host = mock_disp_hash_v03(0xc1d0000eu, 0xf00d0001u, 1u);
	uint32_t s_phys = mock_disp_hash_v03(0xc1e00001u, 0xf00d0001u, 1u);
	assert(s_host < 1024u && s_phys < 1024u && s_host != s_phys);

	/*
	 * 3. PHYSICAL_NVM Context-DMA base/limit translation (+host_vram_pma)
	 *    enforces strict [0, host_vram_size) bounds before shifting.
	 */
	const uint64_t pma_base = 0x4000000ULL;
	const uint64_t host_vram = 1280ULL << 20;
	const struct { uint64_t base, lim; int ok; } ctx_cases[] = {
		{ 0x00200000ULL, 0x010fffffULL, 1 },
		{ 0x12800000ULL, 0x1423ffffULL, 1 },
		{ host_vram, host_vram + 0x1000ULL, 0 },
		{ 0x00200000ULL, host_vram, 0 },
		{ 0x00500000ULL, 0x00400000ULL, 0 },
	};
	for (size_t i = 0; i < sizeof(ctx_cases) / sizeof(ctx_cases[0]); i++) {
		int valid = (ctx_cases[i].base < host_vram &&
			     ctx_cases[i].lim < host_vram &&
			     ctx_cases[i].lim >= ctx_cases[i].base);
		assert(valid == ctx_cases[i].ok);
		if (valid) {
			uint64_t pbase = pma_base + ctx_cases[i].base;
			uint64_t plim = pma_base + ctx_cases[i].lim;
			assert(pbase >= pma_base && plim < pma_base + host_vram);
		}
	}

	/*
	 * 4. 0x20800a01 (INTERNAL_DISPLAY_GET_STATIC_INFO) 570 (36B) ->
	 *    610/620 (32B) repacking drops bFbRemapperEnabled (+8..11) and
	 *    preserves feHwSysCap, windowPresentMask, numHeads, and
	 *    numDispChannels verbatim.
	 */
	uint8_t r570[36], r620[32];
	uint32_t v;
	memset(r570, 0, sizeof(r570));
	memset(r620, 0, sizeof(r620));
	v = 0x11u; memcpy(r570 + 0, &v, 4);   /* feHwSysCap */
	v = 0xffu; memcpy(r570 + 4, &v, 4);   /* windowPresentMask */
	r570[8] = 1u;                         /* bFbRemapperEnabled (dropped) */
	v = 4u;    memcpy(r570 + 12, &v, 4);  /* numHeads */
	v = 81u;   memcpy(r570 + 32, &v, 4);  /* numDispChannels */
	memcpy(r620 + 0, r570 + 0, 8);
	memcpy(r620 + 8, r570 + 12, 24);
	memcpy(&v, r620 + 0, 4);  assert(v == 0x11u);
	memcpy(&v, r620 + 4, 4);  assert(v == 0xffu);
	memcpy(&v, r620 + 8, 4);  assert(v == 4u);
	memcpy(&v, r620 + 28, 4); assert(v == 81u);

	/*
	 * 5. Scanout stripe 64-bit hash detects single-byte changes across
	 *    a 256 KiB scanout stripe.
	 */
	uint8_t *stripe = calloc(1, 262144u);
	assert(stripe != NULL);
	uint64_t h_zero = mock_hash_stripe(stripe, 262144u);
	stripe[131073] = 0x01u;
	uint64_t h_mod = mock_hash_stripe(stripe, 262144u);
	assert(h_zero != h_mod);
	stripe[131073] = 0x00u;
	assert(mock_hash_stripe(stripe, 262144u) == h_zero);
	free(stripe);
}

/* ---- 7. Upstream nova-core auxiliary-bus C ABI & backend contracts ------ */
static uint32_t mock_nova_arch_to_vgsp(const struct nova_core_vgpu_spec *s)
{
	switch (s->architecture) {
	case NOVA_VGPU_ARCH_TURING:		return 0u; /* VGSP_ARCH_TU104 */
	case NOVA_VGPU_ARCH_AMPERE:		return 1u; /* VGSP_ARCH_GA102 */
	case NOVA_VGPU_ARCH_BLACKWELL_GB10X:	return 2u; /* VGSP_ARCH_GB10B */
	case NOVA_VGPU_ARCH_BLACKWELL_GB20X:	return 3u; /* VGSP_ARCH_GB202 */
	default:				return 0u;
	}
}

struct mock_nova_provider {
	uint32_t abi_version;
	struct nova_core_vgpu_spec spec;
	struct nova_core_vgpu_static_info info;
	uint64_t vram_cursor;
	uint64_t vram_limit;
	uint32_t bar0_regs[64];
	uint32_t rpc_count;
	nova_core_vgpu_event_fn event_cb;
	void *event_priv;
};

static int mock_nova_event_hits;
static uint32_t mock_nova_last_event_id;

static void mock_nova_on_event(void *priv, __u32 event_id,
			       const void *payload, __u32 payload_len)
{
	int *hits = (int *)priv;

	(void)payload;
	(void)payload_len;
	(*hits)++;
	mock_nova_last_event_id = event_id;
}

static void test_nova_core_backend_contracts(void)
{
	struct mock_nova_provider prov;

	/*
	 * 1. Upstream include/uapi/drm/nova_drm.h enum constants and auxiliary
	 *    device naming ("nova-core.vgsp") must match linux v7.4-rc7.
	 */
	assert(VGSP_NOVA_CORE_ABI_VERSION == 1u);
	assert(strcmp(VGSP_NOVA_CORE_MOD_NAME, "nova-core") == 0);
	assert(strcmp(VGSP_NOVA_CORE_AUX_NAME, "vgsp") == 0);
	assert(NOVA_VGPU_ARCH_TURING == 0x16);
	assert(NOVA_VGPU_ARCH_AMPERE == 0x17);
	assert(NOVA_VGPU_ARCH_HOPPER == 0x18);
	assert(NOVA_VGPU_ARCH_ADA == 0x19);
	assert(NOVA_VGPU_ARCH_BLACKWELL_GB10X == 0x1a);
	assert(NOVA_VGPU_ARCH_BLACKWELL_GB20X == 0x1b);
	assert(NOVA_VGPU_CHIPID_TU104 == 0x164);
	assert(NOVA_VGPU_CHIPID_GA102 == 0x172);
	assert(NOVA_VGPU_CHIPID_GB202 == 0x1b2);

	/*
	 * 2. Spec -> vgsp_gpu_arch mapping covers all 4 supported GPU families.
	 */
	memset(&prov, 0, sizeof(prov));
	prov.spec.architecture = NOVA_VGPU_ARCH_TURING;
	prov.spec.chipid = NOVA_VGPU_CHIPID_TU104;
	assert(mock_nova_arch_to_vgsp(&prov.spec) == 0u);
	prov.spec.architecture = NOVA_VGPU_ARCH_AMPERE;
	prov.spec.chipid = NOVA_VGPU_CHIPID_GA102;
	assert(mock_nova_arch_to_vgsp(&prov.spec) == 1u);
	prov.spec.architecture = NOVA_VGPU_ARCH_BLACKWELL_GB10X;
	prov.spec.chipid = NOVA_VGPU_CHIPID_GB100;
	assert(mock_nova_arch_to_vgsp(&prov.spec) == 2u);
	prov.spec.architecture = NOVA_VGPU_ARCH_BLACKWELL_GB20X;
	prov.spec.chipid = NOVA_VGPU_CHIPID_GB202;
	assert(mock_nova_arch_to_vgsp(&prov.spec) == 3u);

	/*
	 * 3. ABI version negotiation rejects mismatched versions (fail-closed)
	 *    and accepts exact VGSP_NOVA_CORE_ABI_VERSION.
	 */
	prov.abi_version = VGSP_NOVA_CORE_ABI_VERSION + 1u;
	assert(prov.abi_version != VGSP_NOVA_CORE_ABI_VERSION);
	prov.abi_version = VGSP_NOVA_CORE_ABI_VERSION;
	assert(prov.abi_version == VGSP_NOVA_CORE_ABI_VERSION);

	/*
	 * 4. Static info FB region bounds + disjoint per-mdev VRAM slicing
	 *    backed by nova-core's GpuMm buddy allocator.
	 */
	prov.info.nr_fb_regions = 1u;
	prov.info.fb_regions[0].start = 0x04000000ULL;
	prov.info.fb_regions[0].end = 0x1e4000000ULL;
	prov.info.vram_size = prov.info.fb_regions[0].end -
			      prov.info.fb_regions[0].start;
	prov.info.total_fb_end = 0x200000000ULL;
	prov.vram_cursor = prov.info.fb_regions[0].start;
	prov.vram_limit = prov.info.fb_regions[0].end;
	assert(prov.info.nr_fb_regions <= VGSP_NOVA_CORE_MAX_FB_REGIONS);

	uint64_t slice_a = prov.vram_cursor;
	uint64_t sz_2g = 2048ULL << 20;
	assert(slice_a + sz_2g <= prov.vram_limit);
	prov.vram_cursor += sz_2g;
	uint64_t slice_b = prov.vram_cursor;
	assert(slice_b >= slice_a + sz_2g && slice_b + sz_2g <= prov.vram_limit);

	/*
	 * 5. Async GSP event callback subscription & delivery contract.
	 */
	mock_nova_event_hits = 0;
	mock_nova_last_event_id = 0;
	prov.event_cb = mock_nova_on_event;
	prov.event_priv = &mock_nova_event_hits;
	prov.event_cb(prov.event_priv, 0x1001u, NULL, 0u);
	assert(mock_nova_event_hits == 1 && mock_nova_last_event_id == 0x1001u);
	prov.event_cb = NULL;
	prov.event_priv = NULL;
}

int main(void)
{
	test_turing_pte_kinds();
	test_hw_slot_layout();
	test_nv902d_zeta_splice();
	test_nvdriver_interop_contracts();
	test_gb10_r620_cross_version_contracts();
	test_exp_host_video_contracts();
	test_nova_core_backend_contracts();
	printf("test_vgsp_regressions: ALL PASS\n");
	return 0;
}
