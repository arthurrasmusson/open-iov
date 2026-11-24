/* SPDX-License-Identifier: GPL-2.0 */
#ifndef GSP_PHYS_BOOTER_H
#define GSP_PHYS_BOOTER_H

#include <linux/types.h>
#include <linux/pci.h>
#include <linux/io.h>

#include "gsp_phys_boot.h"

/*
 * Real-GSP boot stages 3d/3e: Booter Load on SEC2, RISC-V reset and libos
 * arguments, FALCON_OS, RISC-V-active check (3d), then the status-queue poll
 * for the GSP-RM init event (3e).
 *
 * Stage 3d runs only after a successful FWSEC run (WPR2 up) in the same
 * claim. Its host-side staging - FMC copy, radix3 page tables for the GSP-RM
 * ELF, signature copy, message queues and the libos/GSP arguments - runs
 * first; gsp_phys_boot_dryrun prepares exactly that staging with no BAR0
 * writes and no falcon kicks.
 */

bool gsp_phys_boot_enabled(void);
bool gsp_phys_boot_dryrun_enabled(void);

/* True when either boot parameter is set (forces the stage-3b layout). */
bool gsp_phys_boot_requested(void);

/*
 * Live-session accessor: true only when the real GSP-RM session is usable
 * (stage 3e saw init-done and the UNLOADING_GUEST_DRIVER RPC has not been
 * submitted in this claim). The backend marks itself READY only when this is
 * true; gsp_phys_boot_rm_flags() exposes the underlying bits for logging.
 */
bool gsp_phys_boot_rm_ready(void);
void gsp_phys_boot_rm_flags(u32 *init_done, u32 *unload_submitted);

/* Views into the staged GSP firmware ELF (set by gsp_phys_gpu.c). */
struct gsp_phys_boot_sources {
	const u8 *fw_image;		/* .fwimage section of the GSP-RM ELF */
	u64 fw_image_size;
	const u8 *fw_signature;		/* .fwsignature_tu10x section */
	u64 fw_signature_size;
};

/*
 * Stage 3d host-memory staging: allocate/copy every sysmem buffer the Booter
 * Load ucode DMAs from, fill the message queues / libos arguments / GSP
 * arguments, update the WPR metadata sysmem addresses and run the placement
 * self-checks. The only device access is the bounded read-only state log.
 * With dryrun=true nothing device-visible is written and no falcon is
 * touched. Staging stays allocated until gsp_phys_boot_quiesce() /
 * gsp_phys_boot_staging_free() on release.
 */
int gsp_phys_boot_prime(struct gsp_phys_boot *boot, struct pci_dev *pdev,
			void __iomem *bar0,
			const struct gsp_phys_boot_sources *src, bool dryrun);

/*
 * Stage 3d device sequence: requires primed staging and WPR2 up. Resets the
 * GSP falcon into RISC-V, programs the libos args mailbox, runs Booter Load
 * on SEC2 with the WPR metadata address, writes FALCON_OS and verifies the
 * RISC-V core is active.
 */
int gsp_phys_boot_run(struct gsp_phys_boot *boot, struct pci_dev *pdev,
		      void __iomem *bar0);

/*
 * Stage 3e: bounded status-queue poll for the GSP-RM init event (function
 * 0x1001, rpc_result 0). When GSP-RM asks the host to execute an inline CPU
 * sequencer command buffer first (function 0x1002,
 * NV_VGPU_MSG_EVENT_GSP_RUN_CPU_SEQUENCER), the buffer is executed against
 * the claimed BAR0 (register operations bounded and validated against
 * bar0_len) and the poll then continues. Non-fatal: a timeout or a sequencer
 * validation/execution failure leaves the successful 3d boot and the release
 * teardown valid.
 */
void gsp_phys_boot_rmwait(struct gsp_phys_boot *boot, void __iomem *bar0,
			  resource_size_t bar0_len);

/*
 * Release sequence, in this order (gsp_phys_gpu_release):
 *   0. gsp_phys_boot_rm_unload(): if stage 3d ran, the GSP-RM init-done
 *      event (function 0x1001 with rpc_result 0) was observed, and the
 *      UNLOADING_GUEST_DRIVER RPC has not been submitted yet, submit it once
 *      (bounded) and wait for the GSP-RM processor suspend so the scratch14
 *      handoff bit the Booter Unload gate needs can be set; a no-op when
 *      stage 3d did not run, init-done was never seen (an RPC before
 *      init-done can be dropped) or the RPC was already sent in this boot;
 *   1. gsp_phys_boot_quiesce(): if a Booter Load kick was issued, reset the
 *      GSP falcon (stops RISC-V/GSP-RM) BEFORE the FWSEC teardown runs; no
 *      device access when bar0 is NULL (unresponsive-board abort);
 *   2. the existing gsp_phys_fwsec_release() teardown (FWSEC-SB + booter
 *      unload);
 *   3. gsp_phys_boot_staging_free(): release every host buffer. Called after
 *      both falcons have been reset so no ucode can still DMA from it.
 */
void gsp_phys_boot_quiesce(void __iomem *bar0);
void gsp_phys_boot_staging_free(struct pci_dev *pdev);

