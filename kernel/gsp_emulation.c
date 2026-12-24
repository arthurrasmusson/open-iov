// SPDX-License-Identifier: GPL-2.0
/*
 * GSP Emulation Engine Implementation
 * Host-side GSP emulation thread that processes RPCs from guest via shared memory
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/mm.h>
#include <linux/dma-mapping.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>
#include <linux/list.h>
#include <linux/workqueue.h>
#include <linux/delay.h>
#include <linux/kthread.h>
#include <linux/sched.h>
#include <linux/ktime.h>
#include <linux/eventfd.h>
#include <asm/io.h>

#include "nvidia-vgpu-vfio.h"
#include "gsp_emulation.h"
#include "gsp_rm_emulation.h"
#include "vgsp_host_video.h"
#include "gsp_phys_verbatim.h"
#include "gsp_phys_gpu.h"
#include "gsp_rpc_client.h"
#include "bar_emulation.h"
#include "irq.h"
#include "memory.h"

/*
 * ============================================================
 * Constants
 * ============================================================
 */

#define GSP_EMU_DOORBELL_OFFSET     0x110C00
#define GSP_EMU_SHARED_MEM_OFFSET   0x1000
#define GSP_EMU_SHARED_MEM_SIZE     4096
#define GSP_EMU_MSIX_TABLE_OFFSET   0x2000
#define GSP_EMU_MSIX_PBA_OFFSET     0x3000
#define GSP_EMU_POLL_SLEEP_MIN_US   50
#define GSP_EMU_POLL_SLEEP_MAX_US   100

/*
 * ============================================================
 * Helper Functions
 * ============================================================
 */

static inline u32 gsp_emu_read_doorbell(struct gsp_emu_context *ctx)
{
	return readl(ctx->doorbell_reg);
}

static inline void gsp_emu_write_doorbell(struct gsp_emu_context *ctx, u32 val)
{
	writel(val, ctx->doorbell_reg);
}

static inline void gsp_emu_copy_request_from_shared(struct gsp_emu_context *ctx,
													 struct gsp_rpc_msg *req)
{
	memcpy(req, ctx->shared_mem_virt, sizeof(*req));
}

static inline void gsp_emu_copy_response_to_shared(struct gsp_emu_context *ctx,
													struct gsp_rpc_response *rsp)
{
	memcpy(ctx->shared_mem_virt + 0x80, rsp, sizeof(*rsp));
}

/*
 * ============================================================
 * GSP Falcon Boot-Watch (observability for physical GSP boot)
 * ============================================================
 */

/*
 * The guest's physical GSP boot (FWSEC -> Booter -> RISCV) pokes the GSP
 * falcon block via the mmap'd shadow, which the host cannot trap. Poll these
 * BAR0 offsets and log changes so the boot sequence is visible in host dmesg.
 */
static const struct {
	u32 offset;
	const char *name;
} gsp_emu_falcon_watch[GSP_EMU_FALCON_WATCH_COUNT] = {
	{ 0x110040, "GSP_MAILBOX0" },
	{ 0x110044, "GSP_MAILBOX1" },
	{ 0x110080, "GSP_FALCON_OS" },
	{ 0x110100, "GSP_CPUCTL" },
	{ 0x110180, "GSP_IMEMC" },
	{ 0x110184, "GSP_IMEMD" },
	{ 0x1101c0, "GSP_DMEMC" },
	{ 0x1101c4, "GSP_DMEMD" },
	{ 0x1103c0, "GSP_ENGINE" },
	{ 0x110c04, "GSP_QUEUE_HEAD1" },
	{ 0x110c08, "GSP_QUEUE_TAIL0" },
	{ 0x110c0c, "GSP_QUEUE_TAIL1" },
	{ 0x118128, "PGC6_PLM_GFW" },
	{ 0x118234, "PGC6_GFW_BOOT" },
	{ 0x1fa824, "WPR2_ADDR_LO" },
	{ 0x1fa828, "WPR2_ADDR_HI" },
	{ 0x001438, "VBIOS_SCRATCH_0E" },
	{ 0x840040, "SEC2_MAILBOX0" },
	{ 0x840100, "SEC2_CPUCTL" },
	{ 0x8403c0, "SEC2_ENGINE" },
};

static void gsp_emu_poll_falcon_watch(struct gsp_emu_context *ctx)
{
	int i;

	for (i = 0; i < GSP_EMU_FALCON_WATCH_COUNT; i++) {
		u32 val = readl(ctx->bar0_vaddr + gsp_emu_falcon_watch[i].offset);

		if (!ctx->falcon_watch_valid) {
			ctx->falcon_watch_last[i] = val;
			continue;
		}

		if (val != ctx->falcon_watch_last[i]) {
			nv_vgpu_info(ctx->vgpu, "FALCON %s (0x%x): 0x%08x -> 0x%08x",
				     gsp_emu_falcon_watch[i].name,
				     gsp_emu_falcon_watch[i].offset,
				     ctx->falcon_watch_last[i], val);
			ctx->falcon_watch_last[i] = val;
		}
	}
	ctx->falcon_watch_valid = true;
}

/*
 * ============================================================
 * Physical GSP Boot Emulation (FWSEC / Booter falcon auto-complete)
 * ============================================================
 */

/*
 * Register offsets + CPUCTL bits live in gsp_emulation.h (shared with
 * gsp_rm_emulation.c), as are gsp_emu_shadow_read32/write32.
 */

enum gsp_emu_boot_stage {
	GSP_BOOT_STAGE_IDLE = 0,	/* waiting for first kick (FWSEC) */
	GSP_BOOT_STAGE_FWSEC_DONE,	/* FWSEC FRTS completed */
	GSP_BOOT_STAGE_BOOTER_DONE,	/* Booter Load completed */
};

/*
 * gsp_emu_clear_boot_state - return the emulated GSP to a cold state.
 *
 * On real hardware, driver unload tears down WPR2 (Booter Unload) so the
 * next probe's _kgspBootGspRm WPR2-up check passes. Turing guests produce
 * no observable BAR0 writes on unload, so callers must trigger this on
 * indirect death signals (ENGINE reset, GSP-RM queue going stale).
 * Clears WPR2, RISCV active status and the falcon stage tracker, and
 * drops the parsed GSP-RM queue state.
 */
/*
 * gsp_emu_clear_boot_state - return the emulated GSP to a cold state.
 *
 * On real hardware, driver unload tears down WPR2 (Booter Unload) so the
 * next probe's _kgspBootGspRm WPR2-up check passes. Turing guests produce
 * no observable BAR0 writes on unload, so callers must trigger this on
 * indirect death signals (ENGINE reset, GSP-RM queue going stale).
 *
 * IMPORTANT: on the Booter-unload kick we clear the FALCON boot state
 * (WPR2/RISCV/stages) but PRESERVE the GSP-RM queue state. The driver
 * sends cleanup FREEs AFTER the Booter-unload kick; if we reset the queue
 * here, those frees time out (fn-10). The queue state is only cleared when
 * the queue is genuinely gone (garbage elements, insane writePtr, ENGINE
 * reset, or a new probe writing fresh libos args to MAILBOX0/1).
 */
void gsp_emu_clear_boot_state(struct gsp_emu_context *ctx, const char *reason)
{
	nv_vgpu_info(ctx->vgpu, "GSP-BOOT: clearing boot state (%s)", reason);

	gsp_emu_shadow_write32(ctx, GSP_EMU_REG_WPR2_ADDR_LO, 0);
	gsp_emu_shadow_write32(ctx, GSP_EMU_REG_WPR2_ADDR_HI, 0);
	gsp_emu_shadow_write32(ctx, GSP_EMU_REG_RISCV_STATUS, 0);
	if (ctx->vgpu && ctx->vgpu->arch == VGSP_ARCH_GB202)
		gsp_emu_shadow_write32(ctx, 0x111388u, 0x10u); /* RISCV_CPUCTL_HALTED */
	else if (ctx->vgpu && vgsp_arch_is_ga10x_or_ada(ctx->vgpu->arch))
		gsp_emu_shadow_write32(ctx, 0x111388u, 0);
	gsp_emu_shadow_write32(ctx, GSP_EMU_REG_GSP_MAILBOX0, 0);
	gsp_emu_shadow_write32(ctx, GSP_EMU_REG_GSP_MAILBOX1, 0);

	ctx->boot_stage = GSP_BOOT_STAGE_IDLE;
	ctx->flcn_kick_count = 0;

	/*
	 * Do NOT reset the GSP-RM queue state here - the driver is still
	 * sending cleanup frees on it. Only reset on genuine queue death
	 * (garbage elements, insane writePtr) or ENGINE reset.
	 */
}

/*
 * Do the physical L2 invalidate that a guest NV_UFLUSH_* / VF write asks for.
 * Returns nonzero when it did not complete.
 */
static int gsp_emu_l2_invalidate_for(u32 reg)
{
	switch (reg) {
	case GSP_EMU_REG_UFLUSH_L2_SYSMEM_INV:
	case GSP_EMU_REG_VF_L2_SYSMEM_INV:
	case GSP_EMU_REG_VF_L2_SYSMEM_INV_WIN:
		return gsp_phys_gpu_l2_invalidate(GSP_PHYS_L2_INVAL_SYSMEM,
						  true);
	case GSP_EMU_REG_UFLUSH_L2_PEERMEM_INV:
	case GSP_EMU_REG_VF_L2_PEERMEM_INV:
	case GSP_EMU_REG_VF_L2_PEERMEM_INV_WIN:
		return gsp_phys_gpu_l2_invalidate(GSP_PHYS_L2_INVAL_PEERMEM,
						  true);
	default:
		return 0;
	}
}