/*
 * Backend session transport API (P0 skeleton; inert until the guest plane
 * forwards). The session state/refcount/owner live in gsp_phys_gpu.c; these
 * entry points share gsp_phys_rm_lock with the boot/probe/ladder paths so
 * there is one real-GSP RPC at a time. Callers check gsp_phys_backend_state()
 * first and call here; this file never takes the session lock itself (lock
 * order: session lock outermost, rm lock inner).
 *
 * gsp_phys_backend_rpc() re-checks READY and the generation under the rm
 * lock and refuses (-EAGAIN) without touching the device when the session is
 * not live. On success *reply owns a kmalloc'd copy of the reply payload
 * (*reply_len bytes, NULL/0 for an empty payload, caller frees).
 *
 * gsp_phys_backend_static_get() returns the cached static-config fields
 * decoded from the function-65 reply; the cache is filled by the READY-time
 * probe (gsp_phys_backend_static_probe() on the backend work item) and is
 * invalidated whenever the backend session leaves READY. It returns -ENODATA
 * while no valid cache exists and -EAGAIN when the session is not READY or
 * the cache's generation key no longer matches the backend's.
 *
 * gsp_phys_backend_static_wait() polls the same getter in bounded sleeps
 * (never holding gsp_phys_rm_lock) and fails open with -ENODATA/-EAGAIN so a
 * caller can fall back to the emulated model.
 */
#define GSP_PHYS_BACKEND_GPU_NAME_LEN	64

struct gsp_phys_backend_static_config {
	bool valid;			/* cache holds a decoded function-65 reply */
	u32 generation;			/* backend session generation the fill saw */
	u32 fw_crc32;			/* cache key: loaded firmware image */
	u32 payload_len;		/* decoded reply payload bytes */
	u32 h_internal_client;
	u32 h_internal_device;
	u32 h_internal_subdevice;
	u64 bar1_pde_base;
	u64 bar2_pde_base;
	u64 fb_length;
	u64 fbio_mask;
	u64 fbp_mask;
	u32 fb_bus_width;
	u32 fb_ram_type;
	u32 l2_cache_size;
	u32 engine_caps[3];
	char gpu_name[GSP_PHYS_BACKEND_GPU_NAME_LEN + 1];
	char gpu_short_name[GSP_PHYS_BACKEND_GPU_NAME_LEN + 1];
	u32 sriov_max_gfid;
	u32 vbios_sub_vendor;
	u32 vbios_sub_device;
	u8 b_vbios_valid;
	u8 b_page_retirement;
	u8 b_split_vas;
	u8 b_self_hosted;
	u8 b_ats_supported;
	u8 b_poison_fuse;
	u8 b_gpu_uefi;
	u8 b_efi_init;
};

int gsp_phys_backend_rpc(u32 function, const void *req, u32 req_len,
			 void **reply, u32 *reply_len, u32 timeout_ms);
int gsp_phys_backend_static_get(struct gsp_phys_backend_static_config *out);
int gsp_phys_backend_static_wait(struct gsp_phys_backend_static_config *out,
				 u32 timeout_ms);
void gsp_phys_backend_static_invalidate(void);

/*
 * Mode-35 KGR static-data snapshots (see gsp_phys_booter.c): the live GSP's
 * replies to the real client's KGR query set, captured at backend boot and
 * served byte-identically by the guest-side emulation. Returns 0 with
 * *out_len set, -ENODATA when cmd was not captured for the current backend
 * generation, -ENOSPC when the snapshot exceeds dst_len, -EAGAIN when the
 * backend is not READY.
 */
int gsp_phys_kgr_snap_get(u32 cmd, void *dst, u32 dst_len, u32 *out_len);

/*
 * Run one fn1+fn65 probe on a READY backend to fill the static snapshot
 * cache. Takes gsp_phys_rm_lock inside (via gsp_phys_rm_probe), so it must
 * run on a work item, never inline under a caller-held rm lock or on the mdev
 * create path. Non-fatal: a failed probe leaves the cache as it was and the
 * caller keeps the emulation path.
 */
int gsp_phys_backend_static_probe(void);

/*
 * P5 wave-1 shadow work forwarding (gsp_phys_work_forward=1; default off).
 *
 * gsp_phys_backend_work_ready() is a lock-free readiness gate: the
 * gsp_phys_work_forward parameter is set, the backend session is READY, the
 * claim is live with GSP-RM init-done and no unload submitted, and the debugfs
 * ladder has a usable client-memory channel (channel handle, work-submit
 * token, non-server memory, PDB window and all ladder VAs present). It never
 * waits on gsp_phys_rm_lock; every submit re-checks the same state under the
 * lock before touching the device.
 *
 * gsp_phys_backend_work_operands() reports the ladder's module-owned CE
 * operand VAs (src/dst/semaphore) and the fixed shadow copy size, or false
 * while the ladder window is not usable.
 *
 * gsp_phys_backend_ce_copy_submit() submits one bytes-long CE copy on the
 * ladder channel: it clears the module semaphore, encodes the method block,
 * publishes the GPFIFO entry and USERD GP_PUT and rings the PF doorbell under
 * gsp_phys_rm_lock, then releases the lock and polls the module semaphore for
 * up to poll_ms (clamped to 200 ms) without the lock. Returns 0 when the
 * release is observed, -ETIMEDOUT on the poll bound, -EAGAIN when the backend
 * is not ready (including a release that committed before the lock), -EIO for
 * a structural guard failure (BAR0/token/GP_PUT bounds/verify) and
 * -EOPNOTSUPP for the server-allocated-memory channel variant. No guest
 * memory or guest VA is ever touched; counters are maintained for all paths.
 *
 * gsp_phys_backend_work_counters() reads the shadow counters (attempts,
 * observed releases, timeouts, refusals) for logging or the state file.
 */
#define GSP_PHYS_BACKEND_WORK_POLL_MS	50u	/* submit clamps to 200 ms */

bool gsp_phys_backend_work_ready(void);
bool gsp_phys_backend_work_operands(u64 *src_va, u64 *dst_va, u64 *sem_va,
				    u32 *bytes);
int gsp_phys_backend_ce_copy_submit(u64 src_va, u64 dst_va, u64 sem_va,
				    u32 bytes, u32 poll_ms);
void gsp_phys_backend_work_counters(u64 *submitted, u64 *released,
				    u64 *timed_out, u64 *refused);

/*
 * P6b wave-1 guest-operand forwarding (gsp_phys_work_forward=1 AND
 * gsp_phys_guest_mem=1; both default off, either off keeps the P5 ladder
 * shadow exactly as it was).
 *
 * gsp_phys_backend_guest_ce_copy() runs one bounded CE copy on the ladder
 * channel with both operands mapped to real guest RAM by translated host PA:
 * it re-checks the READY backend, the ladder channel, work forwarding, guest
 * memory, the identity DMA domain and the active guest-RAM file; consumes one
 * whole fresh, never-reused 128 B PTE fetch line per copy pair from the guest
 * scratch PT pool built at stage 3 (no line reuse: the GMMU caches PTE
 * fetches at 128 B granularity and there is no invalidate, so two pairs
 * sharing a line would leave the second pair's PTEs stale); then submits
 * src_off..+bytes from src_hpa to dst_hpa with the module semaphore, polls
 * it lock-free for up to poll_ms (clamped to 200 ms) and verifies the copy
 * with a direct-map memcmp (safe: identity domain and pfn_valid HPAs). Returns 0 on a verified copy,
 * -ENOSPC when the scratch-PT pool is exhausted, -ETIMEDOUT on the poll
 * bound, -EAGAIN when a gate is closed and -EINVAL/-EIO on operand/structural
 * failures. No guest VA is ever submitted; the sema service falls back to its
 * ladder copy on every failure, so the software release never depends on it.
 *
 * gsp_phys_backend_guest_counters() reads the booter-side guest counters
 * (verified copies, direct-map verifies, verify failures, pool exhaustion,
 * refusals including poll timeouts) for logging and the state file.
 *
 * P6c completion relay (gsp_phys_relay=1; default off):
 * gsp_phys_backend_guest_ce_copy_ex() is the same copy with an optional
 * guest-visible release relay: a nonzero sem_hpa (page aligned) makes the
 * submission map that page as a third PTE on the same fresh 128 B line and
 * point the CE release methods at sem_va + sem_off with sem_payload; the
 * caller's page is pinned for the duration (pfn_valid -> get_page/put_page)
 * and the poll watches __va(sem_hpa) + sem_off for the exact payload instead
 * of the module ladder semaphore. *out (if given) always carries the last
 * semaphore word observed, the elapsed milliseconds and the return code. A
 * zero sem_hpa keeps the module-semaphore behavior byte-identical.
 * gsp_phys_backend_guest_ce_copy() is a wrapper for the zero-relay form.
 * A relay data-verify mismatch sleeps 2 ms and re-reads both pages once
 * (live guest-writable RAM): a mismatch that clears counts as a transient and
 * stays a verified copy, a persistent one counts as verify_fail and fails
 * closed to the caller's software release.
 */
int gsp_phys_backend_guest_ce_copy(u64 src_hpa, u32 src_off, u64 dst_hpa,
				   u32 dst_off, u32 bytes, u32 poll_ms);
void gsp_phys_backend_guest_counters(u64 *ok, u64 *verify_ok, u64 *verify_fail,
				     u64 *pool_exhausted, u64 *refused);

/* Result of one guest CE copy (see the P6c note above). */
struct gsp_phys_fault_info {
	bool valid;
	u32 function;
	u32 except_type, runlist_id, chid, prev_xid;
	u32 engine;
	char err[256];
	u32 nocat_rec_type;
	u64 nocat_error_code;
	u32 nocat_subsystem;
	char nocat_engine[64];
};

struct gsp_phys_backend_copy_result {
	u32 sem_value;		/* last word observed at the polled semaphore */
	u32 elapsed_ms;		/* return-to-caller elapsed milliseconds */
	int rc;			/* duplicated function return code */
	struct gsp_phys_fault_info fault;	/* decoded engine fault, if any */
	/*
	 * r420b: the forwarded launch's QMD release0 was redirected to the
	 * module semaphore (gsp_phys_rmcall_gr_rel_mod=1, or an unresolved
	 * guest release page), so the ENGINE will never write the guest's own
	 * QMD release word. The caller must author it in software on every
	 * outcome (the same write the hold's success edge performs); without
	 * this a rel_mod=1 launch with no deferred release records is never
	 * completed on the guest word and the client hangs (the r414 saxpy
	 * f0 cur=5 stall).
	 */
	bool qmd_rel_redirected;
	/*
	 * DDX no-write fence: the launch was a DDX-family no-write replay
	 * whose QMD the engine proved it fetched and whose release took the
	 * rel_mod module redirection, so the client's armed NvNotification
	 * (the fence its IdleChannel polls) was never written by the real
	 * method stream. The sema service completes only the client-armed
	 * notification slots; see gsp_phys_gr_ddx_notif_auth.
	 */
	bool ddx_notify_owe;
	/*
	 * The backend proved the engine fetched this DDX launch and it took
	 * the rel_mod QMD redirect; the client's captured tracker release
	 * (rel_va/rel_payload) must be authored even when the push's section
	 * is early-untrusted for window admission. See
	 * gsp_phys_gr_ddx_rel_auth.
	 */
	bool ddx_rel_owe;
	/*
	 * r1792 PACK-DEFER: the launch was a real client 3D window whose
	 * window the r1786 pack gate dropped because the split MME pack was
	 * still partial. The launch itself ran as a pack-advancing load-only
	 * carrier; the caller must NOT complete the client from it - the
	 * window still owes an engine execution once the pack is resident.
	 * The sema service re-arms the same captured draw and retries.
	 */
	bool window_deferred;
};

int gsp_phys_backend_guest_ce_copy_ex(u64 src_hpa, u32 src_off, u64 dst_hpa,
				      u32 dst_off, u32 bytes, u32 poll_ms,
				      u64 sem_hpa, u32 sem_off,
				      u32 sem_payload,
				      struct gsp_phys_backend_copy_result *out);