/*
 * gsp_emu_poll_boot - drive the guest's physical GSP boot to completion.
 *
 * The guest driver kicks falcon ucodes (FWSEC for FRTS, then Booter Load for
 * GSP-RM) by writing STARTCPU to the GSP falcon CPUCTL, then polls for HALTED
 * plus stage-specific result registers. The auto-boot waits (GFW) are already
 * satisfied by the state pre-set in nv_vgpu_bar_emul_init. Here we watch for
 * STARTCPU kicks and complete each stage so the guest believes its falcon
 * ucodes ran successfully.
 */
static void gsp_emu_poll_boot(struct gsp_emu_context *ctx)
{
	u32 gsp_cpuctl = gsp_emu_shadow_read32(ctx, GSP_EMU_REG_GSP_CPUCTL);
	u32 sec2_cpuctl = gsp_emu_shadow_read32(ctx, GSP_EMU_REG_SEC2_CPUCTL);
	u32 engine = gsp_emu_shadow_read32(ctx, GSP_EMU_REG_GSP_ENGINE);
	u32 sw_vector;

	/*
	 * Software-interrupt trigger: the driver writes a vector to
	 * CPU_INTR_LEAF_TRIGGER to fire it (the osVerifyInterrupts sanity
	 * test uses the doorbell vector). Set the pending bits in the LEAF
	 * and TOP interrupt-tree registers and inject MSI-X so the guest's
	 * ISR runs - without this the sanity test times out and
	 * osVerifySystemEnvironment fails, bailing RmInitAdapter.
	 */
	sw_vector = gsp_emu_shadow_read32(ctx, GSP_EMU_REG_CPU_INTR_LEAF_TRIGGER);
	if (sw_vector) {
		gsp_emu_shadow_write32(ctx, GSP_EMU_REG_CPU_INTR_LEAF_TRIGGER, 0);
		if (sw_vector < 512u) {
			u32 leaf_idx = sw_vector / 32u;
			u32 leaf_bit = sw_vector % 32u;
			u32 subtree  = sw_vector / 64u;
			u32 top_idx  = subtree / 32u;
			u32 top_bit  = subtree % 32u;
			u32 leaf_val = gsp_emu_shadow_read32(ctx,
					GSP_EMU_REG_CPU_INTR_LEAF_BASE + leaf_idx * 4u);
			u32 top_val  = gsp_emu_shadow_read32(ctx,
					GSP_EMU_REG_CPU_INTR_TOP_BASE + top_idx * 4u);

			gsp_emu_shadow_write32(ctx,
				GSP_EMU_REG_CPU_INTR_LEAF_BASE + leaf_idx * 4u,
				leaf_val | (1U << leaf_bit));
			gsp_emu_shadow_write32(ctx,
				GSP_EMU_REG_CPU_INTR_TOP_BASE + top_idx * 4u,
				top_val | (1U << top_bit));
			if (ctx->vgpu && ctx->vgpu->bar_emul_ctx) {
				struct nv_vgpu_bar_emul_ctx *bctx =
					ctx->vgpu->bar_emul_ctx;
				unsigned long flags;

				spin_lock_irqsave(&bctx->shadow_lock, flags);
				nv_vgpu_intr_view_sync_locked(bctx);
				spin_unlock_irqrestore(&bctx->shadow_lock, flags);
			}

			nv_vgpu_info(ctx->vgpu, "GSP-BOOT: SW interrupt vector %u -> LEAF[%u]|=0x%x TOP[%u]|=0x%x, MSI-X",
				     sw_vector, leaf_idx, 1U << leaf_bit, top_idx,
				     1U << top_bit);
			gsp_emu_inject_completion_interrupt(ctx, 0);
		}
	}

	if (vgsp_is_host_client(ctx->vgpu)) {
		u32 irqsclr = gsp_emu_shadow_read32(ctx,
						    GSP_EMU_REG_FALCON_IRQSCLR);

		if (irqsclr) {
			struct nv_vgpu_bar_emul_ctx *bctx =
				ctx->vgpu->bar_emul_ctx;
			unsigned long flags;
			u32 irqstat, gsp_vec, leaf_idx, leaf_bit;
			u32 subtree, top_idx, top_bit, lreg, treg;
			u32 lval, lpair, tval;

			if (bctx)
				spin_lock_irqsave(&bctx->shadow_lock, flags);
			gsp_emu_shadow_write32(ctx, GSP_EMU_REG_FALCON_IRQSCLR,
					       0);
			irqstat = gsp_emu_shadow_read32(
				ctx, GSP_EMU_REG_FALCON_IRQSTAT);
			irqstat &= ~irqsclr;
			if (!(irqstat & GSP_EMU_FALCON_IRQSTAT_SWGEN0)) {
				gsp_vec = (ctx->vgpu->stall_vec_gsp < 512u) ?
					  ctx->vgpu->stall_vec_gsp :
					  GSP_EMU_GSP_EVENT_VECTOR;
				leaf_idx = gsp_vec / 32u;
				leaf_bit = gsp_vec % 32u;
				subtree  = gsp_vec / 64u;
				top_idx  = subtree / 32u;
				top_bit  = subtree % 32u;
				lreg = GSP_EMU_REG_CPU_INTR_LEAF_BASE +
				       leaf_idx * 4u;
				lval = gsp_emu_shadow_read32(ctx, lreg) &
				       ~(1U << leaf_bit);
				gsp_emu_shadow_write32(ctx, lreg, lval);
				lpair = gsp_emu_shadow_read32(
					ctx, GSP_EMU_REG_CPU_INTR_LEAF_BASE +
					     (leaf_idx ^ 1u) * 4u);
				if (!lval && !lpair) {
					treg = GSP_EMU_REG_CPU_INTR_TOP_BASE +
					       top_idx * 4u;
					tval = gsp_emu_shadow_read32(ctx, treg) &
					       ~(1U << top_bit);
					gsp_emu_shadow_write32(ctx, treg, tval);
				}
				/* Order LEAF/TOP clear before IRQSTAT clear. */
				smp_wmb();
			}
			gsp_emu_shadow_write32(ctx, GSP_EMU_REG_FALCON_IRQSTAT,
					       irqstat);
			if (bctx)
				spin_unlock_irqrestore(&bctx->shadow_lock,
						       flags);
		}
	}

	/*
	 * GA10x falcon DMA auto-complete: the stock guest RM loads the
	 * FWSEC/Booter images with falcon DMA (s_dmaTransfer_GA102), writing
	 * DMATRFCMD (GSP 0x110118, SEC2 0x840118) per 256-byte block and
	 * then polling IDLE (bit 1). The falcon is emulated, so report every
	 * transfer as done (IDLE, queue not FULL); otherwise the poll times
	 * out and RmInitAdapter fails with 0x62:0x65.
	 */
	if (ctx->vgpu && vgsp_arch_is_ga10x_or_ada(ctx->vgpu->arch)) {
		static const u32 dmatrfcmd_regs[] = { 0x110118, 0x840118 };
		static const u32 bcr_ctrl_regs[] = { 0x111668, 0x841668 };
		unsigned int i;

		for (i = 0; i < ARRAY_SIZE(dmatrfcmd_regs); i++)
			if ((gsp_emu_shadow_read32(ctx, dmatrfcmd_regs[i]) &
			     0x3u) != 0x2u)
				gsp_emu_shadow_write32(ctx, dmatrfcmd_regs[i],
						       0x00000002);
		/*
		 * RISCV_BCR_CTRL (GSP 0x111668, SEC2 0x841668): a core
		 * select write (kflcnSwitchToFalcon_GA102 at driver unload)
		 * waits for VALID (bit 0); keep it set so the switch
		 * completes instead of timing out the teardown.
		 */
		for (i = 0; i < ARRAY_SIZE(bcr_ctrl_regs); i++) {
			u32 v = gsp_emu_shadow_read32(ctx, bcr_ctrl_regs[i]);

			if (!(v & 0x1u))
				gsp_emu_shadow_write32(ctx, bcr_ctrl_regs[i],
						       v | 0x1u);
		}
	}

	/*
	 * TLB invalidate auto-complete: the driver sets TRIGGER then spins
	 * polling for it to clear (kgmmuCheckPendingInvalidates_TU102 reads
	 * GPU_VREG_RD32(NV_VIRTUAL_FUNCTION_PRIV_MMU_INVALIDATE) =
	 * BAR0 + 0xB80000 + 0x30B0; the physical path uses the plain alias).
	 * Report instant completion or the driver soft-locks spinning inside
	 * osDevReadReg032.
	 */
	{
		static const u32 tlb_inv_regs[] = {
			GSP_EMU_REG_MMU_INVALIDATE,
			GSP_EMU_REG_MMU_INVALIDATE_WIN,
		};
		unsigned int i;

		for (i = 0; i < ARRAY_SIZE(tlb_inv_regs); i++) {
			u32 val = gsp_emu_shadow_read32(ctx, tlb_inv_regs[i]);
			u32 lo, hi;
			u64 pdb_gpa;
			bool pdb_sys, all_pdb;

			if (!(val & GSP_EMU_MMU_INVALIDATE_TRIGGER))
				continue;

			lo = gsp_emu_shadow_read32(ctx,
				i ? GSP_EMU_REG_MMU_INVALIDATE_PDB_WIN :
				    GSP_EMU_REG_MMU_INVALIDATE_PDB);
			hi = gsp_emu_shadow_read32(ctx,
				i ? GSP_EMU_REG_MMU_INVALIDATE_UPPER_PDB_WIN :
				    GSP_EMU_REG_MMU_INVALIDATE_UPPER_PDB);
			pdb_gpa = ((u64)(lo & 0xfffffff0U) << 8) |
				  ((u64)(hi & 0xfffffU) << 40);
			pdb_sys = !!(lo & (1U << 1));
			all_pdb = !!(val & (1U << 1));

			vgsp_host_sync_bar2_to_fb(ctx->vgpu);
			vgsp_host_sync_disp_inst_mem(ctx->vgpu);
			nv_vgpu_bar1_on_mmu_invalidate(ctx->vgpu, pdb_gpa,
						       pdb_sys, all_pdb, val);
			if (gsp_phys_verbatim_active()) {
				if (ctx->vgpu && !ctx->vgpu->is_wddm_guest &&
				    !all_pdb)
					nv_vgpu_bar1_unpin_for_gddr6(ctx->vgpu);
				gsp_phys_verbatim_on_mmu_invalidate(ctx->vgpu,
								    pdb_gpa,
								    pdb_sys,
								    all_pdb);
			}
			gsp_emu_shadow_write32(ctx, tlb_inv_regs[i],
					       val & ~GSP_EMU_MMU_INVALIDATE_TRIGGER);
			pr_info_ratelimited("vgsp-boot: MMU_INVALIDATE[0x%x] trigger auto-cleared (val=0x%x)\n",
					    tlb_inv_regs[i], val);
		}
	}

	/*
	 * L2 cache-op auto-complete: kmemsysDoCacheOp_GM107 writes PENDING
	 * (bit 0) into the NV_UFLUSH_* / VF L2 invalidate registers and spins
	 * until the polled bits read back 0 (FB flush, L2 sysmem/peermem
	 * invalidate, L2 clean, L2 flush-dirty, L2 wait-for-sys-reads). On
	 * Turing the sysmem/peermem invalidate registers go through the
	 * GPU_VREG_* window (BAR0 + 0xB80000 + NV_VIRTUAL_FUNCTION_PRIV_L2_*),
	 * so cover both the plain and windowed aliases. Guest work runs on the
	 * physical GPU, so a sysmem or peermem invalidate is done on its L2
	 * first (a no-op without a claimed GPU); then the registers are
	 * cleared. An invalidate that timed out leaves its register set: the
	 * guest keeps polling and a later pass tries again (after a timeout
	 * here the domain is polled again after 100 ms at the earliest; ring
	 * batches always poll and a success of theirs ends the wait).
	 */
	{
		static const u32 uflush_regs[] = {
			GSP_EMU_REG_UFLUSH_FB_FLUSH,
			GSP_EMU_REG_UFLUSH_L2_SYSMEM_INV,
			GSP_EMU_REG_UFLUSH_L2_PEERMEM_INV,
			GSP_EMU_REG_UFLUSH_L2_CLEAN_COMPTAGS,
			GSP_EMU_REG_UFLUSH_L2_FLUSH_DIRTY,
			GSP_EMU_REG_UFLUSH_L2_WAIT_SYS_READS,
			GSP_EMU_REG_VF_L2_SYSMEM_INV,
			GSP_EMU_REG_VF_L2_PEERMEM_INV,
			GSP_EMU_REG_VF_L2_SYSMEM_INV_WIN,
			GSP_EMU_REG_VF_L2_PEERMEM_INV_WIN,
		};
		unsigned int i;
		int ret;

		BUILD_BUG_ON(ARRAY_SIZE(uflush_regs) > 32);
		for (i = 0; i < ARRAY_SIZE(uflush_regs); i++) {
			u32 val = gsp_emu_shadow_read32(ctx,
							uflush_regs[i]);

			if (!val) {
				ctx->uflush_noted &= ~BIT(i);
				continue;
			}
			/*
			 * The guest may have changed PTEs: note it as soon as
			 * the request is seen (before the invalidate, which
			 * can take 10 ms), after a timed-out attempt (the
			 * guest may rewrite the register meanwhile) and right
			 * before the register clears.
			 */
			if (!(ctx->uflush_noted & BIT(i))) {
				gsp_phys_verbatim_note_pte_dirty();
				ctx->uflush_noted |= BIT(i);
			}
			ret = gsp_emu_l2_invalidate_for(uflush_regs[i]);
			if (ret) {
				if (ret != -EAGAIN)
					gsp_phys_verbatim_note_pte_dirty();
				continue;
			}
			if (uflush_regs[i] == GSP_EMU_REG_UFLUSH_FB_FLUSH &&
			    vgsp_is_host_client(ctx->vgpu)) {
				vgsp_host_sync_bar2_to_fb(ctx->vgpu);
				vgsp_host_sync_disp_inst_mem(ctx->vgpu);
			}
			/* Before the guest sees that the flush is complete. */
			if (vgsp_perf_defaults(ctx->vgpu))
				gsp_phys_verbatim_note_pte_flushed();
			gsp_emu_shadow_write32(ctx, uflush_regs[i], 0);
			if (!vgsp_perf_defaults(ctx->vgpu))
				gsp_phys_verbatim_note_pte_dirty();
			ctx->uflush_noted &= ~BIT(i);
			pr_info_ratelimited("vgsp-boot: UFLUSH[0x%x] 0x%x auto-cleared\n",
					    uflush_regs[i], val);
		}
	}

	/*
	 * CrashCat wayfinder suppression: if the GSP falcon's DEBUGINFO
	 * register holds a valid wayfinder-L0 signature (0xdead), the driver's
	 * kgspHealthCheck (run on every RPC drain) reads "reports" from
	 * garbage and loops forever in nv_open_q, which then can't poll RPCs
	 * (fn-10 FREE timeouts). Force it invalid - our emulated GSP has no
	 * crashcat reports to offer.
	 */
	{
		u32 wfl0 = gsp_emu_shadow_read32(ctx, GSP_EMU_REG_FALCON_DEBUGINFO);

		if ((wfl0 & 0xffff) == 0xdead) {
			gsp_emu_shadow_write32(ctx, GSP_EMU_REG_FALCON_DEBUGINFO, 0);
			nv_vgpu_info(ctx->vgpu, "GSP-BOOT: cleared CrashCat wayfinder (was 0x%x)",
				     wfl0);
		} else if (wfl0) {
			pr_info_ratelimited("vgsp-boot: DEBUGINFO nonzero (0x%x), not a wayfinder\n",
					    wfl0);
		}
	}

	/* Temporary: watch PCFG / link-cap mirror offsets for guest writes */
	{
		static const u32 watch[] = {
			0x000004, 0x000084, 0x880000, 0x880004, 0x880080,
			0x880084, 0x880088, 0x88008c, 0xb80084, 0xb88084,
			0xc08084,
		};
		static u32 last[ARRAY_SIZE(watch)];
		unsigned int i;

		for (i = 0; i < ARRAY_SIZE(watch); i++) {
			u32 v = gsp_emu_shadow_read32(ctx, watch[i]);

			if (v != last[i]) {
				nv_vgpu_info(ctx->vgpu, "GSP-BOOT: PCFG[0x%x] = 0x%x (was 0x%x)",
					     watch[i], v, last[i]);
				last[i] = v;
			}
		}
	}

	/*
	 * GSP ENGINE reset asserted -> falcon rebooted, restart stage tracking.
	 * Only clear WPR2/boot state once Booter has completed (GSP-RM active):
	 * Windows nvlddmkm.sys resets the GSP falcon between FWSEC_DONE and
	 * SEC2 Booter Load, and wiping WPR2_ADDR_LO/HI during that window races
	 * with Booter Load and causes intermittent cold-boot Code 43.
	 */
	if ((engine & 0x1) && ctx->boot_stage >= GSP_BOOT_STAGE_BOOTER_DONE) {
		nv_vgpu_info(ctx->vgpu, "GSP-BOOT: falcon reset, back to IDLE");
		/*
		 * ENGINE reset is a full GPU reset: the GSP-RM queue state is
		 * stale, reset it too.
		 */
		gsp_emu_clear_boot_state(ctx, "ENGINE reset");
		gsp_rm_emu_reset(ctx);
		return;
	}

	/*
	 * PRAMIN window translation: the guest programs NV_PBUS_BAR0_WINDOW
	 * (BAR0+0x1700) to select which vidmem page the PRAMIN window
	 * (BAR0+0x700000) maps to. On real hardware the PRAMIN window is a
	 * CPU aperture into vidmem at (BASE << 16) + offset. In our shadow
	 * the PRAMIN window is just part of the shadow buffer - it does NOT
	 * alias the emulated BAR1 (vidmem).
	 *
	 * The BAR2 verify test writes through the vBar2 aperture (PRAMIN)
	 * and reads back through the BAR0 window (also PRAMIN), expecting
	 * the same data. Both paths hit the same shadow location, so the
	 * test data IS consistent. We do NOT sync the PRAMIN window from
	 * the emulated BAR1 - the sync would overwrite the test data
	 * written by the driver through the vBar2 aperture.
	 *
	 * The BAR0_WINDOW_BASE register is captured for observability only.
	 */
	{
		u32 bar0_win = gsp_emu_shadow_read32(ctx, 0x1700);
		u32 base = bar0_win & 0xFFFFFF;
		u32 target = (bar0_win >> 24) & 0x3;

		if (!ctx->bar0_window_valid ||
		    base != ctx->bar0_window_base ||
		    target != ctx->bar0_window_target) {
			static u32 last_pramin_val;
			u32 pramin_val = gsp_emu_shadow_read32(ctx, 0x70e000);

			ctx->bar0_window_base = base;
			ctx->bar0_window_target = target;
			ctx->bar0_window_valid = true;
			nv_vgpu_info(ctx->vgpu,
				"GSP-BOOT: BAR0_WINDOW base=0x%x target=%u, PRAMIN[0xe000]=0x%08x (was 0x%08x)",
				base, target, pramin_val, last_pramin_val);
			last_pramin_val = pramin_val;
		}
	}

	/*
	 * Blackwell (GB10B SEC2-COT and GB202 FSP-COT): guest boots GSP via
	 * EMEM COT v2 (captured in bar_emulation.c). Read fmc_args.boot_args_offset
	 * (+0x30) from guest RAM here on the kthread (safe to sleep for vfio_dma_rw),
	 * publish libos_args_gpa, and kick gsp_rm_emu_on_gb10b_cot_done().
	 */
	if (ctx->vgpu && vgsp_arch_is_blackwell(ctx->vgpu->arch) &&
	    ctx->vgpu->bar_emul_ctx) {
		struct nv_vgpu_bar_emul_ctx *bctx = ctx->vgpu->bar_emul_ctx;

		if (READ_ONCE(bctx->gb10b_cot_pending)) {
			u64 fmc_gpa = bctx->gb10b_fmc_args_gpa;
			u8 fmc_buf[0x90];
			u64 libos_gpa = 0;
			int dret;

			WRITE_ONCE(bctx->gb10b_cot_pending, false);
			memset(fmc_buf, 0, sizeof(fmc_buf));
			dret = vgsp_is_host_client(ctx->vgpu) ?
				vgsp_host_mem_rw(fmc_gpa, fmc_buf, sizeof(fmc_buf), false) :
				vfio_dma_rw(&ctx->vgpu->vfio_dev, fmc_gpa,
					    fmc_buf, sizeof(fmc_buf), false);
			if (!dret) {
				u32 fmc_magic = 0;
				u64 wpr_gpa = 0;
				u8 wbuf[256];

				/*
				 * R620+ prepends a 0x40-byte magic/version header
				 * ("FMC " = 0x20434d46) and expands
				 * bootGspRmParams + reserved3 so gspRmDescOffset
				 * moves from +0x10 to +0x48 and
				 * gspRmParams.bootArgsOffset moves from +0x30
				 * to +0x88.
				 */
				memcpy(&fmc_magic, fmc_buf, 4);
				if (fmc_magic == 0x20434d46u) {
					memcpy(&wpr_gpa, fmc_buf + 0x48, 8);
					memcpy(&libos_gpa, fmc_buf + 0x88, 8);
				} else {
					memcpy(&wpr_gpa, fmc_buf + 0x10, 8);
					memcpy(&libos_gpa, fmc_buf + 0x30, 8);
				}
				nv_vgpu_info(ctx->vgpu,
					     "GB10B-BOOT: fmc_args@0x%llx magic=0x%08x wpr=0x%llx libos=0x%llx",
					     fmc_gpa, fmc_magic, wpr_gpa, libos_gpa);
				if (wpr_gpa &&
				    !(vgsp_is_host_client(ctx->vgpu) ?
				      vgsp_host_mem_rw(wpr_gpa, wbuf, sizeof(wbuf), false) :
				      vfio_dma_rw(&ctx->vgpu->vfio_dev, wpr_gpa,
						  wbuf, sizeof(wbuf), false))) {
					nv_vgpu_info(ctx->vgpu, "GB10B-BOOT: wprMeta[0..64]=%*phN", 64, wbuf);
					nv_vgpu_info(ctx->vgpu, "GB10B-BOOT: wprMeta[64..128]=%*phN", 64, wbuf + 64);
					nv_vgpu_info(ctx->vgpu, "GB10B-BOOT: wprMeta[128..192]=%*phN", 64, wbuf + 128);
					nv_vgpu_info(ctx->vgpu, "GB10B-BOOT: wprMeta[192..256]=%*phN", 64, wbuf + 192);
				}
				if (libos_gpa &&
				    !(vgsp_is_host_client(ctx->vgpu) ?
				      vgsp_host_mem_rw(libos_gpa, wbuf, sizeof(wbuf), false) :
				      vfio_dma_rw(&ctx->vgpu->vfio_dev, libos_gpa,
						  wbuf, sizeof(wbuf), false))) {
					u32 li;

					for (li = 0; li < 8; li++) {
						u64 id8 = 0, pa = 0, sz = 0;


						memcpy(&id8, wbuf + li * 32, 8);
						memcpy(&pa, wbuf + li * 32 + 8, 8);
						memcpy(&sz, wbuf + li * 32 + 16, 8);
						if (!id8 && !pa)
							break;
						nv_vgpu_info(ctx->vgpu,
							     "GB10B-BOOT: libos[%u] id8=0x%016llx pa=0x%llx sz=0x%llx kind=%u loc=%u",
							     li, id8, pa, sz, wbuf[li * 32 + 24], wbuf[li * 32 + 25]);
					}
				}
				gsp_rm_emu_reset(ctx);
				ctx->boot_stage = GSP_BOOT_STAGE_BOOTER_DONE;
				gsp_rm_emu_on_gb10b_cot_done(ctx, libos_gpa);
			} else {
				nv_vgpu_err(ctx->vgpu,
					    "GB10B-BOOT: vfio_dma_rw(fmc_args=0x%llx) failed: %d",
					    fmc_gpa, dret);
			}
			return;
		}
	}

	/*
	 * FWSEC kick on the GSP falcon (FRTS setup). Complete it:
	 * - CPUCTL: clear STARTCPU, set HALTED
	 * - VBIOS_SCRATCH[0x0E] FRTS_ERR_CODE = NONE (0)
	 * - WPR2_ADDR_HI != 0, WPR2_ADDR_LO = frtsOffset >> 0xc (in _VAL bits31:4)
	 */
	if ((gsp_cpuctl & GSP_EMU_CPUCTL_STARTCPU) &&
	    (ctx->boot_stage == GSP_BOOT_STAGE_IDLE ||
	     ctx->boot_stage == GSP_BOOT_STAGE_FWSEC_DONE)) {
		/*
		 * A fresh FWSEC kick means a new GSP boot: drop any GSP-RM
		 * queue state left from the previous probe (the driver has
		 * already torn down its old queue). Without this the next
		 * Booter completion would skip the chain re-parse
		 * (rm->parsed still set) and GspStatusQueueInit would time
		 * out on re-probe.
		 */
		gsp_rm_emu_reset(ctx);
		gsp_emu_shadow_write32(ctx, GSP_EMU_REG_VBIOS_SCRATCH_0E, 0);
		{
			u64 fb_sz = nv_vgpu_fb_emul_size(ctx->vgpu);
			u32 wpr2_hi = (fb_sz >= 0x200000ULL) ?
				      (u32)(((fb_sz - 0x100000ULL) >> 12) << 4) :
				      0x100000u;

			gsp_emu_shadow_write32(ctx, GSP_EMU_REG_WPR2_ADDR_HI,
					       wpr2_hi);
		}
		gsp_emu_shadow_write32(ctx, GSP_EMU_REG_WPR2_ADDR_LO,
				       ctx->wpr2_addr_lo);
		/*
		 * FWSEC leaves its status in MAILBOX0, 0 = success. The
		 * Windows driver presets 0xfe and checks it; the Linux driver
		 * leaves 0 there and ignores it.
		 */
		if (vgsp_has_cap(ctx->vgpu, VGSP_CAP_WINDOWS) &&
		    gsp_emu_shadow_read32(ctx, GSP_EMU_REG_GSP_MAILBOX0)) {
			nv_vgpu_info(ctx->vgpu, "GSP-BOOT: FWSEC status 0x%x in MAILBOX0 -> 0",
				     gsp_emu_shadow_read32(ctx, GSP_EMU_REG_GSP_MAILBOX0));
			gsp_emu_shadow_write32(ctx, GSP_EMU_REG_GSP_MAILBOX0, 0);
		}
		/*
		 * The Windows driver waits after FWSEC until VBIOS scratch 5
		 * holds what a real FWSEC leaves there (0x8000 on the card of
		 * the test). Take the word of the physical card.
		 */
		if (vgsp_has_cap(ctx->vgpu, VGSP_CAP_WINDOWS) &&
		    ctx->vgpu->bars[0].vaddr) {
			u32 v = readl((u8 __iomem *)ctx->vgpu->bars[0].vaddr +
				      GSP_EMU_REG_VBIOS_SCRATCH_05);

			if (v != 0xffffffffu)
				gsp_emu_shadow_write32(ctx,
						       GSP_EMU_REG_VBIOS_SCRATCH_05, v);
		}
		gsp_emu_shadow_write32(ctx, GSP_EMU_REG_GSP_CPUCTL,
				       GSP_EMU_CPUCTL_HALTED);
		ctx->boot_stage = GSP_BOOT_STAGE_FWSEC_DONE;
		ctx->flcn_kick_count++;
		nv_vgpu_info(ctx->vgpu, "GSP-BOOT: FWSEC kick completed (WPR2_LO=0x%x)", ctx->wpr2_addr_lo);
		return;
	}

	/*
	 * Booter Load kick on the SEC2 falcon (loads/authenticates the GSP-RM
	 * image and starts the GSP RISCV). Complete it:
	 * - SEC2 CPUCTL: clear STARTCPU, set HALTED
	 * - SEC2 MAILBOX0 = 0 (booter error code, 0 = success)
	 * - GSP RISCV_STATUS = ACTIVE (Booter started the RISCV;
	 *   kflcnIsRiscvActive passes)
	 */
	if ((sec2_cpuctl & GSP_EMU_CPUCTL_STARTCPU) &&
	    ctx->boot_stage == GSP_BOOT_STAGE_FWSEC_DONE &&
	    (gsp_emu_shadow_read32(ctx, GSP_EMU_REG_GSP_MAILBOX0) |
	     gsp_emu_shadow_read32(ctx, GSP_EMU_REG_GSP_MAILBOX0 + 4)) != 0) {
		gsp_emu_shadow_write32(ctx, GSP_EMU_REG_SEC2_MAILBOX0, 0);
		gsp_emu_shadow_write32(ctx, GSP_EMU_REG_RISCV_STATUS, 0x1);
		if (ctx->vgpu && vgsp_arch_is_ga10x_or_ada(ctx->vgpu->arch)) {
			gsp_emu_shadow_write32(ctx, 0x111388u, 0x80u); /* ACTIVE_STAT */
			gsp_emu_shadow_write32(ctx, 0x111668u,
				gsp_emu_shadow_read32(ctx, 0x111668u) | 0x1u);
		}
		gsp_emu_shadow_write32(ctx, GSP_EMU_REG_SEC2_CPUCTL,
				       GSP_EMU_CPUCTL_HALTED);
		ctx->boot_stage = GSP_BOOT_STAGE_BOOTER_DONE;
		ctx->flcn_kick_count++;
		nv_vgpu_info(ctx->vgpu, "GSP-BOOT: Booter kick completed, RISCV active");
		/*
		 * The driver has programmed the libos init args address into
		 * GSP MAILBOX0/1 by now; parse the queue chain, link the
		 * status queue and emit GSP_INIT_DONE.
		 */
		gsp_rm_emu_on_booter_done(ctx);
		return;
	}

	/*
	 * Any other STARTCPU kick (resume/unload/etc.): complete it.
	 * SEC2 kicks report their ucode result in SEC2_MAILBOX0 (0=success) -
	 * e.g. Booter Unload during GPU shutdown. Without clearing it the
	 * driver reads a stale/garbage error code (0xff) and the unload
	 * fails, killing the subsequent re-init. A SEC2 kick with zero
	 * GSP_MAILBOX0/1 (or after a completed boot) is a Booter Unload:
	 * drop the boot state (GSP no longer active, queue dead). Clear boot
	 * state FIRST so WPR2 is already down when the driver sees
	 * CPUCTL=HALTED and checks kgspIsWpr2Up (avoids "Booter Unload:
	 * WPR2 is still up").
	 */
	if (gsp_cpuctl & GSP_EMU_CPUCTL_STARTCPU)
		gsp_emu_shadow_write32(ctx, GSP_EMU_REG_GSP_CPUCTL,
				       GSP_EMU_CPUCTL_HALTED);
	if (sec2_cpuctl & GSP_EMU_CPUCTL_STARTCPU) {
		bool unload = ctx->vgpu &&
			      vgsp_arch_is_ga10x_or_ada(ctx->vgpu->arch) &&
			      ctx->boot_stage == GSP_BOOT_STAGE_BOOTER_DONE;

		if (ctx->boot_stage >= GSP_BOOT_STAGE_FWSEC_DONE)
			gsp_emu_clear_boot_state(ctx, "Booter unload/reload kick");
		/*
		 * GA10x: the guest frees its queues and channel buffers once
		 * it sees HALTED, so stop using them before that. The slow part
		 * of the reset (framebuffer scrub) runs after the guest is
		 * released; the guest allows the kick only a few seconds.
		 */
		if (unload)
			gsp_rm_emu_stop(ctx);
		gsp_emu_shadow_write32(ctx, GSP_EMU_REG_SEC2_MAILBOX0, 0);
		gsp_emu_shadow_write32(ctx, GSP_EMU_REG_SEC2_CPUCTL,
				       GSP_EMU_CPUCTL_HALTED);
		if (unload)
			gsp_rm_emu_reset(ctx);
	}
}