/*
 * gsp_phys_backend_relay_counters() reads the P6c relay-path counters
 * (requested relay copies, verified relays, final data verify failures,
 * transient verify mismatches resolved by the one retry, guest semaphore poll
 * timeouts, gate/structural refusals and scratch-pool exhaustion) for logging
 * and the gsp-phys-state work_relay line. All zero unless gsp_phys_relay=1
 * copies ran.
 */
void gsp_phys_backend_relay_counters(u64 *requested, u64 *ok, u64 *verify_fail,
				     u64 *verify_transient, u64 *timeouts,
				     u64 *refused, u64 *pool_exhausted);

/*
 * GR (compute) guest forwarding (gsp_phys_gr_forward=1 AND
 * gsp_phys_guest_mem=1; both default off). The caller has already decoded a
 * guest GR launch, resolved the guest VAs of the QMD's program/parameter/
 * pointer pages to guest PAs, and resolved those PAs to host PAs.
 *
 * gsp_phys_gr_page describes one page the launch references: its guest VA
 * (where Tier 1 maps the HPA), the host PA (0 = unresolved) and the QMD word
 * index of the 64-bit pointer pair that names it (qmd_word < 48, 32 for the
 * parameter bank, 48 for the program, GSP_PHYS_GR_QMD_WORD_NONE when no QMD
 * word points at the page). A page with an unresolved HPA can still be
 * submitted through Tier 2 when the caller supplies captured inline-write
 * bytes for it and qmd_word points at it: the backend allocates a ladder
 * shadow page, copies the captured bytes and rewrites that QMD word pair.
 *
 * gsp_phys_gr_inline is one captured GRCE inline write: the destination guest
 * VA and its captured payload bytes.
 *
 * gsp_phys_gr_submit is one launch: the 64 rewritten-QMD source words, the
 * optional guest-visible release page for QMD release0 (rel_hpa/rel_off/
 * rel_payload; zero rel_hpa points release0 at the module semaphore), the
 * optional guest-visible channel release page (sem_hpa/sem_off/sem_payload;
 * zero sem_hpa points the REPORT_SEMAPHORE block at the module semaphore) and
 * push identity for logging.
 *
 * gsp_phys_backend_gr_submit() consumes only the fresh, never-reused 128 B
 * PTE fetch lines (one per shadowed page and one per guest release page; the
 * GMMU caches PTE fetches at 128 B with no invalidate), refuses unless the
 * GR exec gate is latched and the guest-RAM/identity-domain gates are open,
 * builds SET_OBJECT + the inline-QMD loader + REPORT_SEMAPHORE on the compute
 * subchannel, publishes the GPFIFO entry/USERD/doorbell and polls the module
 * semaphore (and the QMD release word when rewritten to a ladder VA). On
 * timeout it drains the epoch-gated fault queue into out->fault, exactly like
 * the CE relay path. Every failure returns an errno the sema service falls
 * back to; no guest state is lost. Returns 0 on a completed launch.
 */
#define GSP_PHYS_GR_MAX_PAGES		16u
#define GSP_PHYS_GR_MAX_INLINE		8u
/*
 * SESSION 153-CONTINUED-88: 256 -> 2048 (must stay equal to the sema
 * service's SVC_GR_INLINE_BYTES and the bridge's GSP_BRIDGE_INLINE_BYTES -
 * static_asserts enforce it). The GL window's real program uploads are
 * 1536 B / 1408 B and must be carried whole to the engine-visible page.
 */
#define GSP_PHYS_GR_INLINE_BYTES	2048u
#define GSP_PHYS_GR_QMD_WORDS		64u
/*
 * IQ2M sentinel: written to the inline-QMD destination's word 63 after the
 * prewrite (a word SKED does not consume; word 0 stays the guest's authentic
 * OUTER_PUT). If the engine processes the inline window, the copy overwrites
 * the page (word 63 -> the inline value) and the post-mortem sees the page
 * changed; if the sentinel survives, the engine stalled before the inline
 * window and the page was never touched. Distinguishes "IQ2M never ran" from
 * "QMD deposited but not executed" without a server-side capture.
 */
#define GSP_PHYS_GR_QMD_SENTINEL	0xdeadbeefu
#define GSP_PHYS_GR_QMD_SENTINEL_WORD	63u
#define GSP_PHYS_GR_QMD_WORD_NONE	0xffffffffu
/*
 * SESSION 153-CONTINUED-61: dedicated backend verdict for the 3D-window
 * MISS-ABORT (gsp_phys_rmcall_gr_miss_abort): the launch was NOT submitted
 * because a window/attr operand's page is still unresolved. The sema
 * service uses this code to keep the captured candidate armed (re-arm)
 * instead of consuming it with a software completion, so the forward path
 * retries the same chunk once the pin demand resolves the page. -ENOMSG
 * is returned by no other path on this interface.
 */
#define GSP_PHYS_GR_RC_MISSABORT	(-ENOMSG)
/* vid112: the DDX lane request was deliberately not submitted and must not
 * be completed in software either (the client keeps waiting, the service slot
 * stays free for the GL lane). */
#define GSP_PHYS_GR_RC_SILENT_DROP	(-4097)
/*
 * r929: grown 256 -> 512 dwords so a whole GL 3D section push (the observed
 * X server one-shot is 1524 B = 381 dwords) survives in the captured raw
 * tail; the raw window is the source of the 3D method-stream replay.
 * SESSION 153-CONTINUED-45: 512 -> 2048 dwords (8 KB) for the DIRECT GL
 * client's 5016-7144 B render pushes (glcore); the raw window must carry
 * the whole push for the section capture's `len == push_n*4` gate.
 * SESSION 154-1: 2048 -> 4096 dwords (16 KB) for the client's full-frame
 * 12288-B pushes (r1483 `3D mark failed ... raw_ok=0 fit_ok=0
 * rawlen=3072 pushn=2048`), so the chunked window replay
 * (svc_gl_stream_chunks) can run instead of falling back. Must equal
 * SVC_GR_PUSH_WORDS (static_assert in gsp_sema_service.c).
 */
#define GSP_PHYS_GR_RAW_WORDS		16384u

/*
 * B-2 (large-operand data path): the grown, boot-fixed GR data-bounce region.
 * One PD0 dual entry per 2 MB window (PD0 slots 80..111, immediately above
 * the m152 extension scratch pool's 32..79) backed by one fresh 4 KB small-PT
 * page each, every leaf PTE pointing at one of the 16384 pages (64 MiB) of a
 * single data chunk. The whole map is planted once at stage 3, before any
 * engine fetch, so the GMMU's no-invalidate 128 B fetch-line rule is
 * satisfied by construction (no PTE is ever rewritten at runtime). The SVC
 * assigns operand reloc VAs from VA0 upward; gsp_sema_service.c derives its
 * reloc base and page cap from these constants so the two sides cannot drift
 * (the pre-B-2 205-page window below the mail page stays allocated for the
 * mail injection and diagnostics, it just no longer carries operand data when
 * gsp_phys_gr_data_region=1, the default).
 */
#define GSP_PHYS_RMCALL_GR_DATA_BOUNCE_VA0	0x0A000000ULL
#define GSP_PHYS_RMCALL_GR_DATA_BOUNCE_SLOT0	80u
#define GSP_PHYS_RMCALL_GR_DATA_BOUNCE_PT_PAGES	32u
#define GSP_PHYS_RMCALL_GR_DATA_BOUNCE_PAGES	(32u * 512u)	/* 16384 */

struct gsp_phys_gr_page {
	u64 guest_va;		/* guest VA (page aligned) */
	u64 hpa;		/* host PA (page aligned; 0 = unresolved) */
	u32 qmd_word;		/* QMD word of the pointer pair, or NONE */
	u32 reserved;
};

struct gsp_phys_gr_inline {
	u64 dst_va;		/* captured GRCE inline-write destination */
	u32 len;		/* payload bytes (<= GSP_PHYS_GR_INLINE_BYTES) */
	u8 data[GSP_PHYS_GR_INLINE_BYTES];
};

/* m99: one guest data page identity-mapped into the engine's page tree. */
struct gsp_phys_gr_data_page {
	u64 va;		/* guest VA, page aligned */
	u64 hpa;	/* host PA, page aligned */
	u64 reloc_va;	/* m102: server-managed VA this hpa is mapped at */
};

/* m102: guest 2 MB window -> relocated (server-managed) window base. */
struct gsp_phys_gr_data_win {
	u64 va_base;	/* guest VA window base (2 MB aligned) */
	u64 reloc_base;	/* relocated VA window base (2 MB aligned) */
};

struct gsp_phys_gr_submit {
	const u32 *qmd;		/* 64 rewritten-QMD source words */
	u32 qmd_words;		/* must be GSP_PHYS_GR_QMD_WORDS */
	/*
	 * Verbatim replay: the captured tail of the guest push (up to
	 * GSP_PHYS_GR_RAW_WORDS dwords) and the dword offsets of its
	 * inline-QMD run inside that tail. A contiguous 0x318 run
	 * (header + A/B + 64 words) is replayed with the same data-field
	 * relocations; anything else leaves the rebuilt window in use.
	 */
	const u32 *raw;
	u32 raw_words;
	u32 raw_qmd_hdr;
	u32 raw_qmd_end;
	u64 qmd_va;		/* guest VA of the QMD buffer */
	u64 qmd_hpa;		/* guest QMD buffer page HPA, or 0 */
	const struct gsp_phys_gr_page *pages;
	u32 n_pages;
	const struct gsp_phys_gr_inline *inl;
	u32 n_inl;
	const struct gsp_phys_gr_data_page *data;	/* m99: identity pages */
	u32 n_data;
	const struct gsp_phys_gr_data_win *data_wins;	/* m102: window map */
	u32 n_data_wins;
	u64 rel_hpa;		/* guest-visible QMD release0 page, or 0 */
	u32 rel_off;
	u32 rel_payload;
	u64 rel_va;		/* r378: device VA rel_hpa was resolved from,
				 * for write-target re-validation before the
				 * release word is zeroed/restored */
	u64 sem_hpa;		/* guest-visible channel release page, or 0 */
	u32 sem_off;
	u32 sem_payload;
	u64 push_va;		/* guest push identity (logging only) */
	u32 push_len;
	u32 h_object;		/* guest GR channel handle (logging only) */
	/*
	 * r929 (GL 3D path): the captured raw 3D method window - the
	 * SET_OBJECT C597 section from its class bind through the section
	 * close (state binds, LINE_LENGTH_IN + LAUNCH_DMA uploads, program/
	 * tex binds; the prelude before the bind is excluded - its host-sem
	 * VAs belong to the client's VM and are unmapped in the replay
	 * channel, r929 v1 FAULT_PDE). When stream_n > 0 and
	 * gsp_phys_rmcall_gr_3d is on, the launch block replays the window
	 * verbatim after a SET_OBJECT TURING_A bind instead of the compute
	 * prelude + QMD; the engine then executes the REAL 3D methods.
	 * stream points into the caller's raw buffer; it is a separate
	 * pointer so a caller can pass any window.
	 */
	const u32 *stream;
	u32 stream_n;		/* dwords */
	/* Stream-relative dword offset of this window inside the client's
	 * 3D section (0 = the section's first chunk). Used to detect that an
	 * earlier chunk of the same push was dropped by a LOAD-ONLY carrier
	 * or the r1447 window hold: the remaining chunks must then elide
	 * their CALL runs (the lost chunk's state - e.g. the constant-buffer
	 * selector - is no longer on the channel, so a macro that emits
	 * LOAD_CONSTANT_BUFFER would class-error -> FECS priv-error poison).
	 */
	u32 stream_rel;
	/*
	 * Host-initiated MME pack-continuation carrier (sema_gl_mme_pack_carry):
	 * the caller is the service's synthetic request, not a guest push.
	 * The submit path then ignores req->stream/pages/inl/data/releases,
	 * emits the builder's static WAIT_FOR_IDLE stub window (never
	 * executed: the launch is forced LOAD-ONLY with the CALL runs held)
	 * and lets the builder carry the next packed-prelude part from its
	 * own live cursor. No guest memory is read or written.
	 */
	bool mme_carrier;
	/*
	 * SAVED-WINDOW RELEASE CARRIER (sema_gl_mme_pack_release): the caller
	 * is the service's synthetic request carrying the snapshot the booter
	 * took at a held-call window. The submit path replays the saved window
	 * (raw bytes, so the normal relocation build runs again) with the held
	 * CALL runs RELEASED, after the packed program completed. Distinct from
	 * mme_carrier: this launch carries a real window and is not LOAD-ONLY.
	 * No guest release/semaphore fields are set.
	 */
	bool mme_release;
	/*
	 * SESSION 153-CONTINUED-87: the first program VA the captured
	 * window binds (SET_PIPELINE_PROGRAM_ADDRESS pair; 0 when none).
	 * The launch builder uses its 4K page as the program family for
	 * the client's missing stage binds (sema_gl_sph_bind).
	 */
	u64 prog_va;
	/*
	 * SESSION 153-CONTINUED-87: every program bind the captured window
	 * itself carries (VA + pipeline slot). The launch builder re-emits
	 * them AHEAD of the window: the window's own draws (BEGIN 0x1618)
	 * precede its binds (measured word 93 vs 184), and on the replay
	 * channel's fresh context the early draws would validate an unbound
	 * stage and latch the Shader Program Header fault.
	 */
	u32 n_prog_binds;
	u64 prog_bind_va[8];
	u32 prog_bind_slot[8];
};