/*
 * ============================================================
 * RPC Processing
 * ============================================================
 */

static int gsp_emu_dispatch_rpc(struct gsp_emu_context *ctx,
								 struct gsp_rpc_msg *req,
								 struct gsp_rpc_response *rsp)
{
	int ret = 0;
	ktime_t start = ktime_get();

	memset(rsp, 0, sizeof(*rsp));
	rsp->type = req->type;
	rsp->seq_id = req->seq_id;

	switch (req->type) {
	case GSP_RPC_ALLOC: {
		struct gsp_alloc_req *areq = (struct gsp_alloc_req *)req->payload;
		struct gsp_alloc_rsp arsp = {0};
		u64 gpu_va = 0, handle = 0, actual_size = 0;

		ret = gsp_rpc_alloc(ctx->rpc_client,
							areq->size, areq->alignment, areq->mem_type,
							areq->flags, areq->addr_hint, areq->pid,
							&gpu_va, &handle, &actual_size);
		if (!ret) {
			arsp.gpu_va = gpu_va;
			arsp.handle = handle;
			arsp.size = actual_size;
			memcpy(rsp->result, &arsp, sizeof(arsp));
		}
		break;
	}

	case GSP_RPC_FREE: {

		u64 handle = req->payload[0];
		ret = gsp_rpc_free(ctx->rpc_client, handle);
		break;
	}

	case GSP_RPC_MAP: {
		struct gsp_map_req *mreq = (struct gsp_map_req *)req->payload;
		struct gsp_map_rsp mrsp = {0};
		u64 mapped_va = 0;

		ret = gsp_rpc_map(ctx->rpc_client,
						  mreq->handle, mreq->gpu_va, mreq->size,
						  mreq->prot, mreq->flags, mreq->offset,
						  &mapped_va);
		if (!ret) {
			mrsp.gpu_va = mapped_va;
			memcpy(rsp->result, &mrsp, sizeof(mrsp));
		}
		break;
	}

	case GSP_RPC_UNMAP: {
		u64 handle = req->payload[0];
		u64 gpu_va = req->payload[1];

		u64 size = req->payload[2];
		ret = gsp_rpc_unmap(ctx->rpc_client, handle, gpu_va, size);
		break;
	}

	case GSP_RPC_PIN: {
		struct gsp_pin_req *preq = (struct gsp_pin_req *)req->payload;
		struct gsp_pin_rsp prsp = {0};
		u64 dma_addr = 0;
		u32 num_pages = 0;

		ret = gsp_rpc_pin(ctx->rpc_client,
						  preq->handle, preq->offset, preq->size,
						  preq->flags, &dma_addr, &num_pages);
		if (!ret) {
			prsp.dma_addr = dma_addr;
			prsp.num_pages = num_pages;
			memcpy(rsp->result, &prsp, sizeof(prsp));
		}
		break;
	}

	case GSP_RPC_UNPIN: {
		u64 handle = req->payload[0];
		u64 offset = req->payload[1];

		u64 size = req->payload[2];
		ret = gsp_rpc_unpin(ctx->rpc_client, handle, offset, size);
		break;
	}

	case GSP_RPC_SCHEDULE: {

		struct gsp_sched_req *sreq = (struct gsp_sched_req *)req->payload;
		ret = gsp_rpc_schedule(ctx->rpc_client,
							   sreq->work_handle, sreq->callback, sreq->arg,
							   sreq->priority, sreq->flags);
		break;
	}

	case GSP_RPC_YIELD: {
		ret = gsp_rpc_yield(ctx->rpc_client);
		break;
	}

	case GSP_RPC_NOTIFY: {
		/* NOTIFY is handled via registration, not direct RPC */
		nv_vgpu_info(ctx->vgpu, "NOTIFY RPC received (type=0x%x)", req->subcmd);
		ret = 0;
		break;
	}

	case GSP_RPC_BAR_TRAP: {
		struct gsp_bar_trap_req *breq = (struct gsp_bar_trap_req *)req->payload;
		struct gsp_bar_trap_rsp brsp = {0};
		u64 ret_value = 0;

		ret = gsp_rpc_bar_trap(ctx->rpc_client,
							   breq->bar_addr, breq->access_type, breq->size,
							   breq->value, breq->bar_num, &ret_value);
		if (!ret) {
			brsp.value = ret_value;
			brsp.handled = 1;
			memcpy(rsp->result, &brsp, sizeof(brsp));
		}
		break;
	}

	case GSP_RPC_MIGRATE: {
		struct gsp_migrate_req *mreq = (struct gsp_migrate_req *)req->payload;
		struct gsp_migrate_rsp mrsp = {0};
		u64 checkpoint = 0;

		if (mreq->flags == GSP_MIGRATE_SUBCMD_SAVE) {
			ret = gsp_rpc_migrate_save(ctx->rpc_client,
									   mreq->src_gpu_id, mreq->dst_gpu_id,
									   mreq->memory_bitmap, mreq->page_table_ptr,
									   &checkpoint);
			if (!ret) {
				mrsp.checkpoint = checkpoint;
				memcpy(rsp->result, &mrsp, sizeof(mrsp));
			}
		} else if (mreq->flags == GSP_MIGRATE_SUBCMD_RESTORE) {
			ret = gsp_rpc_migrate_restore(ctx->rpc_client,
										  mreq->src_gpu_id, mreq->dst_gpu_id,
										  mreq->memory_bitmap, mreq->page_table_ptr,
										  mreq->context);
		}
		break;
	}

	case GSP_RPC_DEBUG: {
		nv_vgpu_info(ctx->vgpu, "DEBUG RPC received (seq=%u)", req->seq_id);
		ret = 0;
		break;
	}

	default:
		nv_vgpu_warn(ctx->vgpu, "Unknown RPC type: 0x%x", req->type);
		rsp->status = -ENOTSUPP;
		ret = -ENOTSUPP;
		break;
	}