/* True when gsp_phys_gr_forward is set and the ladder is a live GR channel
 * whose boot submission proved out (rmcall_gr_exec_ok). */
bool gsp_phys_backend_gr_ready(void);

/*
 * r420: true exactly while the GR submit path sleeps in a WEDGE-QUIET hold
 * (a deliberate, bounded wait for the sticky wedge to clear). The in-flight
 * forwarded request is NOT done during it, so the sema service's completion
 * deadlines (the 12 s GR release hold and the 3 s per-launch consumption
 * bound) pause while this returns true instead of authoring the launch's
 * release word under the hold (the r419 mid-boot stale-data escape).
 */
bool gsp_phys_gr_quiet_hold_active(void);

int gsp_phys_backend_guest_gr_submit(const struct gsp_phys_gr_submit *req,
				     struct gsp_phys_backend_copy_result *out);

/*
 * r1445 5c: true when a 3D stream launch (h_object / win3d_n identify the
 * window) would become a load-only MME carrier while the GR front-end is
 * not idle; the service's request gate then busy-defers (nothing emitted
 * or submitted, no release authored, candidate retried). Bounded per
 * prelude generation internally; sema_gl_mme_fe_defer=0 makes it a no-op.
 */
bool gsp_phys_gr_mme_fe_defer_wanted(u32 h_object, u32 win3d_n);

/*
 * Host-initiated MME pack-continuation carrier (sema_gl_mme_pack_carry).
 * The service pump peeks for a due carrier, then takes it (which re-validates
 * the live pack cursor/handle/golden state) and submits the synthetic
 * load-only request. On launch failure the service calls carry_failed so the
 * next client window re-emits from word 0; carry_cancel drops a carrier on a
 * non-launch path (queue failure etc.). All three are no-ops when no carrier
 * is armed.
 */
bool gsp_phys_gr_mme_carry_peek(u32 *h_object);
bool gsp_phys_gr_mme_carry_ctx_alive(u32 h_object);
bool gsp_phys_gr_mme_carry_take(u32 h_object, u32 *gen, u32 *off,
				u32 *maxa);
void gsp_phys_gr_mme_carry_cancel(const char *reason);
void gsp_phys_gr_mme_carry_failed(int rc);

/*
 * Saved-window release carrier (sema_gl_mme_pack_release). The booter saves
 * the raw window + launch capture at a held-call window; once the packed
 * program completes and no client window consumed the release within the
 * settle grace, the service pump peeks for a due release, takes it
 * (re-validating residency/handle) and queues the synthetic release request.
 * release_fill() copies the saved capture into the caller's submit request
 * (stream points at the saved kernel window); the work item then submits it
 * through the normal fill/build path with the CALL runs released.
 */
bool gsp_phys_gr_mme_release_peek(u32 *h_object);
bool gsp_phys_gr_mme_release_waiting(void);
bool gsp_phys_gr_mme_release_owed_for(u32 h_object);
bool gsp_phys_gr_mme_release_chain_enabled(void);
bool gsp_phys_gr_mme_release_take(u32 h_object, u32 *held, u32 *win);
void gsp_phys_gr_mme_release_rearm(void);
bool gsp_phys_gr_mme_release_is_arming(u32 h, u64 push);
void gsp_phys_gr_mme_release_cancel(const char *reason);
void gsp_phys_gr_mme_release_failed(int rc);
void gsp_phys_gr_mme_release_complete(void);
bool gsp_phys_gr_mme_release_fill(struct gsp_phys_gr_submit *out);