	if (ret)
		rsp->status = ret;

	ctx->total_latency_ns += ktime_to_ns(ktime_sub(ktime_get(), start));
	return ret;
}

/*
 * ============================================================
 * MSI-X Interrupt Injection
 * ============================================================
 */

void gsp_emu_inject_completion_interrupt(struct gsp_emu_context *ctx, u32 seq_id)
{
	/* Write to MSI-X PBA (BAR0+0x3000 on TU104, BAR0+0xba0000 on GB10B) */
	if (ctx->bar0_vaddr) {
		u32 pba_off = (ctx->vgpu && ctx->vgpu->is_gb10b) ? 0x00ba0000u :
					  GSP_EMU_MSIX_PBA_OFFSET;

		u32 *pba = (u32 *)(ctx->bar0_vaddr + pba_off);
		writel(1, pba); /* Set pending bit for vector 0 */
	}

	if (vgsp_is_host_client(ctx->vgpu)) {
		vgsp_host_inject_irq(ctx->vgpu);
		return;
	}

	/*
	 * Look up the vector-0 trigger LIVE: QEMU wires eventfds via
	 * VFIO_DEVICE_SET_IRQS after gsp_emu_init runs, so an init-time copy
	 * would be stale (NULL).
	 */
	if (ctx->vgpu)
		nv_vgpu_trigger_signal(ctx->vgpu, 0);
}