/* GR forwarding counters (submitted/verified/cancelled), plain reads. */
void gsp_phys_backend_gr_counters(u64 *submitted, u64 *ok, u64 *refused,
				  u64 *timed_out, u64 *pool_exhausted);


/*
 * P6c C3 fault observation/relay (gsp_phys_fault_relay=1; default off).
 *
 * gsp_phys_status_drain_fault() walks the unconsumed status-queue records with
 * the same validated stage-3e ring walk as the debugfs drain, decodes the
 * first OS_ERROR_LOG (function 0x1006) into *out, corroborates it with a
 * just-seen NOCAT journal record (function 0x1020, matched on errorCode ==
 * exceptType) and consumes everything it walked. *epoch (if given) receives
 * the fault epoch captured when that 0x1006 was consumed: the relay submit
 * path snapshots the same counter immediately before the doorbell, and a
 * fault is only relayed to the guest when its epoch is newer than the
 * snapshot. Returns 0 with out->valid true on a found fault, -ENODATA when
 * the walk completed without one, and -EINVAL/-EAGAIN/negative transport
 * errors like the read-only drain. Serialized with the other status-queue
 * walks by the internal walk mutex.
 *
 * gsp_phys_backend_ladder_channel_ids() reports the ladder channel's
 * runlistId/chid derived from the work-submit token (the same decomposition
 * the doorbell uses); false when no live ladder token exists.
 *
 * gsp_phys_backend_fault_counters() reads the observation counters: every
 * 0x1006 consumed by any walk (seen), drained faults refused because their
 * epoch was not newer than the submit snapshot (stale), faults returned
 * fresh by gsp_phys_status_drain_fault() (drained), 0x1006 records consumed
 * by a status wait for another function (wait_unmatched) and the current
 * fault epoch. Plain reads, safe from the debugfs show path.
 */
int gsp_phys_status_drain_fault(struct gsp_phys_fault_info *out, u32 *epoch);
bool gsp_phys_backend_ladder_channel_ids(u32 *runlist_id, u32 *chid);
void gsp_phys_backend_fault_counters(u64 *seen, u64 *stale, u64 *drained,
				     u64 *wait_unmatched, u32 *epoch);

/*
 * Command-queue TX: build a msgq record with the 570.144 element/rpc header
 * layout, splitting it into 1..16 4 KB elements when it does not fit one
 * (reference elemCount = ceil((48 + rpc.length) / 4096), each element copied
 * to its own slot, checksum folded over the whole record up to the
 * 8-byte-aligned length), validate the peer command read pointer
 * (status+rxHdrOff when the status header carries MSGQ_FLAGS_SWAP_RX, else
 * cmd+rxHdrOff) and the peer-derived free space, copy the record into the
 * next command-queue slot(s), publish the new writePtr under wmb() and ring
 * the GSP queue-head doorbell. Requires the stage-3d command-queue staging;
 * bounded and refuses (with a log) when the TX header does not match what was
 * staged or the ring cannot hold elemCount free elements. Does not touch WPR2
 * or the falcons.
 */
int gsp_phys_queue_tx_submit(void __iomem *bar0, u32 function,
			     const void *payload, u32 payload_len);

/*
 * Send NV_VGPU_MSG_FUNCTION_UNLOADING_GUEST_DRIVER (function 47) with a normal
 * unload payload (bInPMTransition=0, bGc6Entering=0, newLevel=0), then wait
 * (bounded, 10 s) for the GSP-RM processor to suspend the way
 * kgspWaitForProcessorSuspend_TU102 does: GSP falcon MAILBOX0 == 0x80000000.
 * Sends at most once per boot (tracked across release and the debugfs
 * trigger). Returns 0 only when the suspend was observed and all four
 * scratch14 handoff bits (24..27) read DONE, -EALREADY if already sent,
 * -EINVAL when stage 3d did not run or GSP-RM init-done (function 0x1001,
 * rpc_result 0) was never observed (an RPC before init-done can be dropped),
 * -ETIMEDOUT on the suspend bound and -EIO when the handoff bits are not all
 * DONE after the suspend. Never writes WPR2.
 */
int gsp_phys_boot_rm_unload(void __iomem *bar0);

/*
 * Module-owned debugfs files (dir "vgsp"), registered by
 * nv_vgpu_init() and removed by nv_vgpu_exit(). All file_operations carry
 * .owner = THIS_MODULE so an open fd pins the module:
 *   - "gsp-phys-unload-rpc" (write-only, mode 0200): writing "1" runs
 *     gsp_phys_boot_rm_unload() on a live claim; every other value or state
 *     (parameter off, GPU unclaimed, stage 3d not run, init-done not
 *     observed, already submitted) is a logged no-op.
 *   - "gsp-phys-rm-probe" (write-only, mode 0200): writing "1" runs one host
 *     RM probe cycle on a live, init-done claim: GET_GSP_STATIC_INFO
 *     (function 65, 4-byte request), and when no reply arrives,
 *     SET_GUEST_SYSTEM_INFO (function 1, 792-byte version payload) once
 *     followed by one GET_GSP_STATIC_INFO retry. Serialised with the unload
 *     trigger by the same mutex and bounded by the per-wait timeouts; never
 *     sends when init-done was not observed and never touches WPR2. The
 *     static-info reply is decoded into dmesg (internal handles, split-VA
 *     flag, BAR1/2 PDE bases, FB geometry, engine caps, SRIOV/board fields).
 *   - "gsp-phys-rm-call" (write-only, mode 0200): writing N (1..4) runs the
 *     host RM client ladder cumulatively through stage N on a live, init-done
 *     claim and remembers the reached stage for the rest of the session:
 *     stage 1 allocates NV01_ROOT -> NV01_DEVICE_0 -> NV20_SUBDEVICE_0
 *     (function 103); stage 2 allocates and registers the nine DMA buffers
 *     (function 4, NV01_MEMORY_LIST_SYSTEM with real PFNs); stage 3 allocates
 *     KEPLER_CHANNEL_GROUP_A (COPY0) and TURING_CHANNEL_GPFIFO_A with the
 *     physical instance/userd/ramfc/mthdbuf descriptors then requests the
 *     work-submit token (function 76); stage 4 schedules the channel, writes
 *     the CE method block plus GPFIFO entry and USERD GP_PUT, rings the PF
 *     channel doorbell and polls the sysmem semaphore for a real 4 KB
 *     sysmem-to-sysmem copy (function 76 + the CE doorbell path). Writing 5
 *     is the alternative stage-1 path: it adopts the
 *     hInternalClient/hInternalDevice/hInternalSubdevice handles from the
 *     session's decoded GspStaticConfigInfo (running the fn1+fn65 probe cycle
 *     inline first when needed), marks stage 1 satisfied, and a following
 *     write of 4 runs stages 2-4 against the adopted handles. On a failed
 *     reply (rpc_result != 0, e.g. the fn103 NV01_ROOT rejection) the RPC
 *     helper logs the payload words at +0/+16/+32 and the first 64 payload
 *     bytes in bounded hex. Serialised with the other triggers by
 *     gsp_phys_rm_lock, per-RPC bounded (2000 ms), aborts at the first
 *     failure with no object teardown (UNLOAD + rmmod is the fail-safe),
 *     never touches WPR2, and is inert until the file is written. Ladder
 *     buffers are freed by gsp_phys_boot_staging_free() on release. With
 *     gsp_phys_guest_mem=1 and a GPA pinned through gsp-phys-guest-gpa,
 *     writing 7 (G2H, guest read) and then 6 (W2G, guest write) additionally
 *     run one 4 KB CE copy each against that guest RAM page: the GPA is
 *     re-translated through the active mdev's VFIO type-1 domain at trigger
 *     time, the physical device's domain must be identity, and the copy runs
 *     through the P6b fresh 128 B scratch-line path (one never-reused line
 *     per pair; the internal trigger variant of the guest-copy backend, so
 *     gsp_phys_work_forward is not required), so a host PA that changed since
 *     the pin cannot be shadowed by an engine-cached PTE fetch. The result is
 *     verified with a direct-map memcmp. Both directions are gated on a live
 *     READY claim, ladder stage >= 3 and the pinned GPA; every refusal is a
 *     logged no-op and no guest byte is touched unless G2H already proved
 *     the translation. With gsp_phys_rmcall_engine=1 the stage-3 snapshot
 *     selects the GR0 engine for the same ladder: the TSG/channel carry
 *     engineType 1, the channel walk is a single no-retry V5 attempt, a
 *     TURING_COMPUTE_A (0xc5c0) engine object is allocated on the channel,
 *     and the GR engine-context MAIN buffer is queried (device context
 *     properties + subdevice MAX_SUBCONTEXT_PER_GROUP), allocated as one
 *     contiguous zeroed sysmem buffer, mapped through fresh PDB slots above
 *     the guest scratch pool and promoted with NV2080_CTRL_CMD_GPU_PROMOTE_CTX
 *     carrying both its PA (bInitialize) and VAS VA (bNonmapped=0) so the
 *     server commits ENG_CTX_VALID before BIND uses engineType 1; stage 4
 *     then releases a GR semaphore instead of copying (logged as REAL GR SEM
 *     OK / REAL GR SEM FAILED); all CE forwarding paths refuse once per
 *     staging. Every context query/allocation/promote failure aborts the
 *     ladder with no retry and the context buffer is freed by
 *     gsp_phys_boot_staging_free() on release. Writing 9 re-runs one GR
 *     semaphore release on an already-built GR ladder without a full stage
 *     cycle (no RPC; requires the GR object and work-submit token).
 *   - "gsp-phys-guest-gpa" (write-only, mode 0200): pin the one guest RAM
 *     GPA ("0x<hex>", 4 KB page-aligned) that the rm-call guest directions
 *     may touch. One GPA per boot (a second different GPA is refused:
 *     stale-GMMU-TLB safety); the pin is cleared with the ladder state on
 *     release/re-prime.
 *   - "gsp-phys-log-dump" (read-only, mode 0444): dumps the LOGINIT and
 *     LOGRM libos task-log host buffers allocated at stage-3d prime. Per
 *     buffer: a one-line header (name, allocated size, kernel VA, DMA
 *     address), the raw content as "%08x: %08x ..." hex lines (bounded to
 *     the allocated size and 64 KB per buffer; authoritative for offline
 *     decoding with the evidence tree's decode_logs.py) and a decoded view
 *     derived from the known libos record format (word[0]=put pointer,
 *     records {args..., metadata_ptr, timestamp}, last <=60 timestamp-like
 *     records). Read-only: no buffer byte is modified.
 *   - "gsp-phys-state" (read-only, mode 0444): seq_file snapshot of the
 *     claimed/booted state (falcon registers, scratch14, both queue TX
 *     headers, a bounded read-only status-ring walk, the stage flags and the
 *     last RM probe result). It returns a one-line status instead of
 *     touching hardware when the device is not claimed or the stage-3d
 *     staging is not primed, never writes and never advances the host
 *     status-queue readPtr (no consumption).
 */
int gsp_phys_boot_debugfs_init(void);
void gsp_phys_boot_debugfs_fini(void);

/* eng40: invalidate the per-channel MME pack-completion state on a channel
 * registration (fresh engine context); no-op unless the pack_keep_gen +
 * golden_force A/B knobs are on. */
void gsp_phys_gr_mme_chan_ctx_reset(u32 h);

#endif /* GSP_PHYS_BOOTER_H */