/*
 * Raise the GSP engine event interrupt.
 *
 * Mirrors what a real GSP-RM does when it queues an event for the host:
 *   - program the RISC-V interrupt mask/destination so SWGEN0 is routed to
 *     the CPU (read-only to the guest; the GSP firmware owns them),
 *   - set SWGEN0 in the falcon IRQSTAT,
 *   - latch the GSP stall vector (155) in the host CPU interrupt tree:
 *     LEAF[4] bit 27 and TOP[0] bit 2 (UVM_SHARED subtree 2),
 *   - signal MSI-X.
 *
 * Without the leaf bit the guest's primary ISR returns IRQ_NONE and the
 * threaded handler (kgspService_TU102 -> kgspRpcRecvEvents -> nv_post_event)
 * never runs, so a client blocked in poll() on /dev/nvidia0 (a GLX swap)
 * waits forever even though the event is sitting in the status queue.
 */
void gsp_emu_raise_gsp_event_irq(struct gsp_emu_context *ctx)
{
	struct nv_vgpu_device *vgpu;
	struct nv_vgpu_bar_emul_ctx *bctx;
	unsigned long flags;
	u32 reg, val, gsp_vec;
	u32 leaf_idx, leaf_bit, subtree, top_idx, top_bit;
	bool is_ga102_plus;

	if (!ctx || !ctx->bar0_vaddr)
		return;

	vgpu = ctx->vgpu;
	gsp_vec = (vgpu && vgpu->stall_vec_gsp < 512u) ?
		  vgpu->stall_vec_gsp : GSP_EMU_GSP_EVENT_VECTOR;
	leaf_idx = gsp_vec / 32u;
	leaf_bit = gsp_vec % 32u;
	subtree  = gsp_vec / 64u;
	top_idx  = subtree / 32u;
	top_bit  = subtree % 32u;
	is_ga102_plus = vgpu && vgpu->arch != VGSP_ARCH_TU104;

	bctx = vgpu ? vgpu->bar_emul_ctx : NULL;
	if (bctx)
		spin_lock_irqsave(&bctx->shadow_lock, flags);

	/*
	 * IRQMASK / IRQDEST: route SWGEN0 to the CPU (idempotent).
	 * TU104 uses 0x1112b4/0x1112b8; GA102/GB202/GB10B moved them to
	 * 0x111528/0x11152c (kflcnRiscvReadIntrStatus_GA102). Without the
	 * GA102+ registers, guest kgspService_TU102 reads 0 and spams
	 * "KGSP service called when no KGSP interrupt pending".
	 */
	reg = is_ga102_plus ? GSP_EMU_REG_RISCV_IRQMASK_GA102 :
			      GSP_EMU_REG_RISCV_IRQMASK;
	val = gsp_emu_shadow_read32(ctx, reg);
	if (!(val & GSP_EMU_FALCON_IRQSTAT_SWGEN0))
		gsp_emu_shadow_write32(ctx, reg,
				       val | GSP_EMU_FALCON_IRQSTAT_SWGEN0);
	reg = is_ga102_plus ? GSP_EMU_REG_RISCV_IRQDEST_GA102 :
			      GSP_EMU_REG_RISCV_IRQDEST;
	val = gsp_emu_shadow_read32(ctx, reg);
	if (!(val & GSP_EMU_FALCON_IRQSTAT_SWGEN0))
		gsp_emu_shadow_write32(ctx, reg,
				       val | GSP_EMU_FALCON_IRQSTAT_SWGEN0);

	/* Pending source: SWGEN0. */
	reg = GSP_EMU_REG_FALCON_IRQSTAT;
	val = gsp_emu_shadow_read32(ctx, reg);
	gsp_emu_shadow_write32(ctx, reg,
			       val | GSP_EMU_FALCON_IRQSTAT_SWGEN0);

	/* CPU interrupt tree: LEAF[leaf_idx] |= bit, TOP[top_idx] |= bit. */
	reg = GSP_EMU_REG_CPU_INTR_LEAF_BASE + leaf_idx * 4;
	val = gsp_emu_shadow_read32(ctx, reg);
	gsp_emu_shadow_write32(ctx, reg, val | (1U << leaf_bit));
	reg = GSP_EMU_REG_CPU_INTR_TOP_BASE + top_idx * 4;
	val = gsp_emu_shadow_read32(ctx, reg);
	gsp_emu_shadow_write32(ctx, reg, val | (1U << top_bit));
	nv_vgpu_intr_view_sync_locked(bctx);

	if (bctx)
		spin_unlock_irqrestore(&bctx->shadow_lock, flags);

	gsp_emu_inject_completion_interrupt(ctx, 0);
}

void gsp_emu_raise_nonstall_irq(struct gsp_emu_context *ctx, u32 vector)
{
	struct nv_vgpu_bar_emul_ctx *bctx;
	unsigned long flags;
	u32 leaf_idx, leaf_bit, subtree, top_idx, top_bit;
	u32 leaf_off, top_off, leaf_en_off, top_en_off;
	u32 leaf_en, top_en;
	bool fire = true;

	if (!ctx || !ctx->bar0_vaddr || vector >= 512u)
		return;

	leaf_idx = vector / 32u;
	leaf_bit = vector % 32u;
	subtree  = vector / 64u;
	top_idx  = subtree / 32u;
	top_bit  = subtree % 32u;
	leaf_off = GSP_EMU_REG_CPU_INTR_LEAF_BASE + leaf_idx * 4u;
	top_off  = GSP_EMU_REG_CPU_INTR_TOP_BASE + top_idx * 4u;
	leaf_en_off = (GSP_EMU_REG_FULL_PHYS_OFFSET + 0x1200u) + leaf_idx * 4u;
	top_en_off  = (GSP_EMU_REG_FULL_PHYS_OFFSET + 0x1608u) + top_idx * 4u;

	bctx = ctx->vgpu ? ctx->vgpu->bar_emul_ctx : NULL;
	if (bctx)
		spin_lock_irqsave(&bctx->shadow_lock, flags);

	{
		u32 leaf_before = gsp_emu_shadow_read32(ctx, leaf_off);
		u32 top_before  = gsp_emu_shadow_read32(ctx, top_off);

		leaf_en = gsp_emu_shadow_read32(ctx, leaf_en_off);
		top_en  = gsp_emu_shadow_read32(ctx, top_en_off);

		gsp_emu_shadow_write32(ctx, leaf_off,
				       leaf_before | (1U << leaf_bit));
		gsp_emu_shadow_write32(ctx, top_off,
				       top_before | (1U << top_bit));

		if (ctx->vgpu && !ctx->vgpu->is_wddm_guest) {
			fire = !!(leaf_en & (1U << leaf_bit)) &&
			       !!(top_en & (1U << top_bit));
		}
		if (ctx->vgpu && ctx->vgpu->is_wddm_guest) {
			static u32 wddm_gr_log, wddm_ce_log;
			bool do_log = (vector == 0) ? (wddm_gr_log++ < 8u) :
						      (wddm_ce_log++ < 6u);

			if (do_log)
				pr_info("vgsp-irq: wddm non-stall vec=%u leaf[%u]=0x%x(en=0x%x) top[%u]=0x%x(en=0x%x) irq0=%d irq1=%d\n",
					vector, leaf_idx, leaf_before, leaf_en,
					top_idx, top_before, top_en,
					!!ctx->vgpu->irqs[0].trigger,
					!!ctx->vgpu->irqs[1].trigger);
		}
	}

	nv_vgpu_intr_view_sync_locked(bctx);
	if (bctx)
		spin_unlock_irqrestore(&bctx->shadow_lock, flags);

	if (fire) {
		static bool logged_once;

		if (!logged_once) {
			logged_once = true;
			nv_vgpu_info(ctx->vgpu,
				     "vgsp-irq: non-stall vector %u active (LEAF[%u] bit %u TOP[%u] bit %u)",
				     vector, leaf_idx, leaf_bit, top_idx,
				     top_bit);
		}
		gsp_emu_inject_completion_interrupt(ctx, 0);
	}
}

/*
 * ============================================================
 * Emulation Thread
 * ============================================================
 */

/*
 * Advance the emulated GPU PTIMER (NV_PTIMER_TIME_0/1 at BAR0 0x9400/0x9410).
 *
 * The guest's nvidia.ko RM uses this register as its time source for timed
 * waits (e.g. _nv015102rm -> _nv018147rm -> _nv018351rm). BAR0 is a plain
 * host shadow mapped to the guest, so nothing advances these registers by
 * default: every RM deadline becomes unreachable and the DDX/GL client
 * spins forever inside the driver (observed as an Xorg hang at GDI/window
 * creation). Seed from the existing value to keep time continuous, then
 * advance by the host monotonic clock.
 */
static void gsp_emu_tick_ptimer(struct gsp_emu_context *ctx)
{
	u64 now, val;

	if (!ctx->bar0_vaddr)
		return;

	now = ktime_get_ns();
	if (!ctx->ptimer_seeded) {
		u32 lo = gsp_emu_shadow_read32(ctx, 0x9400);
		u32 hi = gsp_emu_shadow_read32(ctx, 0x9410);

		ctx->ptimer_base = ((u64)hi << 32) | lo;
		ctx->ptimer_t0 = now;
		ctx->ptimer_seeded = true;
	}

	val = ctx->ptimer_base + (now - ctx->ptimer_t0);
	gsp_emu_shadow_write32(ctx, 0x9400, (u32)val & ~0x1fu);
	gsp_emu_shadow_write32(ctx, 0x9410, (u32)(val >> 32));
	/*
	 * NV_USERMODE_TIME_0/1 (0xbb0080/0xbb0084) show the same clock. The
	 * Windows driver waits on it; it stayed 0, so its waits never ended.
	 * TIME_0 bits 4:0 read as 0, as on the hardware. One aligned 64-bit
	 * store, so a reader never sees a new high word with an old low word
	 * when the low word wraps.
	 */
	if (vgsp_has_cap(ctx->vgpu, VGSP_CAP_WINDOWS) &&
	    ctx->bar0_size >= 0xbb0088) {
		writeq(val & ~0x1fULL, ctx->bar0_vaddr + 0xbb0080);
	} else if (ctx->vgpu && ctx->vgpu->is_gb10b) {
		gsp_emu_shadow_write32(ctx, 0xbb0080, (u32)val & ~0x1fu);
		gsp_emu_shadow_write32(ctx, 0xbb0084, (u32)(val >> 32));
	}
}

static void gsp_emu_sleep_us(struct gsp_emu_context *ctx,
			     unsigned long lo_us, unsigned long hi_us)
{
	ktime_t exp = ktime_set(0, (s64)lo_us * 1000LL);
	u64 delta = (hi_us > lo_us) ? (u64)(hi_us - lo_us) * 1000ULL : 0ULL;

	set_current_state(TASK_INTERRUPTIBLE);
	if (!atomic_xchg(&ctx->wake_pending, 0) && !kthread_should_stop())
		schedule_hrtimeout_range(&exp, delta, HRTIMER_MODE_REL);
	__set_current_state(TASK_RUNNING);
}

void gsp_emu_wake(struct gsp_emu_context *ctx)
{
	unsigned long flags;

	if (!ctx)
		return;
	spin_lock_irqsave(&ctx->lock, flags);
	if (!ctx->stopping && ctx->thread) {
		atomic_set(&ctx->wake_pending, 1);
		WRITE_ONCE(ctx->poll_count, 0);
		WRITE_ONCE(ctx->gb10b_last_rm_ns, ktime_get_ns());
		wake_up_process(ctx->thread);
	}
	spin_unlock_irqrestore(&ctx->lock, flags);
}

static int gsp_emu_thread_fn(void *data)
{
	struct gsp_emu_context *ctx = data;
	struct gsp_rpc_msg req;
	struct gsp_rpc_response rsp;
	u32 doorbell_val;
	int ret;

	nv_vgpu_info(ctx->vgpu, "GSP emulation thread started");

	while (!kthread_should_stop()) {
		/* Keep the guest-visible GPU timer advancing (RM timed waits) */
		gsp_emu_tick_ptimer(ctx);

		/*
		 * Read doorbell (skip legacy PV doorbell on Blackwell and whenever the
		 * GSP-RM msgq is active, since 0x110c00 is NV_PGSP_QUEUE_HEAD(0) in MSGQ v2.0).
		 */
		doorbell_val = ((ctx->vgpu && vgsp_arch_is_blackwell(ctx->vgpu->arch)) ||
						(ctx->rm_emu && ctx->rm_emu->parsed)) ? 0 :
					   gsp_emu_read_doorbell(ctx);

		/* Watch GSP falcon boot registers (physical GSP boot tracing only) */
		if (!(ctx->rm_emu && ctx->rm_emu->parsed))
			gsp_emu_poll_falcon_watch(ctx);

		/* Drive the guest's physical GSP boot to completion */
		gsp_emu_poll_boot(ctx);

		/* Forward physical NV_PDISP VBlank/AWAKEN IRQs & sync disp inst_mem */
		if (vgsp_is_host_client(ctx->vgpu)) {
			vgsp_host_poll_vblank(ctx->vgpu);
			vgsp_host_poll_disp_events(ctx->vgpu);
			if (ctx->poll_count == 0)
				vgsp_host_sync_disp_inst_mem(ctx->vgpu);
		}

		/* GSP-RM msgq emulation (physical path: sysmem cmd/status queues) */
		bool rm_handled = gsp_rm_emu_poll(ctx);

		if (doorbell_val != 0) {
			/* ACK doorbell immediately */
			gsp_emu_write_doorbell(ctx, 0);

			/* Copy request from shared memory */
			gsp_emu_copy_request_from_shared(ctx, &req);

			/* Validate sequence ID */
			if (req.seq_id == 0) {
				nv_vgpu_warn(ctx->vgpu, "Invalid seq_id=0, ignoring RPC");
				continue;
			}

			/* Process RPC */
			ret = gsp_emu_dispatch_rpc(ctx, &req, &rsp);

			/* Write response to shared memory */
			gsp_emu_copy_response_to_shared(ctx, &rsp);

			/* Inject completion interrupt */
			gsp_emu_inject_completion_interrupt(ctx, req.seq_id);

			if (ret)
				ctx->failed_rpcs++;
			else
				ctx->processed_rpcs++;
		} else {
			/* Adaptive polling: busy-wait only while bursts are active, then sleep */
			if (rm_handled) {
				ctx->poll_count = 0;
				ctx->gb10b_last_rm_ns = ktime_get_ns();
			} else if (ctx->poll_count < GSP_EMU_POLL_BUSY_US) {
				udelay(1);
				ctx->poll_count++;
			} else if (ctx->vgpu &&
				   (vgsp_arch_is_blackwell(ctx->vgpu->arch) ||
				    vgsp_exact_channels(ctx->vgpu) ||
				    vgsp_perf_defaults(ctx->vgpu) ||
				    vgsp_is_host_client(ctx->vgpu))) {
				if (ktime_get_ns() - READ_ONCE(ctx->gb10b_last_rm_ns) <
				    50000000ULL)
					gsp_emu_sleep_us(ctx, 50, 150);
				else if (vgsp_is_host_client(ctx->vgpu))
					gsp_emu_sleep_us(ctx, 150, 300);
				else
					gsp_emu_sleep_us(ctx, 500, 1000);
			} else {
				/* Use interruptible sleep so kthread_stop can wake us */
				schedule_timeout_interruptible(usecs_to_jiffies(GSP_EMU_POLL_SLEEP_MAX_US));
				ctx->poll_count = 0;
			}
		}
	}

	nv_vgpu_info(ctx->vgpu, "GSP emulation thread stopped (processed=%llu, failed=%llu)",
				 ctx->processed_rpcs, ctx->failed_rpcs);
	complete(&ctx->thread_stopped);
	return 0;
}

/*
 * ============================================================
 * Initialization & Cleanup
 * ============================================================
 */

int gsp_emu_init(struct nv_vgpu_device *vgpu)
{
	struct nv_vgpu_bar_emul_ctx *bar_ctx;
	struct gsp_emu_context *ctx;
	int ret = 0;

	nv_vgpu_info(vgpu, "Initializing GSP emulation engine");

	ctx = kzalloc(sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;

	ctx->vgpu = vgpu;
	ctx->running = false;
	ctx->initialized = false;
	ctx->stopping = false;
	init_completion(&ctx->thread_stopped);
	spin_lock_init(&ctx->lock);

	/*
	 * Physical GSP boot emulation state. wpr2_addr_lo matches what the
	 * guest driver expects WPR2_ADDR_LO to read after FWSEC FRTS:
	 * frtsOffset = fbSize - reservedFromEnd. With fbSize = 512MB
	 * (LOCAL_MEMORY_RANGE / GSCI fb_length) and the 570.144 image's 2MB
	 * reservation, frtsOffset = 0x20000000 - 0x200000 = 0x1fe00000; the
	 * register's _VAL field (bits31:4) must equal frtsOffset >> 12 =
	 * 0x1fe00, so the raw register value is 0x1fe000. Kept in lockstep
	 * with GSCI fb_length/frtsOffset and NV_PFB_PRI_MMU_LOCAL_MEMORY_RANGE.
	 */
	ctx->boot_stage = 0;    /* GSP_BOOT_STAGE_IDLE */
	ctx->flcn_kick_count = 0;
	ctx->wpr2_addr_lo = (u32)(((nv_vgpu_fb_emul_size(vgpu) - 0x200000) >> 12) << 4);

	/*
	 * The guest's BAR0 is the emulation shadow (vzalloc'd by
	 * nv_vgpu_bar_emul_init, mapped to the guest via VFIO mmap) - NOT the
	 * host physical BAR0 (vgpu->bars[0].vaddr, which belongs to the real GPU
	 * and the host nvidia driver). All guest doorbell writes, RPC messages,
	 * MSI-X table writes and PBA reads land in the shadow, so the emulation
	 * engine must operate on the shadow exclusively. Polling the physical
	 * BAR0 would never see guest traffic and would corrupt host GPU state.
	 */
	bar_ctx = (struct nv_vgpu_bar_emul_ctx *)vgpu->bar_emul_ctx;
	if (!bar_ctx || !bar_ctx->bar0_shadow) {
		nv_vgpu_err(vgpu, "BAR0 emulation shadow not available");
		ret = -ENODEV;
		goto err_free_ctx;
	}

	ctx->bar0_vaddr = (void __iomem *)bar_ctx->bar0_shadow;
	ctx->bar0_size = bar_ctx->bar0_shadow_size;

	/* Doorbell register at BAR0+0x110C00 (guest-visible shadow) */
	ctx->doorbell_reg = ctx->bar0_vaddr + GSP_EMU_DOORBELL_OFFSET;

	/*
	 * RPC shared memory at BAR0+0x1000. This ALIASES the guest-visible
	 * shadow - it is NOT a separate allocation. shared_mem_dma stays 0 to
	 * mark it as aliased so cleanup does not dma_free it.
	 */
	ctx->shared_mem_size = GSP_EMU_SHARED_MEM_SIZE;
	ctx->shared_mem = ctx->bar0_vaddr + GSP_EMU_SHARED_MEM_OFFSET;
	ctx->shared_mem_virt = (void *)ctx->shared_mem;
	ctx->shared_mem_dma = 0;

	/* Initialize RPC client with the shadow BAR0 base and doorbell */
	ctx->rpc_client = gsp_client_init_emulation(&vgpu->dev, ctx->bar0_vaddr, ctx->doorbell_reg);
	if (IS_ERR(ctx->rpc_client)) {
		ret = PTR_ERR(ctx->rpc_client);
		nv_vgpu_err(vgpu, "Failed to init GSP RPC client: %d", ret);
		goto err_free_ctx;
	}

	/* Enable emulation mode in RPC client */
	gsp_rpc_emulation_set(true);

	/* Initialize GSP-RM msgq emulation (physical path) */
	ret = gsp_rm_emu_init(vgpu, ctx);
	if (ret) {
		nv_vgpu_err(vgpu, "Failed to init GSP-RM emulation: %d", ret);
		goto err_fini_client;
	}

	/*
	 * NOTE: MSI-X eventfd triggers are NOT copied here - QEMU wires them
	 * via VFIO_DEVICE_SET_IRQS later, so gsp_emu_inject_completion_interrupt
	 * looks them up live from vgpu->irqs[].
	 */

	/* Start emulation thread */
	ctx->thread = kthread_run(gsp_emu_thread_fn, ctx, "gsp_emu_%u", vgpu->vgpu_id);
	if (IS_ERR(ctx->thread)) {
		ret = PTR_ERR(ctx->thread);
		nv_vgpu_err(vgpu, "Failed to start GSP emulation thread: %d", ret);
		goto err_fini_client;
	}
	/*
	 * Hold a reference on the thread's task_struct so it stays valid
	 * even if the thread crashes (e.g. fortify_panic). Without this,
	 * cleanup could dereference a freed task_struct.
	 */
	get_task_struct(ctx->thread);

	ctx->running = true;
	ctx->initialized = true;
	vgpu->gsp_comm_ctx = ctx; /* Reuse existing field for emulation context */

	nv_vgpu_info(vgpu, "GSP emulation engine initialized successfully");
	return 0;

err_fini_client:
	gsp_client_fini(ctx->rpc_client);
err_free_ctx:
	/*
	 * shared_mem_virt aliases the BAR0 shadow (owned by bar_emulation),
	 * nothing to free here
	 */
	kfree(ctx);
	return ret;
}

void gsp_emu_cleanup(struct nv_vgpu_device *vgpu)
{
	struct gsp_emu_context *ctx = vgpu->gsp_comm_ctx;

	if (!ctx)
		return;

	nv_vgpu_info(vgpu, "Cleaning up GSP emulation engine");

	/* Stop emulation thread with timeout */
	{
		struct task_struct *t;
		unsigned long flags;

		spin_lock_irqsave(&ctx->lock, flags);
		ctx->stopping = true;
		t = ctx->thread;
		ctx->thread = NULL;
		spin_unlock_irqrestore(&ctx->lock, flags);

		if (t) {
			/*
			 * Only call kthread_stop() if the thread is still alive.
			 * If the thread crashed (e.g. fortify_panic), the kernel already
			 * killed it and kthread_stop() would hit a refcount saturation
			 * warning on the dead task_struct.
			 */
			if (pid_alive(t)) {
				kthread_stop(t);
				/* Wait up to 5 seconds for thread exit */
				if (!wait_for_completion_timeout(&ctx->thread_stopped,
								 msecs_to_jiffies(5000)))
					nv_vgpu_warn(vgpu, "GSP emulation thread did not stop in time, forcing cleanup");
			} else {
				nv_vgpu_warn(vgpu, "GSP emulation thread already dead (crashed), skipping kthread_stop");
			}
			put_task_struct(t);
		}
	}
	ctx->running = false;

	/* Teardown GSP-RM msgq emulation */
	gsp_rm_emu_fini(ctx);

	/* Disable emulation mode */
	gsp_rpc_emulation_set(false);

	/* Cleanup RPC client */
	if (ctx->rpc_client) {
		gsp_client_fini(ctx->rpc_client);
		ctx->rpc_client = NULL;
	}

	/*
	 * Shared memory aliases the BAR0 shadow (owned by bar_emulation) -
	 * only free it if it was a standalone DMA allocation (dma != 0)
	 */
	if (ctx->shared_mem_virt && ctx->shared_mem_dma) {
		dma_free_wc(&vgpu->pdev->dev, ctx->shared_mem_size,
					ctx->shared_mem_virt, ctx->shared_mem_dma);
	}
	ctx->shared_mem_virt = NULL;

	/* BAR0 shadow is managed by nv_vgpu_bar_emul_init/cleanup */
	ctx->bar0_vaddr = NULL;

	vgpu->gsp_comm_ctx = NULL;
	kfree(ctx);

	nv_vgpu_info(vgpu, "GSP emulation engine cleaned up");
}

/*
 * ============================================================
 * Public RPC Processing (for external callers)
 * ============================================================
 */

int gsp_emu_process_rpc(struct gsp_emu_context *ctx)
{
	struct gsp_rpc_msg req;
	struct gsp_rpc_response rsp;
	int ret;

	if (!ctx || !ctx->initialized)
		return -ENODEV;

	gsp_emu_copy_request_from_shared(ctx, &req);

	if (req.seq_id == 0)
		return -EINVAL;

	ret = gsp_emu_dispatch_rpc(ctx, &req, &rsp);

	gsp_emu_copy_response_to_shared(ctx, &rsp);
	gsp_emu_inject_completion_interrupt(ctx, req.seq_id);

	return ret;
}

/*
 * ============================================================
 * Statistics
 * ============================================================
 */

void gsp_emu_get_stats(struct gsp_emu_context *ctx,
					   u64 *processed, u64 *failed, u64 *total_latency_ns)
{
	if (!ctx)
		return;

	if (processed)
	    *processed = ctx->processed_rpcs;
	if (failed)
	    *failed = ctx->failed_rpcs;
	if (total_latency_ns)
	    *total_latency_ns = ctx->total_latency_ns;
}
EXPORT_SYMBOL_GPL(gsp_emu_process_rpc);
