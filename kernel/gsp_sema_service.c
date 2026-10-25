// SPDX-License-Identifier: GPL-2.0
/*
 * gsp_sema_service.c - emulated GPU progress service.
 *
 * The guest's UVM (and, later, other clients) submits "pushes" into GPU memory
 * that end with a copy-engine semaphore release: a method group
 * (SET_SEMAPHORE_A/B/PAYLOAD + LAUNCH_DMA) that, on real hardware, makes the
 * engine write a payload into a semaphore in system memory. UVM then waits for
 * that value.
 *
 * A real GPU performs those writes. Our emulation must too, or every UVM tracker
 * wait times out. This service does it without any cooperation from the guest
 * driver:
 *
 *   1. Discover the GPU-VA -> guest-PA relationship from the guest's own
 *      bookkeeping. UVM/RM keep structures that record, for each allocation,
 *      both its GPU VA and its kernel CPU VA (the CPU VA is a direct-map
 *      address). We first learn the direct-map base from self-referential
 *      structures in guest memory, then collect {cpu_va, gpu_va} pairs.
 *
 *   2. Scan the mapped pages for semaphore-release method groups and apply
 *      them: write the payload to the semaphore's guest-physical slot, in
 *      order (only when the slot currently holds payload-1).
 *
 * Everything runs from a kthread: the hypervisor's guest-DMA interface
 * (vfio_dma_rw) only works when current->mm is NULL (kthread) or matches the
 * mapping's mm (the hypervisor process).
 *
 * This file is part of the host-side device emulation; see
 * open-iov/docs/03-architecture/06-host-module-and-hybrid-model.md.
 */

#define pr_fmt(fmt) "vgsp-sema: " fmt

#include <linux/kthread.h>
#include <linux/bitmap.h>
#include <linux/delay.h>
#include <linux/slab.h>
#include <linux/vfio.h>
#include <linux/jiffies.h>
#include <linux/mutex.h>
#include <linux/sort.h>
#include <linux/bitmap.h>
#include <linux/workqueue.h>
#include <linux/mm.h>
#include <linux/vmalloc.h>
#include <asm/unaligned.h>

#include "nvidia-vgpu-vfio.h"
#include "gsp_sema_service.h"
#include "gsp_rm_emulation.h"
#include "gsp_phys_booter.h"
#include "gsp_phys_gpu.h"
#include "gsp_cuda_bridge.h"

/*
 * ISSUE-0002 (r75b): bounds for accesses through the emulated vidmem shadow
 * at vgpu->bars[1].vaddr. The shadow is sized by the mdev type
 * (nv_vgpu_fb_emul_size: 512M/1G/2G) while vgpu->bars[1].size is the physical
 * BAR1 aperture exposed to the guest (256M on TU104). Every bounds check that
 * guards a shadow dereference must use the shadow size: a legitimate guest
 * vidmem offset above the aperture (the pma scrub memset at 262M in a second/
 * third CUDA session) was rejected as -EINVAL against the aperture bound and
 * the client froze in scrubCheckAndWaitForSize. Using the shadow size is also
 * the safe direction in the inverse case: an aperture larger than the shadow
 * would otherwise let a check pass past the vzalloc'd buffer.
 */
static inline u64 svc_fb_shadow_size(const struct nv_vgpu_device *vgpu)
{
	return nv_vgpu_fb_emul_size(vgpu);
}

#define SEMA_MAP_MAX		65536
#define SEMA_MAP_SIZE_BITS	16
#define SEMA_PAGE_SIZE		4096
#define SEMA_PAGE_SHIFT		12
/*
 * Highest guest-physical address the service scans / accepts translations for.
 * A 4 GB guest puts its RAM low plus a remapped window above 4 GB (the PCI
 * hole), so the top of RAM is around 6 GB, not 4 GB. Anything below this is
 * RAM; the emulated vidmem lives in its own aperture and must not be confused
 * with it.
 */
#define SEMA_PA_MAX		0x180000000ULL
#define SEMA_SCAN_PAGES_MAX	0x20000	/* 512 MB worth of pages per pass */

/* Plausible GPU VA window for the client's system-memory objects (Turing). */
#define SEMA_VA_LO		0x100000000ULL
#define SEMA_VA_HI		0x2000000000ULL

/* Canonical kernel virtual address range (x86_64). */
#define KVA_LO			0xffff800000000000ULL
#define KVA_HI			0xffffc00000000000ULL

/*
 * r534: guest-read granularity for the full-RAM discovery scan
 * (svc_scan_pass). Hoisted here because the scan is defined before the
 * push-apply window that used to own the define.
 */
#define SVC_SCAN_CHUNK	(64 * 1024)	/* 16 pages per guest read */

/*
 * INC_METHOD header for the CE semaphore group. Observed value 0x20038090:
 *   bits [31:28] opcode/const, [23:16] count = 3, lower bits encode
 *   (address >> 2) == 0x240 plus subchannel flags (0x8000 in the observed
 *   header). Match on count == 3 and (address >> 2) low byte == 0x90.
 */
#define CE_SEMA_HDR_ADDR	0x90
#define CE_SEMA_HDR_COUNT	3
/* LAUNCH_DMA group that follows: observed 0x200180c0 (count 1, low byte 0xc0) */
#define CE_DMA_HDR_ADDR		0xc0
#define CE_DMA_HDR_COUNT	1

/*
 * Channel/host class (C46F) semaphore release, written by pushes on a
 * compute channel as one five-dword run starting at SEM_ADDR_LO:
 *   [LO][HI][PAYLOAD_LO][PAYLOAD_HI][EXECUTE]
 * This is the form core CUDA uses for its own progress semaphores; the CE
 * form above is what UVM pushes on a copy channel.
 */
#define HOST_M_SEM_ADDR_LO	0x5c
#define HOST_SEM_OP_RELEASE	1
#define HOST_SEM_OP_REDUCTION	6

/*
 * SET_REPORT_SEMAPHORE_A..D: four contiguous words pushed after each other
 * { offset_upper[7:0], offset_lower[31:0], payload, operation } and shared
 * by the TURING and later classes. RELEASE (0) ends the push.
 */
#define HOST_M_REPORT_SEM_A	0x1b00
#define HOST_M_REPORT_SEM_B	0x1b04
#define HOST_M_REPORT_SEM_C	0x1b08
#define HOST_M_REPORT_SEM_D	0x1b0c
#define HOST_RS_OP_MASK		0x3
#define HOST_RS_OP_RELEASE	0

struct sema_map_entry {
	u64 gpu_page;	/* GPU VA, page aligned */
	u64 pa_page;	/* guest PA, page aligned */
};

/* ------------------------------------------------------------------ */
/* registered channels (GPFIFO-driven execution)                       */
/* ------------------------------------------------------------------ */

#define SVC_MAX_CHANNELS	128
/*
 * Fixed GR completion-counter pool total for the emulated device profile:
 * the client allocates this many GR channels and zips them in ascending
 * handle order onto descending 0x10-byte counter slots, so rank r owns
 * slot 0x20400fec0 + (TOTAL-1-r)*0x10. The live channel count must never
 * be used here: channels register progressively, and an early pass with a
 * partial count claims the slots that the full mapping needs for later
 * ranks (observed: ranks 6..9 installed at the n_gr=16 mapping, then every
 * later rank's correct slot was already owned and rejected, no GR counter
 * was ever published and the client's tracker never advanced).
 */
#define SVC_GR_COUNTER_TOTAL	20
#define SVC_GPFIFO_ENTRY_SIZE	8
/* GPFIFO slots tracked for the increment-release one-shot bitmap. The rings
 * are 1024 entries in practice; the cap only bounds the per-channel state. */
#define SVC_GPFIFO_MAX_BITS	1024
#define SVC_ENTRY_NONE		0xFFFFFFFFu
#define SVC_PUSH_MAX		(256 * 1024)

/* USERD control block (NvA06FControl / KeplerAControlGPFifo) */
#define SVC_USERD_GP_GET	0x88
#define SVC_USERD_GP_PUT	0x8c

/*
 * r496b: guest-RAM ring content scan (see gr_ram_cursor in struct
 * svc_channel) and the VRAM USERD shape scan (svc_chan_userd). One scan
 * slice per service pass so the service thread stays responsive.
 */
#define SVC_GR_RAM_SLICE	(512ULL << 20)	/* guest RAM per pass */
#define SVC_GR_RAM_PASS_MAX	16		/* slices before giving up */
#define SVC_GR_RAM_WIN		(2ULL << 20)	/* allocation window pinned */

struct svc_channel {
	bool	valid;
	u32	session_gen;	/* m176: session generation this entry was
				 * created in; learned PA state (counter_pa/
				 * release_pa) is only inherited on a re-
				 * registration within the same generation, so
				 * a recycled handle from a previous client can
				 * never keep the dead session's write targets */
	struct nv_vgpu_device *vgpu;	/* owning mdev (guest session); the
					 * table is keyed by (vgpu, h_object)
					 * because two guests' stock allocators
					 * choose identical handles */
	u32	h_object;
	u32	engine_type;
	u32	cid;		/* RM channel id (doorbell token vector) */
	u8	ce_index;	/* rank among the live CE channels (creation order) */
	u8	gr_index;	/* rank among the live GR channels (creation order) */
	u64	gpfifo_va;
	u32	gpfifo_entries;
	u64	userd_pa;
	u32	userd_as;	/* NV_ADDR_SYSMEM / NV_ADDR_FBMEM */
	bool	userd_ok;	/* userd_pa reads a plausible put/get */
	bool	userd_wait_fresh;
				/* ISSUE-0002 r48: the layout USERD was accepted
				 * with a PUT >= 2, i.e. with entries visible at
				 * discovery that can only be the PREVIOUS
				 * session's residual state (a fresh channel's
				 * first push always publishes PUT <= 1, and the
				 * client waits for that push's release before a
				 * second one). last_get was seeded past the
				 * residual entries; the guest's own counter
				 * reset (PUT dropping below put_prev) resyncs
				 * last_get to slot 0 so the live first push is
				 * processed instead of skipped. */
	bool	gr_pub_armed;	/* mm2 (r207/r208 second-client hang): a GR
				 * channel's completion word may only receive a
				 * GP_PUT publish after the channel has been
				 * proven to belong to the CURRENT session. A
				 * GR ring/USERD surviving in its fixed VRAM
				 * slot from the previous session reads a
				 * residual put at discovery (e.g. 109/112);
				 * publishing that residual put into the
				 * channel's own word (8c634144 made the target
				 * release_pa - the client's waited word) while
				 * the stale ring is consumed poisons the fresh
				 * client's UVM tracking semaphore: its
				 * completed_value observes a far-forward
				 * payload, the later reset/release sequence is
				 * a >MAX_JUMP (2*entries) downward observation,
				 * and the fresh session's first waits wedge
				 * (matmul: one GR push per channel then 242 s
				 * silent). Armed when a GR channel is seen with
				 * put <= 1 (pristine ring) or when the fresh-
				 * put-drop rewind proves a session switch; the
				 * rewind also voids any publish state the
				 * stale pass advanced. */
	bool	logged;		/* one state log per channel */
	bool	pool_rel_seen;	/* ISSUE-0002 r70: a pool release word for
				 * this channel has been read through a
				 * translated source at least once in this
				 * session. The residue rule (first release of
				 * a fresh channel whose word reads far ahead
				 * of the payload) must fire on the FIRST
				 * translated read only: the rescue path can
				 * consume entry 0 (submissions++) before the
				 * pool pin lands, the pin batch then rewinds
				 * last_get, and the re-decode is no longer a
				 * fresh channel by submissions - but it still
				 * is by this flag. */
	u64	instance_pa;
	u64	notifier_pa;	/* error notifier: NvNotification slots */
	u32	notifier_as;
	u64	notified;	/* work-submit-token notifications completed */
	/*
	 * P6c C3: after the fault relay writes the error notifier, the pump's
	 * per-pass completion clear must not clobber it before the guest
	 * observes it. Latched until the guest ack reads back clear
	 * (status==0 && info32==0), the GPFIFO put advances, or the hard
	 * expiry passes.
	 */
	bool	notifier_err;
	unsigned long notifier_err_until;
	u32	notifier_err_put;
	u32	last_get;	/* next GPFIFO entry we have still to run */
	u64	submissions;	/* GPFIFO entries executed */
	DECLARE_BITMAP(rel_done, SVC_GPFIFO_MAX_BITS);
				/* GPFIFO slots whose increment release was
				 * already applied: a pin-batch rewind replays
				 * entries, and an INC release must not advance
				 * the tracking semaphore twice for one push */
	u32	expected_sem_payload;	/* next semaphore payload we expect for this channel's tracking sem */
	u32	entry_want;	/* expected_sem_payload when the pending GPFIFO
				 * entry was first examined: if the pool has
				 * advanced past it since, the entry's release
				 * was already delivered by another path (the
				 * content sweep) and the entry can be consumed
				 * immediately instead of waiting out the grace
				 * window (observed: one 8 s grace per push,
				 * serializing the runtime init) */
	DECLARE_BITMAP(slot_done_epoch, SVC_GPFIFO_MAX_BITS);
	u8	slot_pend_tries[SVC_GPFIFO_MAX_BITS];	/* fail4 r308: bounded
				* re-holds of a denied device-dst copy slot */
	u32	counter_gen;	/* r311: session generation that authored the
				* completion word (guards the residue zero) */
				/* GPFIFO slots already consumed in the current
				 * put epoch (the client's put value since it
				 * last wrapped). A pin-batch rewind replays
				 * consumed entries; re-processing an old one
				 * runs a futile rescue and holds the pump for
				 * a full grace window per replay (observed:
				 * the first push re-skipped twice, 38 s
				 * apart, gating every later entry). Cleared
				 * when put wraps, so a recycled slot in the
				 * next epoch is processed normally. */
	u64	slot_ops_ident[SVC_GPFIFO_MAX_BITS];
				/* Raw GPFIFO entry words (e0 | e1<<32) whose
				 * operations were last executed from this
				 * slot. A rewind replay of the same entry
				 * (same words) must NOT re-run its ops: CE
				 * copies read a guest staging buffer the
				 * client refills per chunk, so re-executing
				 * a consumed copy writes the wrong chunk
				 * (observed: HtoD copies replayed after the
				 * staging buffer moved on, corrupting the
				 * vadd input). Releases still re-apply; only
				 * op execution is once per entry identity.
				 * 0 = no entry executed from this slot yet. */
	u64	slot_ops_done[SVC_GPFIFO_MAX_BITS];
				/* Bitmap (operations 0..63) of decoded ops
				 * whose work already ran for the identity in
				 * slot_ops_ident. An entry held because one
				 * operand's targeted scan was still running
				 * is decoded again on retry; without this,
				 * the successful ops re-run against a
				 * since-refilled staging buffer (observed:
				 * the second vadd input half written into
				 * the first via a retried HtoD copy). */
	u8	slot_ops_complete[SVC_GPFIFO_MAX_BITS];
				/* The pass that recorded the identity ran to
				 * the end with no operand left pending, so a
				 * replay suppresses every op. When clear, the
				 * done bitmap decides per op (retry path). */
	bool	ever_ops;	/* r611: this channel has decoded at least one
				 * transfer op (copy/fill), i.e. it carries the
				 * client's stream-ordered memory work. The r607
				 * stream-order watermark considers only such
				 * channels: a sibling GR LAUNCH channel's ring
				 * legitimately holds future launches, and
				 * deferring on those creates mutual deferral
				 * between the client's own launch channels
				 * (streams2: launches on h=0x5c00001f/23 each
				 * saw the other's unconsumed entry, burned the
				 * 15 s cap and were refused fail-closed - the
				 * r610c stream class red). Measured r606/r609/
				 * r610c: op-decoding channels are exactly the
				 * copy ranks (0x5c000059 family) and the CE
				 * ranks; launch channels decode no ops. */
	u64	slot_ops_hash[SVC_GPFIFO_MAX_BITS];
				/* Content witness for slot_ops_ident: the
				 * FNV-1a hash of the push bytes the identity
				 * was recorded from. Entry words alone are
				 * not enough - a client that rewrites its
				 * push buffer in place reuses the same (VA,
				 * length) words, and suppressing that new
				 * entry's ops loses its work (observed: a
				 * suppressed rewritten push left a staged
				 * chunk overwritten and the vadd input
				 * shifted by one chunk). Suppression requires
				 * the content to match too. */
	u32	put_prev;	/* put value at the previous pass (wrap detect) */
	u64	last_rel_va;	/* last tracking-sem VA seen in a readable push */
	u32	logged_expected;	/* last pool value logged (rate limit) */
	unsigned long rescue_last;	/* rate limit for the full-RAM rescue scan */
	u32	rescue_fail;	/* consecutive failed rescues for the entry */
	unsigned long push_hold_until;	/* absolute deadline of the bounded
					 * work-before-release hold for an
					 * unreadable CE entry (0 = none) */
	unsigned long defer_since;	/* first failure of the pending GR entry
					 * (0 = none): the entry is left pending
					 * for the GR grace window so a late
					 * window pin can still make it readable */
	u64	counter_pa;	/* guest PA of the u32 GPU completion counter
				 * (registered via the sema_counter debug param);
				 * 0 = not registered */
	u64	release_pa;	/* guest PA the push's REPORT_SEM release
				 * writes (learned from the release VA); the
				 * publish targets counter_pa instead, so both
				 * families of the counter page get written
				 * (SA-COUNTER FORENSICS-grv7-counter F1) */
	u64	release_va;	/* r378: the release VA release_pa was learned
				 * from, kept so a late write (stale-recover
				 * zero) can re-validate the target through
				 * gsp_sema_write_guard before it lands */
	u32	counter_last;	/* last value published to counter_pa */
	u64	pushpg_va;	/* last push page logged as pin-vs-window
				 * divergent (rate limit: one line per page) */
	u8	pushpg_n;	/* pushpg lines emitted for this channel (cap) */
	u64	unread_va;	/* entry VA inside its expensive-wait window
				 * (read + rescue + hold were already paid
				 * for it); pin-batch rewinds replay entries
				 * and must not pay that again per replay
				 * (observed: 223 replays of one 12.8 KB
				 * entry in 9 s, starving the other
				 * channels). A fresh injected/validated
				 * pin, a new put, or window expiry releases
				 * the wait. 0 = none */
	u32	unread_idx;	/* GPFIFO slot of unread_va: identity for the
				 * cheap-wait guard (the ring put advances
				 * while the entry is pending, so the put is
				 * not a stable identity) */
	unsigned long unread_until;	/* expiry of the cheap-wait window */
	unsigned long put_log_at;	/* next per-channel put snapshot (diag) */
	u64	unread_ipin_pa;	/* injected-pin PA when the cheap-wait window
				 * opened: a replay waits cheaply while the same
				 * (possibly wrong) injection is all there is,
				 * and re-runs the rescue only when a different
				 * translation appears (0 = none seen) */
	u32	content_max;	/* highest release payload the content scans
				 * have seen for this channel's slot: the
				 * real push watermark, used to re-sync a
				 * drifted expectation instead of demanding
				 * content that does not exist yet */
	u32	pending_rel_pay;	/* release payload decoded while counter_pa
				 * was still unknown (the injected pin for the
				 * counter page can land a moment after the
				 * first push decode); flushed as soon as the
				 * slot is registered. 0 = none */
	u32	pending_rel_inc;	/* 1 = the queued release is an increment
				 * (add payload to the slot), 0 = absolute */
	u32	relearn_n;	/* counter-slot re-registrations seen for this
				 * channel: a healthy GR setup re-learns each
				 * slot a bounded number of times, while a
				 * clobbered slot loops forever (storm
				 * detector) */
	unsigned long gr_hold_until;	/* m150: GR data-arg retry window expiry */
	u32	gr_hold_idx;	/* GPFIFO slot the window was armed for (identity:
				 * an entry holds at most once, then is consumed
				 * even if still unresolved - bounded zeros, never
				 * a hang); m156: re-held while the window is
				 * live so a busy forward gets its real retry */
	/*
	 * r509: one-shot verdict of the absolute bound. The expiry call
	 * pushes the deadline (so the hold window restarts) and latches this
	 * flag; the r351 retry-forward block consumes it within the same
	 * pass. Without the latch the two call sites in one pass could not
	 * both observe the expiry (the first push of the deadline made the
	 * second call see a fresh window - r213-r215's arming bug in
	 * reverse).
	 */
	bool		gr_hold_bound_hit;
	unsigned long gr_hold_deadline;	/* GRFIX FIX1b: hard expiry of the data-
				 * stalled hold for gr_hold_dead_va.
				 * Fixed once on the first hold of that
				 * launch push VA and NEVER moved while
				 * the launch stays held; when it passes
				 * the launch proceeds (pre-8b058884
				 * behaviour), so the guest can never
				 * wait unboundedly. Keyed by the launch
				 * VA, not the GPFIFO slot: pin-batch
				 * rewinds re-decode one launch at
				 * different slot indices (r213:
				 * entry 107 -> 107 -> 99), which
				 * re-armed a slot-keyed deadline on
				 * every pass. */
	u64	gr_hold_dead_va;	/* launch push VA the bound belongs to */
	unsigned long gr_hold_dead_since;	/* first-hold stamp (waited_ms) */
	bool	gr_hold_exp_logged;	/* one GRFILL-EXPIRED line per launch */
	u64	opdef_hold_dead_va;	/* r361: launch push VA the opdef bound
					 * belongs to (slot-keyed `since` is
					 * defeated by rewind replays) */
	unsigned long opdef_hold_deadline;	/* absolute opdef hold expiry */
	bool	opdef_hold_exp_logged;	/* one OPDEF-EXPIRED line per launch */
	u32	gr_rehold_idx;	/* m156: slot whose next decode must force a
				 * fresh launch capture (a held entry is
				 * re-decoded as a replay, which suppresses
				 * the capture; forcing it lets a deferred
				 * launch be forwarded once the engine's
				 * in-flight work completes) */
	u32	gr_nocap_idx;	/* m164 CLASS-2: slot in the no-capture hold
				 * (a readable launch push whose decode saw
				 * QMD words but built no candidate) */
	u32	gr_nocap_replay;/* 1 = window opened on a replay decode */
	u64	gr_nocap_va;	/* push VA the window was opened for */
	unsigned long gr_nocap_since;	/* absolute first-seen stamp */
	/*
	 * r496b (X/GL kernel-RM sysmem channel): ring discovery by content in
	 * guest RAM. The CPU RM maps sysmem objects locally (no
	 * SET_PAGE_DIRECTORY, no rm_mem record carrying the ring VA), so
	 * svc_lookup_trusted cannot name the ring page; the driver's kickoff
	 * GPFIFO entries {pushbuffer VA, len} identify it instead. The scan
	 * is sliced (SVC_GR_RAM_SLICE per pass) and cursor-resumed so the
	 * service thread stays responsive.
	 */
	u64	gr_ram_cursor;	/* resume point of the content scan */
	u8	gr_ram_passes;	/* slices walked so far */
	bool	gr_ram_logged;	/* one discovery line per channel */
	/*
	 * r496e: true when the ring was found by the RAM content scan (a
	 * kernel-RM sysmem channel - the X/GL 3D channel). Such a channel's
	 * pushes are 2D/3D method streams the emulation does not execute;
	 * the correct model is consume-and-apply-releases: no QMD capture,
	 * no launch forward, no no-capture hold. Also allows an all-zero
	 * NOP push (the driver's pushbuffer sanity test writes exactly one
	 * zero dword) to be consumed as the no-op it is.
	 */
	bool	gr_ram_ring;
	/*
	 * r496b: the FB-scan USERD (see svc_userd_fb_scan). Latched when the
	 * registered/ring-derived candidates all fail; the scan validates the
	 * hit against the ring entries the put claims, so a foreign channel's
	 * USERD cannot be adopted. Bounded retries: the driver kicks off a
	 * few passes after channel registration, so a scan before the first
	 * put must not retire the discovery.
	 */
	u8	userd_scans;
	/*
	 * r471: the completion-counter publish must never advance the
	 * guest's word past a push whose content was still unwritten when
	 * the entry was consumed (the streams_events staging-reuse
	 * corruption: the publish satisfied the client's D2H wait before
	 * its copy ran, and the readback drained a staging buffer that
	 * still held the PREVIOUS copy's bytes). Lowest ring slot consumed
	 * with all-zero content; 0 = none. Cleared when a later decode of
	 * a GR push reads non-zero content (the content landed - the rewinds
	 * re-read entries constantly, so this heals within a pass or two).
	 */
	u32	gr_bad_put;
	/*
	 * STALLFREE r225: stale-epoch / stale-replay wedge watchdog. A
	 * channel that cannot make forward progress (last_get pinned behind
	 * put, or a residual session put that never drops) is detected here
	 * and recovered instead of spinning. All fields MUST be in the pump
	 * snapshot write-back list (GRFIX NOTE).
	 */
	u64	wd_last_get;	/* last_get at the window start */
	u64	wd_put;		/* put at the window start */
	u64	wd_sub;		/* submissions at the window start */
	unsigned long wd_since;	/* window start (0 = no window) */
	unsigned long wd_rewind_off_until;	/* pin-batch rewind cooldown */
};

/*
 * Push pages we have actually seen work in. Pushbuffer pools are recycled, so
 * once a page has carried a push it is a much better scan candidate than the
 * rest of guest RAM or even the whole VA map.
 */
#define SEMA_HOT_PAGES		(SEMA_PA_MAX >> SEMA_PAGE_SHIFT)
static unsigned long svc_hot[BITS_TO_LONGS(SEMA_HOT_PAGES)];
static u32 svc_map_hash[SEMA_MAP_MAX * 2];

/* VA spaces whose page directory the driver published / learned VA->PA pairs. */
#define SVC_MAX_VASPACES	8
#define SVC_LAT_MAX		65536

/*
 * Pinned VA->PA translations: translations a session has verified by hand
 * (debug injection) and that must not be evicted by the learned cache, which
 * is content-addressed and gets thrashed by the lookup stream.
 */
#define SVC_PIN_SLOTS		(1u << 17)
/*
 * Linear-probe window for the pin table. The table is now the primary
 * VA->PA store (push-buffer regions and bridged client mappings add
 * thousands of pages at a time), so a short window would silently drop
 * inserts and mis-resolve lookups once it is half full. Drops are counted
 * (pin_drop) instead of being invisible.
 */
#define SVC_PIN_PROBE		128
/*
 * Host-injected translations (debug `sema_map_add`): authoritative, never
 * overwritten by self-discovery, checked before every other source. The GR
 * push-buffer window pins thousands of client pages per boot (one entry per
 * 4 KB page), so the table must hold them plus the CE push-buffer region
 * (4096 pages) without dropping inserts.
 */
#define SVC_IPIN_SLOTS		(1u << 15)
#define SVC_IPIN_PROBE		64

struct svc_pin {
	u64 va_page;
	u64 pa_page;
	int ap;		/* SVC_APERTURE_* of the mapped page */
	u8 win;		/* linear push-window guess (svc_pb_pair): the page
			 * was NOT read back, only its window base was. Push
			 * reads skip these and resolve each page themselves;
			 * every other path still uses them as before. */
};

struct svc_vaspace {
	bool	valid;
	u32	h_vaspace;
	u64	pdb;
	u32	entries;	/* root entry count */
	int	ap;		/* SVC_APERTURE_* of the directory itself */
	unsigned long stamp;	/* r459: last registration/use; LRU evict
				 * when the table is full (a stale entry from
				 * a dead client otherwise blocks every new
				 * client after the 8th registration: the
				 * mid-boot walk failure that made the 10th+
				 * client's copies fail rc=-2) */
};

struct svc_lat {
	bool	valid;
	u64	va;
	u64	addr;
	int	ap;		/* SVC_APERTURE_* */
};

static void svc_mark_hot(u64 pa)
{
	u64 page = pa >> SEMA_PAGE_SHIFT;

	if (page < SEMA_HOT_PAGES)
		set_bit(page, svc_hot);
}

/*
 * Push-buffer base pages found by content.
 *
 * Every channel's first push starts at its push-buffer base and is
 * structurally identical across channels: a SET_OBJECT on subchannel 0, a
 * SET_OBJECT on the compute subchannel (4), then the channel's tracking
 * semaphore release at page offset 0x10 with payload 1. The release target's
 * in-page offset selects the channel (0x00, 0x04, ... one slot per channel),
 * so finding that group in a page names both the page (the channel's
 * push-buffer base) and the channel (its slot).
 */
#define SVC_PB_MAX	32
struct svc_pb_hit {
	u64	pa_page;
	u64	va;		/* push-buffer base VA, once paired with a channel */
	u32	slot;
};

static struct svc_pb_hit svc_pb[SVC_PB_MAX];
static u32 svc_pb_n;
static u32 svc_ring_n;

/*
 * ISSUE-0002 multi-session: every translation source below (the merged scan
 * map, the pinned push-buffer pairs, the discovered page-directory latch and
 * the rebuilt direct_base) is learned from the live client's own page tables
 * and push content. When the last channel of a client closes, a later client
 * runs in a new UVM VA space that reuses the same VAs backed by new pages;
 * anything learned from the previous session then answers for the wrong
 * session (resolutions miss, releases queue in svc_pending and the new
 * client spins). One clean boot always works, so make the next session look
 * like one: when the channel set empties, request a flush and let the next
 * rebuild start from the same empty state as a fresh boot.
 *
 * Dual-guest staging (goal 1.0): the discovery tables are still shared
 * between guests (per-guest learned tables are the staged G4 remainder), so
 * the flush is requested only when the channel set is globally empty. The
 * active decision is made per guest (svc_guests below): one guest closing
 * its last channel never flushes while another guest still has live
 * channels - otherwise the departing guest would wipe the live guest's
 * pins/maps and stall it. Single-guest behaviour is unchanged: the one
 * guest's last-channel close is also the global empty transition.
 */
static u8 svc_sess_flush;
static u8 svc_guest_reset_req;	/* m177: guest RM reload; wiped on svc thread */
static u8 svc_sess_active;	/* a channel of a session has registered (until flush) */
static u32 svc_sess_gen;	/* m176: bumped by every executed session flush;
				 * stamps channels/scrubbers so per-session learned
				 * state is never inherited by a recycled handle */
static struct completion svc_sess_flush_done;	/* a pending flush has executed */
static unsigned long svc_ring_done;	/* CE ranks whose ring is pinned (session state) */

/* Per-guest session records (one per open mdev; see SVC_MAX_CHANNELS for the channel cap). */
#define SVC_MAX_GUESTS		8
struct svc_guest_sess {
	struct nv_vgpu_device	*vgpu;		/* NULL = free slot */
	bool			active;		/* a channel of this guest is
						 * registered until this guest's
						 * last channel closes */
	u64			last_build;	/* per-guest svc_rebuild freshness */
};
static struct svc_guest_sess svc_guests[SVC_MAX_GUESTS];
static DEFINE_SPINLOCK(svc_guest_lock);

/*
 * Find (or, with create, allocate) the session record for one mdev. The
 * records are pointer-keyed; a removed mdev's record is freed by
 * gsp_sema_service_vgpu_cleanup() so the pointer can never match a newly
 * allocated device.
 */
static struct svc_guest_sess *svc_guest_get(struct nv_vgpu_device *vgpu,
					    bool create)
{
	struct svc_guest_sess *sess = NULL;
	unsigned long flags;
	int i;

	if (!vgpu)
		return NULL;
	spin_lock_irqsave(&svc_guest_lock, flags);
	for (i = 0; i < SVC_MAX_GUESTS; i++) {
		if (svc_guests[i].vgpu == vgpu) {
			sess = &svc_guests[i];
			break;
		}
		if (create && !sess && !svc_guests[i].vgpu)
			sess = &svc_guests[i];
	}
	if (sess && create && !sess->vgpu) {
		memset(sess, 0, sizeof(*sess));
		sess->vgpu = vgpu;
	}
	spin_unlock_irqrestore(&svc_guest_lock, flags);
	return sess;
}

/*
 * CeUtils scrubber channel (the guest PMA's internal CE channel created at
 * driver init). When the PMA must hand out scrubbed pages it waits on the
 * channel's finish payload (channel buffer offset finishPayloadOffset =
 * channelPbSize + GPFIFO_SIZE + 4; for the regular scrubber = 0x6c004),
 * which the physical CE would advance as the scrub work completes. In this
 * emulation nothing authors it, so the third+ CUDA session's cudaMalloc
 * freezes in scrubCheckAndWaitForSize.
 *
 * The scrubber channel is identified by its GPFIFO entry count
 * (NUM_COPY_BLOCKS = 4096; client channels use 1024); its USERD PA is known
 * from the channel ALLOC registration. The channel buffer's PA cannot be
 * resolved through the global VA map (the kernel VA space collides
 * numerically with the client's CE push-buffer window), so the guest
 * scanner (vmallocinfo + kcore page-table walk) registers it through
 * sema_scrubbuf_add. The service then authors, from the channel's own
 * GP_PUT: USERD GP_GET = put, host semaphore = put (so the guest's
 * channelWaitForFreeEntry never blocks), and finish payload = submitted
 * block count (so the scrub wait completes). Idempotent, forward-only.
 */
struct svc_scrub {
	struct nv_vgpu_device *vgpu;	/* owning mdev (NULL = free slot) */
	bool	userd_ok;	/* a 4096-entry channel was registered */
	u32	h_object;	/* handle of the registered scrubber channel */
	u64	userd_pa;
	u32	userd_as;
	u64	gpfifo_va;
	u32	entries;
	bool	pa_ok;		/* scanner registered fin/hsem PAs */
	u64	fin_pa;		/* finish payload word (u32) */
	u64	hsem_pa;	/* channel host semaphore word (u32) */
	bool	seeded;
	u32	put_last;
	u64	submitted;	/* blocks submitted since seeding */
	u64	authored;	/* last authored finish value */
	u32	pa_gen;		/* scanner registration generation (logged) */
	u32	session_gen;	/* m176: session generation of the last registration */
	u32	log_budget;
};
/*
 * One scrubber record per guest: every guest's PMA has its own 4096-entry
 * scrubber channel, and the authored words must be written through the
 * owning guest's address space (writing guest A's PA through guest B's VFIO
 * device would corrupt B). Keyed by vgpu pointer, freed by
 * gsp_sema_service_vgpu_cleanup().
 */
static struct svc_scrub svc_scrubs[SVC_MAX_GUESTS];

static struct svc_scrub *svc_scrub_get(struct nv_vgpu_device *vgpu, bool create)
{
	struct svc_scrub *s = NULL;
	int i;

	if (!vgpu)
		return NULL;
	for (i = 0; i < SVC_MAX_GUESTS; i++) {
		if (svc_scrubs[i].vgpu == vgpu)
			return &svc_scrubs[i];
		if (create && !s && !svc_scrubs[i].vgpu)
			s = &svc_scrubs[i];
	}
	if (s) {
		memset(s, 0, sizeof(*s));
		s->vgpu = vgpu;
	}
	return s;
}
static u8 svc_pb_passes;
static u64 svc_pb_last;
/*
 * Pass budget for svc_pb_discover: stop after SVC_PB_IDLE_PASSES
 * consecutive passes with no new base (the discovery has drained), with a
 * hard cap so a channel that has no push-buffer base page cannot keep the
 * pass running for the boot. The old code stopped at a flat 12 passes,
 * which could retire discovery before a later channel/session's base
 * appeared (ISSUE-0001 durable direction).
 */
#define SVC_PB_IDLE_PASSES	6
#define SVC_PB_PASS_MAX		48
static u32 svc_pb_idle;		/* consecutive passes with no new base */
static u32 svc_pb_last_n;	/* bases before the active pass */
static unsigned long svc_pb_done;	/* CE ranks whose push buffer is pinned */
static unsigned long svc_gr_ring_done;	/* GR ranks whose ring is pinned */

static bool svc_pb_first_push(const u8 *buf)
{
	u32 h0, h1;

	memcpy(&h0, buf, 4);
	memcpy(&h1, buf + 8, 4);
	if (((h0 >> 29) & 0x7) != 1 || ((h0 >> 16) & 0xfff) != 1 ||
	    ((h0 >> 13) & 0x7) != 0 || (h0 & 0x1fff))
		return false;
	/* The second group is the compute class' SET_OBJECT: one method word
	 * to offset 0 of a non-zero subchannel. */
	if (((h1 >> 29) & 0x7) != 1 || ((h1 >> 16) & 0xfff) != 1 ||
	    ((h1 >> 13) & 0x7) == 0 || (h1 & 0x1fff))
		return false;
	return true;
}

static void svc_pb_add(u64 pa_page, u32 slot)
{
	u32 i;

	for (i = 0; i < svc_pb_n; i++)
		if (svc_pb[i].slot == slot || svc_pb[i].pa_page == pa_page)
			return;
	if (svc_pb_n >= SVC_PB_MAX)
		return;
	svc_pb[svc_pb_n].pa_page = pa_page;
	svc_pb[svc_pb_n].slot = slot;
	svc_pb_n++;
	pr_info("sema-svc: push-buffer base pa=0x%llx slot=%u (n=%u)\n",
		pa_page, slot, svc_pb_n);
}

struct sema_svc {
	struct task_struct	*task;
	bool			stop;
	struct completion	stopped;

	u64			direct_base;
	u32			map_n;
	struct sema_map_entry	map[SEMA_MAP_MAX];
	u64			last_build;
	u64			last_scan;

	/* full-RAM apply pass fallback for channels whose pushes cannot be read */
	u64			fast_cursor;
	u64			fast_passes;
	/*
	 * jiffies of the most recent channel registration. A new client's
	 * channel appears before the external VA->PA stream has noticed
	 * the pid switch, so pool-VA translations can still point at the
	 * PREVIOUS client's page for the first seconds; a release applied
	 * through such a stale pin is absorbed there and the word the new
	 * client polls stays untouched. Pool-VA applies are held for a
	 * short window after registration so the retry pass uses the
	 * fresh pins.
	 */
	unsigned long		last_chan_reg;
	u64			fast_pass_applied;
	u64			fast_hold_until;
	/*
	 * A VA->PA injection (or a batch of them) invalidates the "nothing to
	 * apply" assumption the fast sweep backs off on: releases that missed
	 * translation may be applicable now. Keep the fast sweep armed for a
	 * few seconds after any injection.
	 */
	u64			fast_force_until;

	/*
	 * Completion hint window: after a channel completes work the client is
	 * waiting on, keep re-posting the event for a few seconds. A client
	 * that starts waiting after the completion would otherwise lose the
	 * (edge-triggered) wake-up.
	 */
	u64			post_hint_until;
	u64			last_hint;

	/* registered guest channels (GPFIFO-driven push execution) */
	spinlock_t		chan_lock;
	struct svc_channel	chan[SVC_MAX_CHANNELS];

	/* VA spaces whose page directory the driver published */
	spinlock_t		vas_lock;
	struct svc_vaspace	vas[SVC_MAX_VASPACES];
	struct svc_lat		lat[SVC_LAT_MAX];
	struct svc_pin		pin[SVC_PIN_SLOTS];
	u32			pin_n;
	u64			pin_drop;
	struct svc_pin		ipin[SVC_IPIN_SLOTS];
	u32			ipin_n;
	u64			ipin_drop;

	/* stats */
	u64			walks_ok;
	u64			walks_miss;
	u64			lat_hits;
	u64			pairs_seen;
	u64			pages_decoded;
	u64			pushes_seen;
	u64			pushes_pending;
	u64			pushes_nomap;
	u64			memsets_done;
	u64			memsets_nomap;
	u64			memsets_fail;
	/* VA shadow: bytes served and unresolved device writes rescued */
	u64			vas_writes;
	u64			vas_reads;
	u64			vas_shadowed;
	u64			vas_flushed;	/* first bridge flush logged */
	/* op trace window: full op/LDA logging after a bridge completion */
	unsigned long		op_trace_until;
	u32			op_trace_log;
	u64			ring_ops;		/* op runs from ring-decoded pushes */
	u64			ops_once_skipped;	/* ops skipped by the done bitmap on a retried entry */
	u64			ops_reident;	/* suppressions cancelled by a content mismatch */
	u64			lda_log;		/* LAUNCH_DMA inventory budget */
	u64			rescue_rej_log;		/* rescue rejection budget */
	u64			sem256_log;		/* 256-byte op trace budget */
	u64			op_tr_log;		/* operand targeted-resolve budget */
	u32			op_tr_pending;		/* an operand's targeted scan is in progress */
	u32			op_owed;		/* r540: a denied transfer op
						 * was never re-run because the
						 * per-slot pend cap was hit; the
						 * slot must stay INCOMPLETE so a
						 * later trusted/injected pass
						 * runs it (the r539 5-minute
						 * device-init stall class: the
						 * client's GRCE H2D was denied
						 * while untrusted, capped, then
						 * replay-suppressed forever and
						 * the copy never executed) */
	u64			op_owed_log;		/* r540: bounded owe witness */
	u64			copy_watch_log;		/* sema_copy_watch log budget */
	u64			copy_dst_hold;		/* m169: device-dst copies held for
						 * want of a pin (stale-table guard) */
	u64			copy_dst_relaxed;	/* m169b: guards released without
						 * a pin after the bounded wait */
	u64			copy_pat_log;		/* sema_copy_pat log budget */
	u64			copy_dst_log;		/* sema_copy_dst log budget */
	u32			op_tr_src;		/* provenance of last svc_op_translate */
	u32			sem_sw_log;		/* sema-sw release-write log budget */
	u64			push_pat_log;		/* push-content pattern budget */
	u64			dma_skip_log;		/* unrecognized-DMA budget */
	u64			xfer_raw_log;		/* operandless transfer raw-dump budget */
	u64			fill_ram_log;		/* r361 physical-RAM fill build budget */
	u64			pushtrace_all;		/* fail4: de-windowed push decode
						 * trace (every push, bounded) */
	u64			opadd_log;		/* fail4: every op appended */
	u64			op2d_raw_log;		/* r458: raw 2D-shaped copy pushes */
	u64			dmatrace_log;		/* fail4: denied-transfer trace */
	u64			pend_dbg_log;		/* fail4 r305: pending/hold witness */
	u64			snap_gate_log;		/* fail4 r311: capture-gate witness */
	u64			copyent_log;		/* fail4: svc_copy entry trace */
	u64			bigrun_log;		/* fail4: big method-data run headers */
	u64			lid_hdr_log;		/* fail4: LOAD_INLINE_DATA headers */
	u64			skiprun_log;		/* fail4: silently skipped data runs */
	u64			mystery_log;		/* fail4: moderate op=1 runs on big pushes */
	u64			next_hdr_log;		/* fail4: header after each big LID run */
	u64			grce_log;		/* GRCE inline-write budget */
	u32			cur_ch;			/* channel of the op being run */
	u64			entry_log;		/* per-push summary budget */
	/*
	 * m151: bounded log for CE pushes that were READABLE (nonzero first
	 * bytes) yet decoded no release. These are the entries the pump holds
	 * for the 8 s grace; naming their decode state (have_sem, rel) and
	 * head bytes is the Class-2 diagnostic (r128: correct content, right
	 * sem block at +0xC0 with RELEASE_ONE_WORD, yet rel_seen false).
	 */
	u64			entry_norel_log;
	u64			ops_denied;		/* work refused: implausible stream */
	u64			false_trans;		/* resolvable VA mapped to non-push */
	u64			sem_write_reresolve;	/* writes re-resolved after read-back */
	u64			pool_alt_applied;	/* pool releases fanned to a
						 * displaced pin (ISSUE-0002) */
	u64			pool_dual_applied;	/* r539: pool releases fanned
						 * to the secondary candidate page
						 * (pin/walk disagreement; the
						 * r538 init-stall class) */
	u64			pool_dual_log;		/* r539 fan-out log budget */
	u64			pool_residue;	/* fresh-channel first releases whose
						 * pool word read far ahead of the
						 * payload (previous session's
						 * value in a reused pool page);
						 * re-seeded from the payload and
						 * applied instead of skipped as
						 * stale (ISSUE-0002 r63/r64) */
	u64			pool_residue_log;	/* residue diagnostic budget */
	u64			pushpg_fallback;	/* injected pin rejected by content */
	u64			gpfifo_skipped;		/* stale entries consumed */
	u64			gpfifo_rescued;		/* unreadable push made readable
						 * by the content rescue */
	u64			resc_run;		/* pushes pinned by the multi-page
						 * content rescue run */
	u64			resc_resync;		/* expectation re-synced down to
						 * the content watermark */
	u64			releases_seen;
	u64			releases_applied;
	u64			releases_recovered;	/* expected-value fallback */
	u64			releases_missed;	/* no VA->PA entry */
	u64			releases_missed_log;
	u64			last_miss_va;
	u64			releases_stale;		/* payload <= current */
	u64			releases_jumped;	/* applied with gap > 1 */
	u64			releases_faked;		/* skipped-entry fallback */
	u64			releases_forwarded;	/* exact slot known, not translatable:
						 * expectation advanced, write queued */
	u64			gpfifo_held;		/* passes an entry was left pending
						 * for a translation/grace window */
	u64			gr_nocap_held;		/* m164: GR holds opened for a
						 * launch push whose decode saw QMD
						 * words but built no candidate */
	u64			gr_nocap_consumed;	/* m164: no-capture windows that
						 * expired and consumed the entry */
	u64			gr_owed_resolved;	/* r548: unwound deferred launches
						 * software-completed at hold expiry
						 * instead of consumed silently */
	u64			gpfifo_starved;		/* entries consumed without a
						 * deliverable exact slot */
	u64			counter_rel_applied;	/* releases to registered counters */
	u64			counter_rel_dbg;	/* rel-apply diagnostic budget */
	u64			crel_entry_dbg;	/* C1: rel-apply entry budget, 512/session */
	u64			counter_noslot_dbg;	/* "no slot registered" budget,
						 * separate so it cannot hide the
						 * written/skip lines */
	u64			counter_pub_dbg;	/* counter-publish diagnostic budget */
	u64			counter_pub_calls;	/* publishes that found a registered counter */
	u64			gr_rel_applied;	/* release writes into the GR counter page */
	u64			gr_rel_log;
	u64			builds;
	u64			gpfifo_entries_done;	/* entries consumed via GPFIFO */
	u64			gpfifo_nomap;		/* GPFIFO/pushbuf VA not mapped */
	/*
	 * ISSUE-0002 (r62): unresolved-operand entry holds and their withheld
	 * release sets. held counts passes an entry waited on a translation;
	 * applied counts release sets delivered when the retried decode
	 * completed every op; expired counts holds flushed by the bounded
	 * deadline (the op stays skipped, exactly as the pre-r62 one-pass
	 * skip did).
	 */
	u64			opdef_held;
	u64			opdef_applied;
	u64			opdef_expired;
	u64			opdef_delivered_late;	/* stall fix: set delivered at consume */
	u64			opdef_drop_lost;	/* withheld releases dropped unapplied */
	u64			vidmem_writes;		/* semaphores written in vidmem */
	u64			gpfifo_log;		/* channel-state log budget */
	u64			gpfifo_entry_log;	/* per-entry log budget */
	u64			walk_dbg;	/* C4: GR put/walk witness budget */
	u64			gr_rel_auth_log;	/* F1: GR-REL-AUTHOR budget, 256/session */
	u64			doorbell_count;		/* NV_VIRTUAL_FUNCTION_DOORBELL pokes */
	u32			doorbell_token;		/* last token written */
	u32			doorbell_log;		/* token log budget */
	bool			doorbell_pending;	/* pump on next service pass */

	/*
	 * P6b wave-1 guest forwarding (sema-service side): eligible requests
	 * marked guest, requests that fell back to the ladder copy, verified
	 * hardware copies. The booter keeps its own submit/verify/pool
	 * counters; gsp_sema_service_fwd_guest_stats() exposes this triplet
	 * for the gsp-phys-state work_guest line.
	 */
	u64			fwd_guest_req;
	u64			fwd_guest_fallback;
	u64			fwd_guest_ok;
	/*
	 * P6b wave-1 candidate accounting, one increment per forwarding
	 * request attempt once the pump is enabled: no eligible candidate was
	 * captured, or the captured pair's aperture mix. fwd_guest_resolve_fail
	 * counts guest-work resolution failures that fell back to the ladder
	 * copy. All zero while the feature is off, so the summary stays silent.
	 */
	u64			fwd_cand_none;
	u64			fwd_cand_sys_sys;
	u64			fwd_cand_mixed;
	u64			fwd_cand_vid_vid;
	u64			fwd_guest_resolve_fail;
	u64			fwd_guest_resolve_log;	/* first-16 diagnostic budget */
	/*
	 * P6b wave-1.5 deferred guest releases: releases recorded during a
	 * decode pass whose application waits for the forwarded hardware copy
	 * (fwd_rel_deferred/fwd_rel_pending), the ones applied once it
	 * completed (fwd_rel_applied) or failed/timed out/was aborted
	 * (fwd_rel_fallback), and the record-bound drops (fwd_rel_overflow).
	 * P6b wave 2 adds the hardware-primary copy accounting:
	 * fwd_copy_skipped (the software copy was skipped; hardware authors
	 * the data), fwd_copy_soft (fallback software copies the service
	 * thread performed before applying releases) and fwd_copy_fail
	 * (fallback copy attempts that failed). All zero while the feature is
	 * off. The hold counters describe the lifecycle of the single held
	 * entry.
	 */
	u64			fwd_copy_skipped;
	u64			fwd_copy_soft;
	u64			fwd_copy_fail;
	u64			fwd_rel_deferred;
	u64			fwd_rel_applied;
	u64			fwd_rel_fallback;
	u64			fwd_rel_pending;
	u64			fwd_rel_overflow;
	u64			fwd_hold_engaged;
	u64			fwd_hold_timeouts;
	u64			fwd_hold_canceled;
	u64			rel_hold_direct;	/* decoded releases applied without a forwarded copy */
	/*
	 * P6c completion relay (gsp_phys_relay=1 only): relay selections armed
	 * on a deferred guest request (fwd_relay_requested), relays whose
	 * engine-authored guest semaphore was verified with the software apply
	 * skipped (fwd_relay_ok/fwd_relay_skipped_sw), relays that fell back to
	 * the software apply (fwd_relay_fallback), hold re-reads that did not
	 * see the payload (fwd_relay_verify_fail, shown as hold_verify_fail in
	 * the state line to keep it distinct from the booter compare's
	 * verify_fail) and work-item semaphore HPA resolution failures
	 * (fwd_relay_resolve_fail). All zero while the parameter is off.
	 */
	u64			fwd_relay_requested;
	u64			fwd_relay_ok;
	u64			fwd_relay_fallback;
	u64			fwd_relay_skipped_sw;
	u64			fwd_relay_verify_fail;
	u64			fwd_relay_resolve_fail;
	/*
	 * P6c C3 fault relay (gsp_phys_fault_relay=1 only): faults observed on
	 * a relayed hold that matched the ladder runlistId/chid
	 * (fwd_fault_matched) or did not (fwd_fault_unmatched), notifiers
	 * written and events posted (fwd_fault_delivered), notifier writes
	 * whose event post found no event object (fwd_fault_no_event) and
	 * faults skipped because the guest semaphore already carried the
	 * payload (fwd_fault_late_release). All zero while the parameter is
	 * off.
	 */
	u64			fwd_fault_matched;
	u64			fwd_fault_unmatched;
	u64			fwd_fault_delivered;
	u64			fwd_fault_no_event;
	u64			fwd_fault_late_release;
	/*
	 * GR (compute) forwarding (gsp_phys_gr_forward=1 only): candidate
	 * launches offered to the request path (fwd_gr_req), launches the
	 * physical GR channel completed (fwd_gr_ok), offerings that fell back
	 * to the host CUDA bridge / software release (fwd_gr_fallback), gate
	 * refusals (fwd_gr_refused), backend timeouts (fwd_gr_timeout),
	 * timeouts carrying a decoded engine fault (fwd_gr_fault) and CUDA
	 * bridge launch calls made by a fallback (fwd_gr_bridge). All zero
	 * while the parameter is off.
	 */
	u64			fwd_gr_req;
	u64			fwd_gr_ok;
	u64			fwd_gr_fallback;
	u64			fwd_gr_refused;
	u64			fwd_gr_defer;	/* m150: held for data-arg retry */
	u64			fwd_gr_dstpend;	/* r541: held for an unexecuted
						 * device write on a data page */
	u32			fwd_gr_dstpend_log;
	u64			fwd_gr_closed;	/* r583: fail-closed at the defer
						 * cap (dstpend still live) */
	u32			fwd_gr_closed_log;
	u64			fwd_gr_argdefer;	/* r543: held for a partial
						 * argument set (unresolved arg) */
	u32			fwd_gr_argdefer_log;
	u64			fwd_gr_argfw;	/* r612: non-degenerate fill
						 * forwarded at the cap (stalled
						 * candidates are decoys) */
	u32			fwd_gr_argfw_log;
	u64			fwd_gr_cewm;	/* r590: held on the CE ring's
						 * live submission watermark */
	u64			fwd_gr_cewm_cap;	/* r590: watermark still
						 * backlogged at the defer cap */
	u32			fwd_gr_cewm_log;
	u64			fwd_gr_timeout;
	u64			fwd_gr_fault;
	u64			fwd_gr_bridge;
	/*
	 * GR launch completion releases (the QMD-level semaphore the physical
	 * engine authors on success) that the emulation had to write itself
	 * because the hardware copy did not deliver them (forward timeout,
	 * abort, or a release0 page the backend could not observe).
	 */
	u64			fwd_gr_sw_rel;
	/*
	 * STALLFREE: failed forwarded launches the pass-top outcome check
	 * completed in software because no hold owned their release (the
	 * bounded-completion guarantee; zero on a green run).
	 */
	u64			fwd_gr_stall_swrel;
	/*
	 * STALLFREE r225: GR channels recovered by the stale-epoch /
	 * stale-replay wedge watchdog (zero on a green run).
	 */
	u64			gr_stale_wedge;
	u64			fwd_gr_hold_exp;	/* GRFIX FIX1: data-stalled holds
						 * that reached the hard bound and
						 * were consumed with the software
						 * release (proof the bound fires
						 * instead of a stall) */

	/* Distinct stalled VA tracking for rate-limited logging. */
#define SVC_STALLED_MAX		256
	u64			stalled_vas[SVC_STALLED_MAX];
	u32			stalled_va_count;
};

static struct sema_svc svc;

/* Rolling RAM scan position (defined with the scan below; logged by rebuild) */
static u64 svc_scan_cursor;

/*
 * Rate-limited logging of distinct stalled entry VAs.
 * Tracks up to SVC_STALLED_MAX distinct VAs that fail translation.
 */
static void svc_log_stalled_va(u64 va)
{
	u32 i;

	if (!va)
		return;

	/* Check if already logged. */
	for (i = 0; i < svc.stalled_va_count; i++) {
		if (svc.stalled_vas[i] == va)
			return;
	}

	/* Add to tracked set. */
	if (svc.stalled_va_count < SVC_STALLED_MAX) {
		svc.stalled_vas[svc.stalled_va_count++] = va;
		pr_info("sema-svc: stalled VA #%u: 0x%llx (total distinct: %u)\n",
			svc.stalled_va_count, va, svc.stalled_va_count);
	}
}

/*
 * Deferred readability probe for unreadable CE pushes that were consumed via
 * the fake-release fallback. The pump fakes immediately (work-before-release
 * cannot hold the channel); this queue re-attempts the read later in the
 * service loop and logs, bounded, whether the page's content ever became
 * resolvable - and after how long. Zero behaviour change: it only observes.
 * The answer decides between "pump ahead of the guest's writes" (content
 * appears moments later -> a bounded hold is viable) and "content never
 * lands in guest RAM" (needs a different source, e.g. a writer op or the
 * vidmem shadow).
 */
#define SVC_RETRY_Q		64
#define SVC_RETRY_GIVEUP_MS	5000

struct svc_retry {
	u64	va;
	u32	len;
	u32	want;
	unsigned long at;
	unsigned long last_try;
	u8	logged;
};

static struct svc_retry svc_retry_q[SVC_RETRY_Q];
static u32 svc_retry_next;
static u64 svc_retry_probes;

static void svc_retry_enqueue(u64 va, u32 len, u32 want)
{
	u32 i;

	for (i = 0; i < SVC_RETRY_Q; i++)
		if (svc_retry_q[i].va == va && svc_retry_q[i].at)
			return;
	i = svc_retry_next;
	svc_retry_next = (svc_retry_next + 1) % SVC_RETRY_Q;
	svc_retry_q[i].va = va;
	svc_retry_q[i].len = len;
	svc_retry_q[i].want = want;
	svc_retry_q[i].at = jiffies;
	svc_retry_q[i].last_try = jiffies;
	svc_retry_q[i].logged = 0;
}

/* ------------------------------------------------------------------ */
/* guest memory helpers                                                */
/* ------------------------------------------------------------------ */

static int svc_read(struct nv_vgpu_device *vgpu, u64 gpa, void *buf, size_t len)
{
	return vfio_dma_rw(&vgpu->vfio_dev, gpa, buf, len, false);
}

static int svc_write(struct nv_vgpu_device *vgpu, u64 gpa, void *buf, size_t len)
{
	return vfio_dma_rw(&vgpu->vfio_dev, gpa, buf, len, true);
}

/* NV_ADDR_SYSMEM / NV_ADDR_FBMEM as carried in the channel alloc params. */
#define SVC_APERTURE_SYS	1
#define SVC_APERTURE_FB		2

/*
 * Aperture selectors are codes (1=SYS, 2=FB), never booleans. The idiom
 * `ap ? SVC_APERTURE_FB : SVC_APERTURE_SYS` turns a valid SYS result (1)
 * into an FB access into the 256 MiB BAR1 vidmem aperture: for a guest PA
 * above the aperture the access fails, and the pool-semaphore read path then
 * erased the verified cache entry it had just stored. Normalise every
 * resolver output through this (0 also normalises to SYS).
 */
static inline u32 svc_ap_of(int ap)
{
	return ap == SVC_APERTURE_FB ? SVC_APERTURE_FB : SVC_APERTURE_SYS;
}

/*
 * Aperture-aware access: channels describe their USERD/instance blocks with an
 * address-space tag, and "frame buffer" addresses are offsets into the
 * emulated vidmem (BAR1 backing), not guest RAM.
 */
static int svc_read_ap(struct nv_vgpu_device *vgpu, u64 addr, u32 aperture,
		       void *buf, size_t len)
{
	if (aperture == SVC_APERTURE_FB) {
		u8 *base = vgpu->bars[1].vaddr;
		size_t size = svc_fb_shadow_size(vgpu);

		if (!base || addr + len > size)
			return -EINVAL;
		memcpy(buf, base + addr, len);
		return 0;
	}
	return svc_read(vgpu, addr, buf, len);
}

static int svc_write_ap(struct nv_vgpu_device *vgpu, u64 addr, u32 aperture,
			void *buf, size_t len)
{
	if (aperture == SVC_APERTURE_FB) {
		u8 *base = vgpu->bars[1].vaddr;
		size_t size = svc_fb_shadow_size(vgpu);

		if (!base || addr + len > size)
			return -EINVAL;
		memcpy(base + addr, buf, len);
		return 0;
	}
	return svc_write(vgpu, addr, buf, len);
}

/*
 * GR content-discovery epoch re-arm (FORENSICS-grv1 section 5 R1): a channel
 * registration means the guest (re)created channels - a fresh context attempt
 * with possibly fresh ring/push content - so an epoch that hit its pass cap
 * must not retire for the boot while the guest is still trying. Set by the
 * GSP-RM emulation thread on registration, consumed once per service-thread
 * epoch with READ_ONCE. Discovery stays self-gated and rate-limited; this is
 * only a hint that new evidence may exist.
 */
static bool svc_gr_content_rearm;

/*
 * m149 second-client stall evidence: the CE push-buffer window pins are the
 * translation source the second session's GPFIFO entries need; log the
 * first few per session (reset on channel registration) so a boot shows
 * whether they arrived.
 */
static u32 svc_cepin_log;

/*
 * m154: injected pins dropped because they collide with a live channel's
 * GPFIFO ring range (see svc_handle_map_add). Counted + logged so the
 * defensive drop is visible in the boot log.
 */
static u32 svc_ring_pin_skips;

/*
 * m148 (second-client wedge): re-arm the per-rank one-shot ring/push-buffer
 * latches for a (re-)registered channel. The guest driver rebuilds the GSP
 * session for every client context and RM reuses the same object handles and
 * channel ranks across sessions. The ISSUE-0002 session flush only runs on
 * the last-channel-closed transition, so a second session that re-registers
 * the same handles while the first session's entries are still present (or
 * before the deferred flush executes) inherits the previous session's latch
 * bits. The CE/GR ring autopin and the push-buffer pairing then never re-run,
 * the new session's ring stays untranslated (svc_lookup fails for its GPFIFO
 * VA), the pump counts the entries as nomap and the guest spins forever in
 * uvm_tracker_wait_for_entry waiting for its channel-creation push release -
 * the second-client wedge. Both autopin paths and the pairing are
 * content-validated (entry0 must parse; a discovered base must carry this
 * channel's slot), so re-arming is safe and idempotent within a session.
 */
static void svc_chan_rearm_rank(struct svc_channel *ch)
{
	if (!ch || !ch->valid)
		return;
	if (ch->engine_type) {
		clear_bit(ch->ce_index, &svc_ring_done);
		clear_bit(ch->ce_index, &svc_pb_done);
	} else {
		clear_bit(ch->gr_index, &svc_gr_ring_done);
	}
}

/*
 * Register a guest channel. Called from the GSP-RM emulation when the guest
 * driver allocates a channel (the allocation carries the GPFIFO GPU VA, its
 * entry count and the guest-physical USERD/instance blocks), and dropped when
 * the channel is freed.
 */
void gsp_sema_service_channel_add(const struct sema_channel_desc *desc)
{
	struct svc_channel *ch = NULL;
	unsigned long flags;
	int i;

	if (!desc || !desc->h_object || !desc->gpfifo_va ||
	    desc->gpfifo_entries < 2)
		return;
	if (!desc->engine_type) {
		WRITE_ONCE(svc_gr_content_rearm, true);
		svc_cepin_log = 0;
		svc_ring_pin_skips = 0;
	}

	/*
	 * ISSUE-0002: a session-end flush may still be pending on svc_thread.
	 * It must not execute after this session's state exists (r9: the
	 * deferred flush ran between the first and second channel
	 * registrations of the next client and wiped its fresh state), and
	 * this session must not inherit the previous client's discovery
	 * state either: wait for the flush to complete before registering.
	 * add/del are serialized on this RPC thread, so no re-arm is
	 * possible here.
	 */
	if (READ_ONCE(svc_sess_flush)) {
		reinit_completion(&svc_sess_flush_done);
		if (READ_ONCE(svc_sess_flush)) {
			if (svc.task)
				wake_up_process(svc.task);
			if (!wait_for_completion_timeout(&svc_sess_flush_done,
					msecs_to_jiffies(5000)))
				pr_warn_ratelimited("sema-svc: session flush did not complete; registering anyway\n");
		}
	}
	spin_lock_irqsave(&svc.chan_lock, flags);
	for (i = 0; i < SVC_MAX_CHANNELS; i++) {
		if (svc.chan[i].valid && svc.chan[i].vgpu == desc->vgpu &&
		    svc.chan[i].h_object == desc->h_object) {
			ch = &svc.chan[i];
			break;
		}
		if (!ch && !svc.chan[i].valid)
			ch = &svc.chan[i];
	}
	if (ch) {
		int k;
		u64 keep_counter_pa = 0;
		u64 keep_release_pa = 0;
		u64 keep_release_va = 0;
		u8 keep_gr_index = 0, keep_ce_index = 0;
		bool keep_pub_armed = false;
		u32 keep_counter_gen = 0;
		DECLARE_BITMAP(keep_rel_done, SVC_GPFIFO_MAX_BITS);
		bool same = ch->valid && ch->vgpu == desc->vgpu &&
			    ch->h_object == desc->h_object;
		/* m176: only a same-generation re-registration may inherit the
		 * learned write targets. After a session flush the same numeric
		 * handle belongs to a fresh client whose counter/release slots
		 * live in a brand-new page; inheriting the dead session's PAs
		 * made every release land on the old page (and be skipped
		 * against its stale contents) while the new client polled its
		 * own slot forever. */
		bool same_gen = same && ch->session_gen == svc_sess_gen;

		/*
		 * A re-registration of the same channel must not lose the
		 * counter slot learned for it (the RM re-issues registration
		 * for an existing channel on some control paths, and the
		 * counter layout does not change). Same for the increment
		 * release marks: losing them would re-apply pushes.
		 */
		if (same_gen) {
			keep_counter_pa = ch->counter_pa;
			keep_release_pa = ch->release_pa;
			keep_release_va = ch->release_va;
			keep_gr_index = ch->gr_index;
			keep_ce_index = ch->ce_index;
			/*
			 * r311: a same-session re-registration must not
			 * forget that this session already proved itself
			 * (gr_pub_armed) - losing it re-arms the residual
			 * watchdog, and its recovery zeroes a completion
			 * word this live session authored, which the
			 * client's UVM reads as a downward jump and never
			 * completes on (r311 vector_add: pub-adv/zero
			 * 3 s cycles with the client polling forever).
			 */
			keep_pub_armed = ch->gr_pub_armed;
			keep_counter_gen = ch->counter_gen;
			bitmap_copy(keep_rel_done, ch->rel_done,
				    SVC_GPFIFO_MAX_BITS);
		}

		memset(ch, 0, sizeof(*ch));
		ch->gr_hold_idx = ~0u;	/* m156: no hold armed yet */
		ch->gr_hold_dead_va = 0;	/* GRFIX: no launch bound armed */
		ch->gr_hold_exp_logged = false;
		ch->opdef_hold_dead_va = 0;	/* r361: no opdef bound armed */
		ch->opdef_hold_exp_logged = false;
		ch->gr_rehold_idx = ~0u;
		ch->gr_nocap_idx = ~0u;	/* m164: no no-capture window armed */
		ch->session_gen = svc_sess_gen;	/* m176 */
		if (same_gen) {
			bitmap_copy(ch->rel_done, keep_rel_done,
				    SVC_GPFIFO_MAX_BITS);
			ch->gr_pub_armed = keep_pub_armed;
			ch->counter_gen = keep_counter_gen;
		}
		/*
		 * Rank among the live CE channels OF THIS GUEST. The RM hands
		 * out object handles in creation order and the guest's UVM
		 * allocates one push buffer, ring and tracking semaphore per
		 * channel in that same order, so the rank is what ties a
		 * channel to its ring offset and its push-buffer base (see
		 * svc_ring_autopin / svc_pb_pair). The rank must not count the
		 * other guest's channels: their handles are independent and
		 * their allocators interleave.
		 */
		if (desc->engine_type) {
			u8 rank = 0;

			for (k = 0; k < SVC_MAX_CHANNELS; k++)
				if (svc.chan[k].valid &&
				    svc.chan[k].vgpu == desc->vgpu &&
				    svc.chan[k].engine_type &&
				    svc.chan[k].h_object < desc->h_object)
					rank++;
			ch->ce_index = rank;
		} else {
			u8 rank = 0;

			for (k = 0; k < SVC_MAX_CHANNELS; k++)
				if (svc.chan[k].valid &&
				    svc.chan[k].vgpu == desc->vgpu &&
				    !svc.chan[k].engine_type &&
				    svc.chan[k].h_object < desc->h_object)
					rank++;
			ch->gr_index = rank;
		}
		ch->valid = true;
		svc_sess_active = 1;
		ch->vgpu = desc->vgpu;
		ch->h_object = desc->h_object;
		ch->engine_type = desc->engine_type;
		ch->cid = desc->cid;
		ch->gpfifo_va = desc->gpfifo_va;
		ch->gpfifo_entries = desc->gpfifo_entries;
		ch->userd_pa = desc->userd_pa;
		ch->userd_as = desc->userd_as ? desc->userd_as : SVC_APERTURE_SYS;
		ch->instance_pa = desc->instance_pa;
		ch->notifier_pa = desc->notifier_pa;
		ch->notifier_as = desc->notifier_as ? desc->notifier_as
						    : SVC_APERTURE_SYS;
		if (same) {
			ch->counter_pa = keep_counter_pa;
			ch->release_pa = keep_release_pa;
			ch->release_va = keep_release_va;
			ch->gr_index = keep_gr_index;
			ch->ce_index = keep_ce_index;
		}
		/* Per-guest session flag: this guest has a live channel. */
		{
			struct svc_guest_sess *sess =
				svc_guest_get(desc->vgpu, true);

			if (sess)
				sess->active = true;
		}
	}
	spin_unlock_irqrestore(&svc.chan_lock, flags);

	if (ch) {
		/*
		 * m148: force the ring/push-buffer discovery latches for this
		 * rank to re-run for the (possibly new) session, so the new
		 * ring is translated from its own content instead of inheriting
		 * the previous session's one-shot state (second-client wedge).
		 */
		svc_chan_rearm_rank(ch);
		svc.last_chan_reg = jiffies;
		/*
		 * CeUtils scrubber channel: NUM_COPY_BLOCKS = 4096 GPFIFO
		 * entries (client channels use 1024). Stash its USERD and ring
		 * geometry for the scrub pass; the channel itself is left
		 * entirely alone (no rank change, no pump touch changes) - the
		 * pass authors the finish payload from the USERD alone. A
		 * colliding numeric-handle FREE may still unregister the
		 * channel; the stashed geometry survives, so the scrub path
		 * does not depend on the channel-table identity at all.
		 */
		if (desc->gpfifo_entries >= 4096 && desc->gpfifo_va &&
		    desc->userd_pa) {
			struct svc_scrub *s = svc_scrub_get(desc->vgpu, true);

			if (!s)
				goto scrub_done;	/* table full: max guests */
			/* Re-seed the counting on a fresh scrubber object or a
			 * new client session (m176: the counter/submitted state
			 * is per-session; a recycled scrubber handle after a
			 * flush must start from the new channel's GPPut, not
			 * carry the dead session's counts). */
			if (!s->userd_ok ||
			    s->session_gen != svc_sess_gen ||
			    s->h_object != desc->h_object ||
			    s->gpfifo_va != desc->gpfifo_va) {
				s->seeded = false;
				s->submitted = 0;
			}
			s->session_gen = svc_sess_gen;
			s->userd_ok = true;
			s->h_object = desc->h_object;
			s->userd_pa = desc->userd_pa;
			s->userd_as = desc->userd_as ? desc->userd_as
						     : SVC_APERTURE_SYS;
			s->gpfifo_va = desc->gpfifo_va;
			s->entries = desc->gpfifo_entries;
			pr_info("sema-svc: scrubber channel 0x%x detected (gpfifo=0x%llx entries=%u userd=0x%llx as=%u)\n",
				desc->h_object, desc->gpfifo_va,
				desc->gpfifo_entries, desc->userd_pa,
				s->userd_as);
		}
scrub_done:
		pr_info("sema-svc: channel 0x%x registered gpfifo=0x%llx entries=%u userd=0x%llx eng=%u cid=%u notif=0x%llx\n",
			desc->h_object, desc->gpfifo_va, desc->gpfifo_entries,
			desc->userd_pa, desc->engine_type, desc->cid,
			desc->notifier_pa);
	}
	else
		pr_warn_ratelimited("sema-svc: channel 0x%x dropped: channel table full (%d)\n",
				    desc->h_object, SVC_MAX_CHANNELS);
}

/* P6b wave-1.5 hold state is defined with the forwarding section below. */
static void svc_fwd_hold_abort(struct nv_vgpu_device *vgpu, u32 h_object);
static void svc_fwd_hold_clear(void);	/* m176: session flush drops a stale hold */
/*
 * P6b wave-2 inline software fallback for a withheld (skipped) candidate;
 * defined with the forwarding section below. Service-thread only.
 */
static void svc_fwd_soft_copy_inline(struct nv_vgpu_device *vgpu);

struct svc_fwd_rel;
/*
 * ISSUE-0002 (r62) unresolved-operand entry hold and release deferral:
 * defined with the forwarding section below. Service-thread only.
 */
static bool svc_opdef_release(struct nv_vgpu_device *vgpu,
			      struct svc_channel *ch, u32 entry_idx,
			      bool rescue, const struct svc_fwd_rel *r);
static void svc_opdef_drop(struct nv_vgpu_device *vgpu,
			   struct svc_channel *ch, u32 entry_idx);
static void svc_opdef_reset_all(void);
static void svc_opdef_finish_ch(struct svc_channel *ch, u32 idx);
static u32 svc_opdef_log;	/* m176: forward decl for the session flush */
/* r633: per-session synthetic shadow budget reset (defined with the fill). */
static void svc_gr_synth_ep_reset(void);
/*
 * One-cycle GAP-1/GAP-2 instrumentation budgets (agent-datapath plan C1-C10):
 * small, reset per session where they are service-thread state, so a later
 * client's strand is never blacked out by the first client's spend.
 */
static u32 svc_relx_log;	/* C2: deferred-launch apply entry witness */
static u32 svc_opdef_clr_log;	/* C3: opdef-clear caller witness */
static u32 svc_busy_defer_log;	/* C8: GR busy-defer timeout witness */
static u32 svc_hold_fb_log;	/* C7: hold failure/timeout fallback witness */
static u32 svc_cand_ovw_log;	/* C9: candidate overwrite witness */
static u32 svc_inline_recs_log;	/* C10: inline-recs digest witness */
static u32 svc_gr_await_log;	/* r351: launch-held-for-trust witness */
static u32 svc_gr_retry_log;	/* r351: retry-forward/proceed witness */
static bool svc_hold_bypass(void);	/* r563: stall self-heal forward decl */

/*
 * r551: releases DELIVERED by the opdef hold-expiry paths (flush/sweep) are
 * remembered by (channel, entry, va, payload) for a short window, so a
 * re-decode of the parked entry does not withhold the (monotonic,
 * forward-only) release again - see the helpers with the opdef machinery.
 * Declared here because svc_session_flush() resets them per session.
 */
#define SVC_OPDEF_DONE_SLOTS	256
#define SVC_OPDEF_DONE_TTL_MS	60000u
struct svc_opdef_done_rec {
	u32 h_object;
	u32 entry_idx;
	u64 va;
	u32 payload;
	unsigned long j;
};
static struct svc_opdef_done_rec svc_opdef_done[SVC_OPDEF_DONE_SLOTS];
static u32 svc_opdef_done_next;

void gsp_sema_service_channel_del(struct nv_vgpu_device *vgpu, u32 h_object)
{
	unsigned long flags;
	int i;

	if (!h_object)
		return;

	spin_lock_irqsave(&svc.chan_lock, flags);
	for (i = 0; i < SVC_MAX_CHANNELS; i++) {
		if (svc.chan[i].valid && svc.chan[i].vgpu == vgpu &&
		    svc.chan[i].h_object == h_object) {
			svc.chan[i].valid = false;
			pr_info("sema-svc: channel 0x%x unregistered (submissions=%llu)\n",
				h_object, svc.chan[i].submissions);
			break;
		}
	}
	/*
	 * ISSUE-0002: when the last channel closes, the next client is a new
	 * session in a new UVM VA space; its discovery state must not inherit
	 * this session's map/pins/page-directory latch. The active decision is
	 * per guest (svc_guests) and the flush request is raised only when NO
	 * guest has a live channel left: the discovery tables are still shared
	 * between guests (staged G4), so flushing while another guest is live
	 * would wipe that guest's pins and stall it. One guest: the last-channel
	 * close IS the global empty transition, so behaviour is unchanged.
	 */
	if (svc_sess_active) {
		struct svc_guest_sess *sess = svc_guest_get(vgpu, false);
		bool any = false, own = false;

		for (i = 0; i < SVC_MAX_CHANNELS; i++) {
			if (!svc.chan[i].valid)
				continue;
			any = true;
			if (svc.chan[i].vgpu == vgpu)
				own = true;
		}
		if (sess && !own)
			sess->active = false;
		if (!any) {
			svc_sess_active = 0;
			svc_sess_flush = 1;
		}
	}
	spin_unlock_irqrestore(&svc.chan_lock, flags);

	/* ISSUE-0002: let svc_thread execute a requested flush promptly. */
	if (svc_sess_flush && svc.task)
		wake_up_process(svc.task);

	/*
	 * P6b wave 1.5: a deleted channel's held releases must not wait out
	 * the timeout; mark the hold aborted so the pump applies them (or
	 * drops them if the snapshot already lost the channel) on its next
	 * pass. The hold is matched per (vgpu, handle): the other guest's
	 * identical handle must not abort this guest's hold.
	 */
	svc_fwd_hold_abort(vgpu, h_object);
}

/*
 * The driver publishes the page directory of a GPU VA space it owns (it builds
 * the page tables itself and hands their base address to the GPU). Store it so
 * the service can translate that space's VAs directly.
 */
/*
 * r496j: unverified page-directory candidates from COPY_SERVER_PDES. A
 * kernel-RM internal VAS publishes its chain there, but registering every
 * client's directory directly lets a stale kernel directory answer another
 * client's VA in the walker's first-success order (the r459 stale-directory
 * class; observed as a CUDA client hanging after DEVICE). Candidates are
 * parked here and registered only after a walk of the client's own
 * content-validated ring VA through the candidate reproduces that ring's PA
 * (svc_gr_ram_ring_scan's latch calls svc_vas_candidates_verify).
 */
#define SVC_VAS_CAND_MAX	16
static struct {
	bool valid;
	u32 h_vaspace;
	u64 pdb;
	u32 entries;
	bool vidmem;
	unsigned long stamp;	/* r537: park time for the bounded fallback */
} svc_vas_cand[SVC_VAS_CAND_MAX];

static int svc_gmmu_walk(struct nv_vgpu_device *vgpu, u64 pdb, u32 entries,
			 u64 va, int tap, u64 *addr, int *ap, bool trace);

void gsp_sema_service_vaspace_candidate_add(u32 h_vaspace, u64 pdb,
					    u32 entries, bool vidmem)
{
	int i;

	if (!pdb || entries < 2 || entries > 4096)
		return;
	for (i = 0; i < SVC_VAS_CAND_MAX; i++) {
		if (svc_vas_cand[i].valid &&
		    svc_vas_cand[i].h_vaspace == h_vaspace &&
		    svc_vas_cand[i].pdb == pdb)
			return;	/* already parked */
		if (!svc_vas_cand[i].valid) {
			svc_vas_cand[i].valid = true;
			svc_vas_cand[i].h_vaspace = h_vaspace;
			svc_vas_cand[i].pdb = pdb;
			svc_vas_cand[i].entries = entries;
			svc_vas_cand[i].vidmem = vidmem;
			svc_vas_cand[i].stamp = jiffies;
			return;
		}
	}
}

/*
 * r537 bounded fallback: register a parked candidate that has waited for
 * its content-verified ring walk longer than SVC_VAS_CAND_AGE_MS. The
 * verification (svc_vas_candidates_verify) needs the client's ring to be
 * found by the RAM content scan; on a boot where that scan never anchors
 * the ring (observed: pd_found=0 and every launch operand walk rc=-2 for
 * minutes, the client spinning with its data VAs unresolvable) the
 * candidate stays parked forever and the client can never proceed. The
 * candidate itself came from the client's own RM publish (its VAS
 * handle), and the r459 newest-first walk order keeps an older stale
 * directory from winning, so after the bounded wait the registration is
 * the lesser evil; it is logged loudly for the record.
 */
#define SVC_VAS_CAND_AGE_MS	15000u

static void svc_vas_candidates_age_out(struct nv_vgpu_device *vgpu)
{
	int i;

	for (i = 0; i < SVC_VAS_CAND_MAX; i++) {
		struct sema_vaspace_desc d;

		if (!svc_vas_cand[i].valid)
			continue;
		if (time_before(jiffies, svc_vas_cand[i].stamp +
				msecs_to_jiffies(SVC_VAS_CAND_AGE_MS)))
			continue;
		memset(&d, 0, sizeof(d));
		d.h_vaspace = svc_vas_cand[i].h_vaspace;
		d.pdb = svc_vas_cand[i].pdb;
		d.num_entries = svc_vas_cand[i].entries;
		d.b_vidmem = svc_vas_cand[i].vidmem;
		pr_warn("sema-svc: VAS 0x%x page directory registered UNVERIFIED after %u ms parked (pdb=0x%llx entries=%u; the content-verified ring walk never anchored this boot)\n",
			d.h_vaspace, SVC_VAS_CAND_AGE_MS, d.pdb,
			d.num_entries);
		gsp_sema_service_vaspace_add(&d);
		svc_vas_cand[i].valid = false;
	}
}

/*
 * Verify each parked candidate against one content-validated translation
 * (the ring VA -> PA the RAM scan just proved): walk the ring page through
 * the candidate and register only the directory that reproduces it. Runs on
 * the service thread from the ring-scan latch; the walk itself is cheap (a
 * few table reads).
 */
static void svc_vas_candidates_verify(struct nv_vgpu_device *vgpu, u64 va,
				      u64 pa)
{
	int i;

	for (i = 0; i < SVC_VAS_CAND_MAX; i++) {
		u64 wpa = 0;
		int wap = 0;
		int ap = svc_vas_cand[i].vidmem ? SVC_APERTURE_FB
						: SVC_APERTURE_SYS;
		struct sema_vaspace_desc d;

		if (!svc_vas_cand[i].valid)
			continue;
		if (svc_gmmu_walk(vgpu, svc_vas_cand[i].pdb,
				  svc_vas_cand[i].entries, va & ~0xfffULL,
				  ap, &wpa, &wap, false) ||
		    (wpa & ~0xfffULL) != (pa & ~0xfffULL))
			continue;
		memset(&d, 0, sizeof(d));
		d.h_vaspace = svc_vas_cand[i].h_vaspace;
		d.pdb = svc_vas_cand[i].pdb;
		d.num_entries = svc_vas_cand[i].entries;
		d.b_vidmem = svc_vas_cand[i].vidmem;
		gsp_sema_service_vaspace_add(&d);
		svc_vas_cand[i].valid = false;
		pr_info("sema-svc: VAS 0x%x page directory registered after verified ring walk (pdb=0x%llx entries=%u ap=%d)\n",
			d.h_vaspace, d.pdb, d.num_entries, ap);
		break;
	}
}

void gsp_sema_service_vaspace_add(const struct sema_vaspace_desc *desc)
{
	struct svc_vaspace *vs = NULL;
	unsigned long flags;
	int i;

	if (!desc || !desc->pdb || !desc->num_entries)
		return;

	spin_lock_irqsave(&svc.vas_lock, flags);
	for (i = 0; i < SVC_MAX_VASPACES; i++) {
		if (svc.vas[i].valid && svc.vas[i].h_vaspace == desc->h_vaspace) {
			vs = &svc.vas[i];
			break;
		}
		if (!vs && !svc.vas[i].valid)
			vs = &svc.vas[i];
	}
	/*
	 * r459: the table is 8 slots and the guest driver does not always
	 * send a teardown for a client's VA space (observed: 23 distinct
	 * registrations, 0 drops in one boot). Once all slots hold a dead
	 * client's directory, a NEW client's registration found no slot and
	 * every walk of its VAs failed (copies rc=-2, launches reading
	 * stale pages - the 10th-client mid-boot degradation). Evict the
	 * least-recently-registered entry instead of refusing the new one;
	 * the old client is gone and its directory pointer is dead guest
	 * memory, so the eviction can only remove stale authority.
	 */
	if (!vs) {
		unsigned long oldest = 0;
		int oi = 0;

		for (i = 0; i < SVC_MAX_VASPACES; i++) {
			if (!svc.vas[i].valid)
				continue;
			if (!oldest || time_before(svc.vas[i].stamp, oldest)) {
				oldest = svc.vas[i].stamp;
				oi = i;
			}
		}
		vs = &svc.vas[oi];
		pr_info("sema-svc: VA space table full; evicting 0x%x (pdb=0x%llx) for 0x%x\n",
			vs->h_vaspace, vs->pdb, desc->h_vaspace);
	}
	if (vs) {
		vs->valid = true;
		vs->h_vaspace = desc->h_vaspace;
		vs->pdb = desc->pdb;
		vs->entries = desc->num_entries;
		vs->ap = desc->b_vidmem ? SVC_APERTURE_FB : SVC_APERTURE_SYS;
		vs->stamp = jiffies;
		/* A new directory invalidates what we learned from the old one. */
		memset(svc.lat, 0, sizeof(svc.lat));
	}
	spin_unlock_irqrestore(&svc.vas_lock, flags);

	if (vs)
		pr_info("sema-svc: VA space 0x%x page directory 0x%llx entries=%u aperture=%s\n",
			desc->h_vaspace, desc->pdb, desc->num_entries,
			desc->b_vidmem ? "vidmem" : "sysmem");
}

void gsp_sema_service_vaspace_del(u32 h_vaspace)
{
	unsigned long flags;
	int i;

	spin_lock_irqsave(&svc.vas_lock, flags);
	for (i = 0; i < SVC_MAX_VASPACES; i++) {
		if (svc.vas[i].valid && svc.vas[i].h_vaspace == h_vaspace) {
			svc.vas[i].valid = false;
			memset(svc.lat, 0, sizeof(svc.lat));
			pr_info("sema-svc: VA space 0x%x page directory dropped\n",
				h_vaspace);
			break;
		}
	}
	spin_unlock_irqrestore(&svc.vas_lock, flags);
}

/*
 * The client's vidmem VAs are its window base plus the vidmem offset, and the
 * backing store is the emulated BAR1 buffer. Everything else that resolves
 * goes through the discovered guest-RAM map.
 *
 * The window base is not 0x200000000: the observed layout places the first
 * user vidmem allocation at offset 0x80000 (the low 512 KB of the frame
 * buffer are reserved), so VA 0x200215000 backs vidmem offset 0x195000.
 * Verified against the guest's own view of its GPFIFO rings and USERD.
 */
#define SVC_VIDMEM_VA_BASE	0x200080000ULL
#define SVC_VIDMEM_VA_LO	0x200000000ULL	/* anything in the window below
						 * the base is still vidmem, but
						 * never maps into the buffer */

static int svc_map_lookup(u64 gpu_va, u64 *pa);
static int svc_op_translate(struct nv_vgpu_device *vgpu, u64 va, u64 *addr,
			    u32 *aperture);

/* ------------------------------------------------------------------ */
/* client page-table walk                                              */
/* ------------------------------------------------------------------ */
/*
 * The driver builds its own page tables for the GPU VA spaces it owns and
 * publishes each top-level directory through SET_PAGE_DIRECTORY. With those
 * directories the service can translate the client's GPU VAs directly - the
 * authoritative answer, and independent of any heuristic discovery.
 *
 * The format is the GP10X/VER2 GMMU layout used from Pascal through Ampere:
 *
 *   PD3 [48:47] -> PD2 [46:38] -> PD1 [37:29] -> PD0 [28:21]
 *                                                  dual entry (16 bytes):
 *                                                   big   half -> PT_BIG [20:16]
 *                                                   small half -> PT_4K  [20:12]
 *
 * A directory entry carries the aperture in bits 2:1 (0 = invalid, 1 = video
 * memory, 2 = system coherent, 3 = system non-coherent) and the child address
 * (>> 12) in bits 32:8 for video memory and bits 53:8 for system memory. The
 * PD0 dual entry is 16 bytes: the big half (offset 0) is either a 2 MB leaf
 * PTE (bit 0 = IS_PTE = 1, regular PTE encoding) or, with bit 0 clear, a
 * pointer for 64 KB pages; the small half (offset 8) points to a 4 KB page
 * table (bit 0 clear). Bit 0 of a leaf entry is VALID; on a single directory
 * entry it is IS_PDE (0 = points to the next level).
 */
#define SVC_MMU_VA_BITS		49
#define SVC_MMU_AP_VID		1	/* in directory entries */
#define SVC_MMU_AP_SYS_COH	2
#define SVC_MMU_AP_SYS_NC	3
#define SVC_MMU_PTE_AP_VID	0	/* in page table entries */
#define SVC_MMU_PTE_AP_PEER	1
#define SVC_MMU_PTE_AP_SYS_COH	2
#define SVC_MMU_PTE_AP_SYS_NC	3

/*
 * Address field decode for NV_MMU_VER2 (Turing+) PDEs and PTEs: the encoder
 * stores `address >> 12` in bits 32:8 for video memory and bits 53:8 for
 * system memory. The previous mask-and-keep decode omitted the *left* shift
 * by 12, so every child pointer and leaf came out 16x too small (0x20200
 * instead of 0x202000) and no walk ever found a mapping (walks_ok=0 on every
 * boot). Verified against live page tables: a directory entry 0x2020a
 * resolves to table 0x202000 and the leaf 0x0600000000760001 (aperture VID,
 * KIND=6 GENERIC_MEMORY) resolves to PA 0x7600000.
 */
static u64 svc_pte_addr(u64 e, bool vidmem)
{
	if (vidmem)
		return ((e >> 8) & 0x0000000001FFFFFFULL) << 12;
	return ((e >> 8) & 0x00003FFFFFFFFFFFULL) << 12;
}

/* Return the file/buffer selector (SVC_APERTURE_*) for an entry bit-field. */
static int svc_pte_aperture(u32 ap)
{
	if (ap == SVC_MMU_PTE_AP_VID)
		return SVC_APERTURE_FB;
	if (ap == SVC_MMU_PTE_AP_PEER)
		return -ENODEV;
	return SVC_APERTURE_SYS;
}

static int svc_pde_aperture(u32 ap)
{
	if (ap == SVC_MMU_AP_VID)
		return SVC_APERTURE_FB;
	if (ap == SVC_MMU_AP_SYS_COH || ap == SVC_MMU_AP_SYS_NC)
		return SVC_APERTURE_SYS;
	return -ENODEV;
}

/*
 * A translated address is only usable if it lies inside the aperture that
 * backs it: guest RAM up to the module's RAM limit for system memory, and the
 * emulated vidmem buffer for video memory. Rejecting out-of-range results also
 * stops a bogus page-table chain from being mistaken for a translation.
 */
static bool svc_ap_ok(struct nv_vgpu_device *vgpu, u64 addr, int ap)
{
	if (ap == SVC_APERTURE_FB)
		return vgpu->bars[1].vaddr && addr + 8 <= svc_fb_shadow_size(vgpu);
	return addr + 8 <= SEMA_PA_MAX;
}

static int svc_read_ent(struct nv_vgpu_device *vgpu, u64 table, u64 off,
			int ap, u64 *out)
{
	if (!svc_ap_ok(vgpu, table + off, ap))
		return -ENOENT;
	if (svc_read_ap(vgpu, table + off,
			ap == SVC_APERTURE_FB ? SVC_APERTURE_FB
					      : SVC_APERTURE_SYS,
			out, sizeof(*out)))
		return -ENOENT;
	return 0;
}

/*
 * Leaf lookup under a table: read the PTE at `index`, validate it and return
 * the backing address plus its aperture.
 */
static int svc_pte_leaf(struct nv_vgpu_device *vgpu, u64 table, int tap,
			u32 index, u64 *addr, int *ap)
{
	u64 e;
	int eap;

	if (svc_read_ent(vgpu, table, 8 * index, tap, &e))
		return -ENOENT;
	if (!(e & 1))		/* VALID */
		return -ENOENT;
	eap = svc_pte_aperture((e >> 1) & 0x3);
	if (eap < 0)
		return -ENOENT;
	*addr = svc_pte_addr(e, eap == SVC_APERTURE_FB);
	if (!svc_ap_ok(vgpu, *addr, eap))
		return -ENOENT;
	*ap = eap;
	return 0;
}

/*
 * Walk the four-level page table rooted at `pdb` for one VA. Directory levels
 * hold single 8-byte entries (PD3 root -> PD2 -> PD1) except PD0, whose entry
 * is the 16-byte dual entry (big half first, small half second).
 */
static int svc_gmmu_walk(struct nv_vgpu_device *vgpu, u64 pdb, u32 entries,
			 u64 va, int tap, u64 *addr, int *ap, bool trace)
{
	u64 table = pdb;
	u32 root_bits, idx, level;
	u64 big, small;
	int sap, bap;

	root_bits = ilog2(entries ? entries : 1);
	if (root_bits < 1 || root_bits > 12)
		return -ENOENT;

	if (!table)
		return -ENOENT;

	for (level = 0; level < 3; level++) {
		u64 e;
		u32 bits, shift;
		int eap;

		if (level == 0) {
			bits = root_bits;
			shift = SVC_MMU_VA_BITS - root_bits;
		} else {
			bits = 9;
			shift = 29 + 9 * (2 - level);
		}
		idx = (u32)((va >> shift) & ((1u << bits) - 1));
		if (svc_read_ent(vgpu, table, 8 * idx, tap, &e)) {
			if (trace)
				pr_info("sema-walk:   L%u read fail table=0x%llx idx=%u\n",
					level, table, idx);
			return -ENOENT;
		}
		if (trace)
			pr_info("sema-walk:   L%u e=0x%016llx idx=%u\n",
				level, e, idx);
		/* A page at a directory level would cover at least 2^38 bytes;
		 * the driver never maps those, so treat it as a false chain. */
		if (e & 1)
			return -ENOENT;
		eap = svc_pde_aperture((e >> 1) & 0x3);
		if (eap < 0)
			return -ENOENT;
		tap = eap;
		table = svc_pte_addr(e, eap == SVC_APERTURE_FB);
		if (!svc_ap_ok(vgpu, table, eap))
			return -ENOENT;
	}

	/*
	 * PD0: one dual entry per index (big half then small half).
	 * Geometry per the driver's own GMMU format (gp10x family):
	 * PD3 [48:47], PD2 [46:38], PD1 [37:29], PD0 [28:21], PT
	 * [20:12]. PD0 is 8 bits - an earlier 0x1ff experiment here was
	 * reverted; the observed +2 MB client-page phase is NOT a PD0
	 * index error.
	 */
	idx = (va >> 21) & 0xff;
	if (trace)
		pr_info("sema-walk:   PD0 table=0x%llx idx=%u va=0x%llx tap=%d\n",
			table, idx, va, tap);
	if (svc_read_ap(vgpu, table + 16 * idx,
			tap == SVC_APERTURE_FB ? SVC_APERTURE_FB
					       : SVC_APERTURE_SYS,
			&big, sizeof(big)) ||
	    svc_read_ap(vgpu, table + 16 * idx + 8,
			tap == SVC_APERTURE_FB ? SVC_APERTURE_FB
					       : SVC_APERTURE_SYS,
			&small, sizeof(small)))
		return -ENOENT;
	if (trace)
		pr_info("sema-walk:   PD0 big=0x%016llx small=0x%016llx\n",
			big, small);

	/* Small half: 4 KB page table under it. */
	sap = svc_pde_aperture(((small >> 1) & 0x3));
	if (sap >= 0 && !(small & 1)) {
		u64 t = svc_pte_addr(small, sap == SVC_APERTURE_FB);

		if (t && !svc_pte_leaf(vgpu, t, sap, (va >> 12) & 0x1ff,
				       addr, ap)) {
			*addr += va & 0xfff;
			return 0;
		}
		if (trace)
			pr_info("sema-walk:   small miss sap=%d t=0x%llx\n",
				sap, t);
	} else if (trace) {
		pr_info("sema-walk:   small skip sap=%d small&1=%llu\n",
			sap, small & 1);
	}

	/* Big half: a 2 MB page here, or a large (64 KB) page table. */
	if (big & 1) {
		bap = svc_pte_aperture((big >> 1) & 0x3);
		if (bap >= 0) {
			u64 a = svc_pte_addr(big, bap == SVC_APERTURE_FB) +
				(va & ((1ULL << 21) - 1));

			/*
			 * ISSUE-0002 (r75b): validate the 2 MB leaf against
			 * the aperture bounds like every other leaf path; an
			 * unchecked out-of-shadow result must fall through to
			 * the shadow fallback, not reach the copy path.
			 */
			if (svc_ap_ok(vgpu, a, bap)) {
				*addr = a;
				*ap = bap;
				return 0;
			}
		}
	}
	bap = svc_pde_aperture((big >> 1) & 0x3);
	if (bap >= 0) {
		u64 t = svc_pte_addr(big, bap == SVC_APERTURE_FB);

		if (t && !svc_pte_leaf(vgpu, t, bap, (va >> 16) & 0x1f,
				       addr, ap)) {
			*addr += va & 0xffff;
			return 0;
		}
	}
	if (trace)
		pr_info("sema-walk:   no leaf va=0x%llx big=0x%llx small=0x%llx\n",
			va, big, small);
	return -ENOENT;
}

/*
 * Page directories the driver published (SET_PAGE_DIRECTORY).
 */
static int svc_walk_vaspaces(struct nv_vgpu_device *vgpu, u64 va,
			     u64 *addr, int *ap)
{
	unsigned long flags;
	struct svc_vaspace local[SVC_MAX_VASPACES];
	int i, n = 0, rc = -ENOENT;
	bool trace = svc.walks_ok + svc.walks_miss < 24;

	/*
	 * Snapshot the published VA spaces under the lock, then walk
	 * unlocked: svc_gmmu_walk reads guest memory through VFIO
	 * (vfio_dma_rw takes a mutex and may sleep), so it must never run
	 * with svc.vas_lock held (the "scheduling while atomic" BUG in the
	 * r9 service log).
	 */
	spin_lock_irqsave(&svc.vas_lock, flags);
	for (i = 0; i < SVC_MAX_VASPACES; i++) {
		if (svc.vas[i].valid)
			local[n++] = svc.vas[i];
	}
	spin_unlock_irqrestore(&svc.vas_lock, flags);

	/*
	 * r459: try the NEWEST registration first. A dead client's stale
	 * directory (the table outlives clients; only 8 slots) can still
	 * resolve a VA - through guest memory the driver has since reused -
	 * to a wrong page, and the first success wins. Ordering by the
	 * registration stamp makes the live client's directory the
	 * authority and only falls through to older ones when it cannot
	 * answer.
	 */
	for (i = 1; i < n; i++) {
		struct svc_vaspace k = local[i];
		int j = i - 1;

		while (j >= 0 && time_before(local[j].stamp, k.stamp)) {
			local[j + 1] = local[j];
			j--;
		}
		local[j + 1] = k;
	}

	for (i = 0; i < n; i++) {
		int alt;

		if (va >> SVC_MMU_VA_BITS)
			break;
		if (trace)
			pr_info("sema-walk[%d]: va=0x%llx pdb=0x%llx entries=%u\n",
				i, va, local[i].pdb, local[i].entries);
		/*
		 * Try the aperture the driver named first, then the other one:
		 * the aperture encoding has changed between driver generations
		 * and a wrong guess only costs a rejected walk.
		 */
		alt = local[i].ap == SVC_APERTURE_FB ? SVC_APERTURE_SYS
						     : SVC_APERTURE_FB;
		if (!svc_gmmu_walk(vgpu, local[i].pdb, local[i].entries, va,
				   local[i].ap, addr, ap, trace) ||
		    !svc_gmmu_walk(vgpu, local[i].pdb, local[i].entries, va,
				   alt, addr, ap, trace)) {
			svc.walks_ok++;
			rc = 0;
			break;
		}
	}
	if (rc)
		svc.walks_miss++;
	return rc;
}

/*
 * Self-discovering the page directory.
 *
 * The published directories are not always usable (a guest can publish a
 * directory location the host never gets to see written), so as a fallback
 * find the directory by verification: take pairs of GPU VAs whose backing
 * guest page is already known (the discovered VA->PA map), and accept the
 * first guest page that, used as a top-level directory, reproduces several of
 * those translations exactly. A wrong candidate cannot pass that test, so no
 * layout assumption is needed to trust the result; only the entry encoding
 * (which the walk itself applies consistently) is shared.
 */
static u64 svc_pd_base;
static int svc_pd_ap;
static u32 svc_pd_entries;
/*
 * Discovery is retryable, not one-shot (ISSUE-0001 durable direction).
 *
 * The first call can happen before the client has written the page tables
 * (the sva/spa samples do not exist yet) or before enough verified pairs are
 * known; the old latch (`svc_pd_tried = 1` before any scan) then disabled the
 * only kernel-native source that covers pool/push windows the content-scanned
 * map and the published directories miss, for the rest of the boot, even
 * though the samples it needs appear seconds later. Re-arm on new evidence
 * instead: an attempt that could not run does not latch, and a scan runs only
 * when the sample set changed since the last one (fingerprint), bounded by
 * SVC_PD_ATTEMPTS_MAX scans per boot - the same order as the old
 * one-per-pairing re-arm.
 */
#define SVC_PD_ATTEMPTS_MAX	8
static u8  svc_pd_attempts;	/* scans actually run (not sample misses) */
static u64 svc_pd_ev_hash;	/* fingerprint of the sample set last scanned */
static u8  svc_pd_found;
#define SVC_PD_SAMPLES	8
#define SVC_PD_MIN_HITS	4

static u32 svc_pd_cands;
static u32 svc_pd_best;

static void svc_pd_try_candidate(struct nv_vgpu_device *vgpu, u64 cand,
				 int ap, const u64 *sva, const u64 *spa,
				 u32 nsamp)
{
	u32 i, hits = 0;

	svc_pd_cands++;

	for (i = 0; i < nsamp; i++) {
		u64 a = 0;
		int eap = 0;

		if (!svc_gmmu_walk(vgpu, cand, 4, sva[i], ap, &a, &eap, false) &&
		    (a & ~0xfffULL) == (spa[i] & ~0xfffULL))
			hits++;
	}
	if (hits > svc_pd_best)
		svc_pd_best = hits;
	if (hits >= SVC_PD_MIN_HITS) {
		svc_pd_base = cand;
		svc_pd_ap = ap;
		svc_pd_entries = 4;
		svc_pd_found = 1;
		pr_info("sema-svc: discovered page directory 0x%llx (%s), %u/%u sample translations verified\n",
			cand, ap == SVC_APERTURE_FB ? "vidmem" : "ram",
			hits, nsamp);
	}
}

static void svc_pd_discover(struct nv_vgpu_device *vgpu)
{
	u64 sva[SVC_PD_SAMPLES], spa[SVC_PD_SAMPLES];
	u32 i, n = 0, step;
	u64 chunk = 64 * 1024;
	u8 *buf;
	int pass;

	if (svc_pd_found || svc_pd_attempts >= SVC_PD_ATTEMPTS_MAX)
		return;

	/*
	 * Pinned push-buffer pairs are the strongest samples available: they
	 * are UVM-internal VAs whose translation was verified by content, and
	 * the directory that maps them is the one that translates the rest of
	 * the push-buffer pool. Fall back to the discovered VA->PA map while
	 * fewer than SVC_PD_MIN_HITS of them exist: that map also holds pairs
	 * from other VA spaces and no single directory reproduces a mixed set.
	 */
	for (i = 0; i < svc_pb_n && n < SVC_PD_SAMPLES; i++) {
		if (!svc_pb[i].va)
			continue;
		sva[n] = svc_pb[i].va;
		spa[n] = svc_pb[i].pa_page;
		n++;
	}
	if (n < SVC_PD_MIN_HITS) {
		n = 0;
		/*
		 * r510: a LARGE map is a mixed set of VA spaces cached over
		 * the whole guest boot (the comment above already names the
		 * consequence: no single directory reproduces a mixed set), so
		 * scanning with its stride subsample burns the attempts budget
		 * on evidence that cannot succeed - and by the time the
		 * push-buffer pairs (the strongest samples) exist, the budget
		 * is spent (r508/r509 witness: 'not found (base=0x0 ap=ram
		 * cands=39621 best=0/8)' during the first client, eight RAM
		 * walks consumed, every later client's high argument pointers
		 * unresolvable - the terminal class). Only a SMALL map, which
		 * is one session's own pairs, still falls back; otherwise wait
		 * for the push-buffer pairs and keep the attempts.
		 */
		if (svc.map_n > (u32)(SVC_PD_SAMPLES * 2) ||
		    svc.map_n < SVC_PD_SAMPLES)
			return;	/* no coherent evidence yet: retry later */
		step = svc.map_n / SVC_PD_SAMPLES;
		for (i = 0; i < SVC_PD_SAMPLES; i++) {
			sva[i] = svc.map[i * step].gpu_page;
			spa[i] = svc.map[i * step].pa_page;
			if (sva[i] >> SVC_MMU_VA_BITS)
				return;	/* outside the walkable VA range */
			n++;
		}
	}
	if (!n)
		return;
	/*
	 * One scan per distinct sample set: a miss on the same evidence cannot
	 * succeed on a retry, and the scan costs a full RAM walk. A changed
	 * sample set (a new pinned pair, or a rebuilt map) is new evidence and
	 * re-arms the scan. The fingerprint uses the values, not just the
	 * count, because reaching four pinned pairs replaces the map samples
	 * one-for-one and can leave the count unchanged.
	 */
	{
		u64 ev = n;

		for (i = 0; i < n; i++)
			ev = (ev + sva[i] + (spa[i] << 12)) * 1000003;
		if (svc_pd_attempts && ev == svc_pd_ev_hash)
			return;
		svc_pd_ev_hash = ev;
	}
	svc_pd_attempts++;

	/* Guest RAM first, then the emulated vidmem. Page directories are page
	 * aligned, and every VA here is below 2^47, so the root entry that
	 * matters is the first one of the page. */
	for (pass = 0; pass < 2 && !svc_pd_found; pass++) {
		int ap = pass == 0 ? SVC_APERTURE_SYS : SVC_APERTURE_FB;
		u64 limit = pass == 0 ? SEMA_PA_MAX : svc_fb_shadow_size(vgpu);
		u8 *fb = (u8 *)vgpu->bars[1].vaddr;
		u64 gpa;

		buf = kmalloc(chunk, GFP_KERNEL);
		if (!buf)
			return;
		for (gpa = 0; gpa < limit && !svc_pd_found; gpa += chunk) {
			u32 len = (u32)min_t(u64, chunk, limit - gpa);
			u64 off;

			if (pass == 0) {
				if (svc_read(vgpu, gpa, buf, len))
					continue;
			} else {
				if (!fb)
					break;
				memcpy(buf, fb + gpa, len);
			}
			for (off = 0; off + 8 <= len && !svc_pd_found;
			     off += SEMA_PAGE_SIZE) {
				u64 e;

				memcpy(&e, buf + off, sizeof(e));
				if (!(e & 1) && ((e >> 1) & 0x3))
					svc_pd_try_candidate(vgpu, gpa + off,
							     ap, sva, spa, n);
			}
		}
		kfree(buf);
	}
	pr_info("sema-svc: page directory discovery: %s (base=0x%llx ap=%s cands=%u best=%u/%u)\n",
		svc_pd_found ? "found" : "not found", svc_pd_base,
		svc_pd_ap == SVC_APERTURE_FB ? "vidmem" : "ram",
		svc_pd_cands, svc_pd_best, n);
}

/*
 * m177c: a SECOND discovered-directory slot for the UVM SYS VA space (the
 * 0x2xxxxxxx family: GR rings/pushes, QMD windows, counter pages). The
 * primary slot (above) is validated against rm_mem-content pairs - the
 * 0x1xxxxxxx pool family - and cannot walk the UVM space, so without pins
 * the counter page (0x20400fXXX) never resolved: the guest's KMD/UVM
 * epoch waited on completions that could never be written and re-ran its
 * ~103 s retry loop forever (r194/r195: 'rel-apply ... slot pending' x8,
 * then silence). Samples for this slot are content-VERIFIED
 * (push_va -> push_pa) pairs from the GR content discovery and the CE
 * push pairing: the push bytes themselves are the proof, and they live in
 * exactly the space this directory maps.
 */
#define SVC_PD_RING_SAMPLES 8
static u64 svc_pd_r_v[SVC_PD_RING_SAMPLES];
static u64 svc_pd_r_pa[SVC_PD_RING_SAMPLES];
static u32 svc_pd_r_n;
static u64 svc_pd_r_base;
static int svc_pd_r_ap;
static u8  svc_pd_r_found;
static u8  svc_pd_r_attempts;
static u64 svc_pd_r_ev_hash;

static void svc_pd_ring_note(u64 va, u64 pa)
{
	u32 i;

	if (!va || !pa)
		return;
	va &= ~0xfffULL;
	pa &= ~0xfffULL;
	for (i = 0; i < svc_pd_r_n; i++)
		if (svc_pd_r_v[i] == va)
			return;
	if (svc_pd_r_n < SVC_PD_RING_SAMPLES) {
		svc_pd_r_v[svc_pd_r_n] = va;
		svc_pd_r_pa[svc_pd_r_n] = pa;
		svc_pd_r_n++;
	}
}

static void svc_pd_ring_discover(struct nv_vgpu_device *vgpu)
{
	u64 chunk = 64 * 1024;
	u8 *buf;
	u64 gpa;
	u64 ev = svc_pd_r_n;
	u32 i;

	if (svc_pd_r_found || svc_pd_r_attempts >= SVC_PD_ATTEMPTS_MAX)
		return;
	if (svc_pd_r_n < SVC_PD_MIN_HITS)
		return;
	for (i = 0; i < svc_pd_r_n; i++)
		ev = (ev + svc_pd_r_v[i] + (svc_pd_r_pa[i] << 12)) * 1000003;
	if (svc_pd_r_attempts && ev == svc_pd_r_ev_hash)
		return;
	svc_pd_r_ev_hash = ev;
	svc_pd_r_attempts++;

	buf = kmalloc(chunk, GFP_KERNEL);
	if (!buf)
		return;
	for (gpa = 0; gpa < SEMA_PA_MAX && !svc_pd_r_found; gpa += chunk) {
		u32 len = (u32)min_t(u64, chunk, SEMA_PA_MAX - gpa);
		u64 off;

		if (svc_read(vgpu, gpa, buf, len))
			continue;
		for (off = 0; off + 8 <= len && !svc_pd_r_found;
		     off += SEMA_PAGE_SIZE) {
			u64 e;
			u64 a = 0;
			int eap = 0;
			u32 hits = 1;

			memcpy(&e, buf + off, sizeof(e));
			if ((e & 1) || !((e >> 1) & 0x3))
				continue;
			/* First sample rejects almost every candidate. */
			if (svc_gmmu_walk(vgpu, gpa + off, 4, svc_pd_r_v[0],
					  SVC_APERTURE_SYS, &a, &eap, false) ||
			    (a & ~0xfffULL) != svc_pd_r_pa[0])
				continue;
			for (i = 1; i < svc_pd_r_n; i++) {
				if (!svc_gmmu_walk(vgpu, gpa + off, 4,
						   svc_pd_r_v[i],
						   SVC_APERTURE_SYS, &a, &eap,
						   false) &&
				    (a & ~0xfffULL) == svc_pd_r_pa[i])
					hits++;
			}
			if (hits >= SVC_PD_MIN_HITS) {
				svc_pd_r_base = gpa + off;
				svc_pd_r_ap = SVC_APERTURE_SYS;
				svc_pd_r_found = 1;
				pr_info("sema-svc: discovered UVM ring-space page directory 0x%llx (ram), %u/%u content-verified samples\n",
					svc_pd_r_base, hits, svc_pd_r_n);
			}
		}
	}
	kfree(buf);
}

static int svc_walk_discovered(struct nv_vgpu_device *vgpu, u64 va,
			       u64 *addr, int *ap)
{
	int rc = -ENOENT;

	if (svc_pd_found)
		rc = svc_gmmu_walk(vgpu, svc_pd_base, svc_pd_entries, va,
				   svc_pd_ap, addr, ap, false);
	if (rc && svc_pd_r_found)
		rc = svc_gmmu_walk(vgpu, svc_pd_r_base, 4, va,
				   svc_pd_r_ap, addr, ap, false);
	/*
	 * m177c: the ring-space directory discovery runs on new samples
	 * only (fingerprint + attempt cap inside). A first call with
	 * enough verified ring/push samples performs one bounded scan;
	 * after that this is a flag check.
	 */
	if (rc && !svc_pd_r_found && svc_pd_r_n >= SVC_PD_MIN_HITS)
		svc_pd_ring_discover(vgpu);
	if (rc && svc_pd_r_found)
		rc = svc_gmmu_walk(vgpu, svc_pd_r_base, 4, va,
				   svc_pd_r_ap, addr, ap, false);
	return rc;
}

/* Learned translations: a walk costs a handful of guest reads, so cache the
 * successes and answer repeats without touching the page tables again. A cache
 * line covers a whole page, so arrays of semaphores in one page all resolve. */
static int svc_lat_lookup(u64 va, u64 *addr, int *ap)
{
	struct svc_lat *l = &svc.lat[(va >> SEMA_PAGE_SHIFT) % SVC_LAT_MAX];

	if (l->valid &&
	    (l->va & ~(u64)(SEMA_PAGE_SIZE - 1)) ==
	    (va & ~(u64)(SEMA_PAGE_SIZE - 1))) {
		*addr = (l->addr & ~(u64)(SEMA_PAGE_SIZE - 1)) |
			(va & (SEMA_PAGE_SIZE - 1));
		*ap = l->ap;
		svc.lat_hits++;
		return 0;
	}
	return -ENOENT;
}

static void svc_lat_store(u64 va, u64 addr, int ap)
{
	struct svc_lat *l = &svc.lat[(va >> SEMA_PAGE_SHIFT) % SVC_LAT_MAX];

	l->va = va & ~(u64)(SEMA_PAGE_SIZE - 1);
	l->addr = addr & ~(u64)(SEMA_PAGE_SIZE - 1);
	l->ap = ap;
	l->valid = true;
}

/*
 * VA shadow: page-granular backing for device VAs whose VA->PA translation
 * cannot be derived from the guest's page tables.
 *
 * The UVM client's device allocations live at high virtual addresses whose
 * page tables the emulation cannot walk (the discovered directory is
 * pool-local, the published directories miss the client VAs and the targeted
 * rm_mem scan only finds sysmem records). Every write into such a VA used to
 * be dropped and every read failed, so a kernel's output could never reach
 * the guest and the guest's own HtoD/DtoH data never reached the host.
 *
 * The shadow makes those VAs byte-addressable without a translation: a write
 * that cannot be translated is copied into a page record keyed by its VA, and
 * reads are served from the record. Once a page has a record it stays
 * authoritative for that page, so a translation learned later cannot make
 * writer and reader disagree. The backing is plain anonymous pages
 * (kzalloc), so unwritten bytes read as zero.
 *
 * Only service-thread users touch the shadow (copies, inline writes, bridge
 * reads/writes), like the rest of the pump state.
 */
#define SVC_VAS_SLOTS		8192	/* 32 MiB cap, 4 KiB records */
#define SVC_VAS_FLOOR		(1ULL << 40)	/* device-VA floor: 1 TiB */

struct svc_vas_rec {
	u64	va_page;	/* 0 = empty */
	u8	*data;
	/*
	 * r635: the page holds bytes a client/host WRITE actually landed
	 * (an H2D shadow-lane write, an inline write, a bridge write, an
	 * engine writeback). Synthetic pages minted by the GR fill serve
	 * zeros and must never be mistaken for the client's own content:
	 * only real content anchors a span or arms the launch-level anchor
	 * (without this flag the fill would re-anchor on its own minted
	 * pages and mint without bound across retry passes).
	 */
	u8	content;
};

static struct svc_vas_rec svc_vas[SVC_VAS_SLOTS];
static u32 svc_vas_n;
static u64 svc_vas_log;
static u64 svc_vas_warn;

static u32 svc_vas_hash(u64 va_page)
{
	return (u32)((va_page >> SEMA_PAGE_SHIFT) * 2654435761u) &
	       (SVC_VAS_SLOTS - 1);
}

static struct svc_vas_rec *svc_vas_find(u64 va)
{
	u64 page = va & ~(u64)(SEMA_PAGE_SIZE - 1);
	u32 h = svc_vas_hash(page);
	u32 probe;

	for (probe = 0; probe < SVC_VAS_SLOTS; probe++) {
		struct svc_vas_rec *r = &svc_vas[(h + probe) & (SVC_VAS_SLOTS - 1)];

		if (!r->va_page)
			return NULL;
		if (r->va_page == page)
			return r;
	}
	return NULL;
}

static bool svc_vas_has(u64 va)
{
	return svc_vas_find(va) != NULL;
}

/* r635: the page holds REAL written content (not a synthetic zero page). */
static bool svc_vas_has_content(u64 va)
{
	struct svc_vas_rec *r = svc_vas_find(va);

	return r && r->content;
}

/*
 * A VA may receive a new shadow record only when it is engine-only device
 * memory: high in the client VA space, where the guest's own sysmem objects
 * never live (observed sysmem VAs are below 6 GiB, device allocations above
 * 100 TiB). Explicit sources (GRCE inline writes, the bridge's output write)
 * shadow any VA because their target is device memory by construction.
 */
bool gsp_sema_no_shadow;	/* r626 A/B: disable the shadow lane */
module_param_named(sema_no_shadow, gsp_sema_no_shadow, bool, 0644);
MODULE_PARM_DESC(sema_no_shadow,
	"Disable the VA shadow lane (copy-dst and fill fallbacks) for an A/B boot; unresolved device VAs hold instead (default 0)");

static bool svc_vas_can_shadow(u64 va)
{
	/*
	 * r626 A/B: with the knob set, every shadow fallback is refused and
	 * the caller takes its -ENOENT/hold path. The r613c/r616/r623c
	 * corruption class (nvidia channel structures overwritten with
	 * PTE-like 0x444../0x4456.. patterns, fatal panic in
	 * kchannelGetGfid_IMPL via nvGpuOpsStopChannel) follows the
	 * shadow-lane era; this knob isolates the lane as a variable.
	 */
	if (gsp_sema_no_shadow)
		return false;
	return va >= SVC_VAS_FLOOR;
}

static struct svc_vas_rec *svc_vas_get(u64 va, bool create)
{
	u64 page = va & ~(u64)(SEMA_PAGE_SIZE - 1);
	u32 h = svc_vas_hash(page);
	u32 probe;

	for (probe = 0; probe < SVC_VAS_SLOTS; probe++) {
		struct svc_vas_rec *r = &svc_vas[(h + probe) & (SVC_VAS_SLOTS - 1)];

		if (r->va_page == page)
			return r;
		if (!r->va_page) {
			if (!create)
				return NULL;
			r->data = kzalloc(SEMA_PAGE_SIZE, GFP_KERNEL);
			if (!r->data)
				return NULL;
			r->va_page = page;
			svc_vas_n++;
			if (svc_vas_log < 16) {
				svc_vas_log++;
				pr_info("sema-vas: shadow page va=0x%llx (n=%u)\n",
					page, svc_vas_n);
			}
			return r;
		}
	}
	if (svc_vas_warn < 8) {
		svc_vas_warn++;
		pr_warn("sema-vas: shadow table full (%u pages), write va=0x%llx dropped\n",
			svc_vas_n, va);
	}
	return NULL;
}

static int svc_vas_write(u64 va, const u8 *buf, size_t len)
{
	while (len) {
		size_t chunk = min_t(size_t, len,
				     SEMA_PAGE_SIZE -
				     (va & (SEMA_PAGE_SIZE - 1)));
		struct svc_vas_rec *r = svc_vas_get(va, true);

		if (!r)
			return -ENOMEM;
		memcpy(r->data + (va & (SEMA_PAGE_SIZE - 1)), buf, chunk);
		r->content = 1;	/* r635: real bytes landed here */
		svc.vas_writes += chunk;
		buf += chunk;
		va += chunk;
		len -= chunk;
	}
	return 0;
}

static int svc_vas_read(u64 va, u8 *buf, size_t len)
{
	while (len) {
		size_t chunk = min_t(size_t, len,
				     SEMA_PAGE_SIZE -
				     (va & (SEMA_PAGE_SIZE - 1)));
		struct svc_vas_rec *r = svc_vas_find(va);

		if (!r)
			return -ENOENT;
		memcpy(buf, r->data + (va & (SEMA_PAGE_SIZE - 1)), chunk);
		svc.vas_reads += chunk;
		buf += chunk;
		va += chunk;
		len -= chunk;
	}
	return 0;
}

static int svc_vas_fill(u64 va, const u8 *pat, size_t elem, size_t total)
{
	u8 bounce[256];
	size_t o;

	for (o = 0; o < total; ) {
		size_t chunk = min_t(size_t, total - o, sizeof(bounce));
		size_t i;

		for (i = 0; i + elem <= chunk; i += elem)
			memcpy(bounce + i, pat, elem);
		if (i < chunk)
			memcpy(bounce + i, pat, chunk - i);
		if (svc_vas_write(va + o, bounce, chunk))
			return -ENOMEM;
		o += chunk;
	}
	return 0;
}

static void svc_vas_free_all(void)
{
	u32 i;

	for (i = 0; i < SVC_VAS_SLOTS; i++) {
		kfree(svc_vas[i].data);
		svc_vas[i].data = NULL;
		svc_vas[i].va_page = 0;
	}
	svc_vas_n = 0;
}

static int pin_lookup_tab(const struct svc_pin *tab, u32 slots, u32 probe_max,
			  u64 va, u64 *pa, int *ap, bool skip_win)
{
	u64 page = va & ~(u64)(SEMA_PAGE_SIZE - 1);
	u32 mask = slots - 1;
	u32 h = (u32)((page >> SEMA_PAGE_SHIFT) * 2654435761u) & mask;
	u32 probe;

	for (probe = 0; probe < probe_max; probe++) {
		const struct svc_pin *p = &tab[(h + probe) & mask];

		if (!p->va_page)
			return -ENOENT;
		if (p->va_page == page) {
			/*
			 * The push read path asks for validated pins only:
			 * a window guess must not shadow the per-page
			 * sources it would otherwise resolve from.
			 */
			if (skip_win && p->win)
				return -ENOENT;
			*pa = p->pa_page | (va & (SEMA_PAGE_SIZE - 1));
			*ap = p->ap;
			return 0;
		}
	}
	return -ENOENT;
}

static void pin_store_tab(struct svc_pin *tab, u32 slots, u32 probe_max,
			  u32 *n, u64 *drops, u64 va, u64 pa, int ap, u8 win)
{
	u64 page = va & ~(u64)(SEMA_PAGE_SIZE - 1);
	u32 mask = slots - 1;
	u32 h = (u32)((page >> SEMA_PAGE_SHIFT) * 2654435761u) & mask;
	u32 probe;

	for (probe = 0; probe < probe_max; probe++) {
		struct svc_pin *p = &tab[(h + probe) & mask];

		if (!p->va_page || p->va_page == page) {
			if (!p->va_page)
				(*n)++;
			p->va_page = page;
			p->pa_page = pa & ~(u64)(SEMA_PAGE_SIZE - 1);
			p->ap = ap;
			p->win = win;
			return;
		}
	}
	(*drops)++;
}

static int svc_pin_lookup(u64 va, u64 *pa, int *ap)
{
	return pin_lookup_tab(svc.pin, SVC_PIN_SLOTS, SVC_PIN_PROBE, va, pa, ap,
			      false);
}

/*
 * Validated self-pins only (skip_win): what the push read path may use
 * without shadowing a better per-page source. Window guesses are served by
 * svc_pb_win_lookup() as the explicit last-resort fallback instead.
 */
static int svc_pin_lookup_valid(u64 va, u64 *pa, int *ap)
{
	return pin_lookup_tab(svc.pin, SVC_PIN_SLOTS, SVC_PIN_PROBE, va, pa, ap,
			      true);
}

static void svc_pin_store(u64 va, u64 pa, int ap)
{
	pin_store_tab(svc.pin, SVC_PIN_SLOTS, SVC_PIN_PROBE, &svc.pin_n,
		      &svc.pin_drop, va, pa, ap, 0);
}

/* The linear window convention of svc_pb_pair: a guess, never validated. */
static void svc_pin_store_win(u64 va, u64 pa, int ap)
{
	pin_store_tab(svc.pin, SVC_PIN_SLOTS, SVC_PIN_PROBE, &svc.pin_n,
		      &svc.pin_drop, va, pa, ap, 1);
}

/*
 * Injected (host-tool) translations. Kept separate from the discovered pin
 * table so a hand-verified VA->PA pair can never be shadowed, evicted or
 * silently dropped by the self-discovery stream: in the shared table a hot
 * hash cluster longer than the probe window dropped inserts while lookups
 * fell through to the content-scanned map and answered with a stale page
 * (observed: the CE push-buffer page resolved to a zero-filled page and
 * every push was "implausible").
 */
static inline bool svc_pool_sem_va(u64 va);
static void svc_pool_pa_forget(u64 va);

/*
 * Displaced injected translations (ISSUE-0002). Two independent host tools
 * inject the same VA page with different PAs; the guest-side pagemap stream
 * carries process truth, but a kernel-structure resolver can emit a stale
 * page after it. The pin table is one entry per page, so the last store
 * wins, and a pool release applied through the loser is lost while the
 * client polls the winner forever (observed: fresh pin va=0x121000000 ->
 * pa=0x1353ad000 displaced by a later pa=0x12e341000; the single release
 * write landed on the latter, host RAM readback showed the process's own
 * page still zero, and the second client spun in UVM registration). Keep
 * the displaced pair here and fan every pool release out to it as well: for
 * a sequential client a write into the stale page is harmless, and the page
 * the client actually polls is guaranteed to receive the value.
 */
#define SVC_IPIN_ALT_SLOTS	(1u << 12)
#define SVC_IPIN_ALT_PROBE	16

struct svc_ipin_alt {
	u64 va_page;
	u64 pa_page;
	int ap;		/* SVC_APERTURE_* of the displaced mapping */
};

static struct svc_ipin_alt svc_ipin_alt[SVC_IPIN_ALT_SLOTS];
static u64 svc_pushalt_hits;	/* push reads served by a displaced pair */
static u32 svc_pushalt_log;

static int svc_ipin_alt_lookup(u64 va, u64 *pa, int *ap)
{
	u64 page = va & ~(u64)(SEMA_PAGE_SIZE - 1);
	u32 mask = SVC_IPIN_ALT_SLOTS - 1;
	u32 h = (u32)((page >> SEMA_PAGE_SHIFT) * 2654435761u) & mask;
	u32 probe;

	for (probe = 0; probe < SVC_IPIN_ALT_PROBE; probe++) {
		struct svc_ipin_alt *p = &svc_ipin_alt[(h + probe) & mask];

		if (!p->va_page)
			return -ENOENT;
		if (p->va_page == page) {
			*pa = p->pa_page | (va & (SEMA_PAGE_SIZE - 1));
			*ap = p->ap;
			return 0;
		}
	}
	return -ENOENT;
}

static void svc_ipin_alt_store(u64 va, u64 pa, int ap)
{
	u64 page = va & ~(u64)(SEMA_PAGE_SIZE - 1);
	u32 mask = SVC_IPIN_ALT_SLOTS - 1;
	u32 h = (u32)((page >> SEMA_PAGE_SHIFT) * 2654435761u) & mask;
	u32 probe;

	for (probe = 0; probe < SVC_IPIN_ALT_PROBE; probe++) {
		struct svc_ipin_alt *p = &svc_ipin_alt[(h + probe) & mask];

		if (!p->va_page || p->va_page == page) {
			p->va_page = page;
			p->pa_page = pa & ~(u64)(SEMA_PAGE_SIZE - 1);
			p->ap = ap;
			return;
		}
	}
	/* Cluster full: overwrite the primary slot (bounded conflict path). */
	svc_ipin_alt[h].va_page = page;
	svc_ipin_alt[h].pa_page = pa & ~(u64)(SEMA_PAGE_SIZE - 1);
	svc_ipin_alt[h].ap = ap;
}

static int svc_ipin_lookup(u64 va, u64 *pa, int *ap)
{
	return pin_lookup_tab(svc.ipin, SVC_IPIN_SLOTS, SVC_IPIN_PROBE, va, pa,
			      ap, false);
}

static void svc_ipin_store(u64 va, u64 pa, int ap)
{
	u64 old_pa = 0;
	int old_ap = 0;

	/*
	 * Remember the pair this store displaces: a conflicting injection
	 * for the same page (see the alt table above) must not silently
	 * erase a translation a client's release may already be using.
	 */
	if (!pin_lookup_tab(svc.ipin, SVC_IPIN_SLOTS, SVC_IPIN_PROBE, va,
			    &old_pa, &old_ap, false) &&
	    (old_pa & ~(u64)(SEMA_PAGE_SIZE - 1)) !=
	    (pa & ~(u64)(SEMA_PAGE_SIZE - 1)))
		svc_ipin_alt_store(va, old_pa, old_ap);
	pin_store_tab(svc.ipin, SVC_IPIN_SLOTS, SVC_IPIN_PROBE, &svc.ipin_n,
		      &svc.ipin_drop, va, pa, ap, 0);
	/*
	 * A fresh injection supersedes every older translation for this
	 * page: drop the verified pool cache entry so a subsequent pool
	 * release re-resolves through the pin we just stored instead of
	 * a cached page that may belong to the previous client.
	 */
	if (svc_pool_sem_va(va))
		svc_pool_pa_forget(va);
}

/* Any pinned translation: injected truth first, then self-discovered pins. */
static int svc_pin_lookup_any(u64 va, u64 *pa, int *ap)
{
	if (!svc_ipin_lookup(va, pa, ap))
		return 0;
	return svc_pin_lookup(va, pa, ap);
}

static void svc_add_map(u64 gpu_va, u64 pa);

/*
 * Targeted resolve: when a VA lookup misses in the discovered map, scan guest
 * RAM specifically for an rm_mem record containing this GPU VA. Only records
 * that are still live carry a valid header, so this finds the *current*
 * translation for a VA the content-scanned map lost.
 *
 * The scan is sliced and only one VA is scanned at a time: a full-RAM scan in
 * one call blocks the service thread for seconds and every GPFIFO pump and
 * release application queues behind it. A caller that hits while another VA
 * owns the scan gets a plain miss; its scan starts once the active one
 * finishes. VAs whose full scan found nothing are remembered and not rescanned
 * for SVC_TR_FAIL_HOLD.
 */
#define SVC_TR_SLICE	(512ULL << 20)	/* guest RAM covered per call */
#define SVC_TR_CHUNK	(64 * 1024)	/* one guest read */
#define SVC_TR_FAIL_MAX	16
#define SVC_TR_FAIL_HOLD	(60 * HZ)

static u64 tr_va;		/* page VA of the active scan, 0 = idle */
static u64 tr_cursor;		/* next GPA to read */
static unsigned long tr_start;	/* active scan start (staleness bound) */
static unsigned long tr_last;	/* last lookup of the active scan's VA */
static u64 tr_scans;
static struct {
	u64 va;
	unsigned long at;
} tr_failed[SVC_TR_FAIL_MAX];
static u32 tr_fail_next;

static bool svc_tr_recently_failed(u64 page_va)
{
	u32 i;

	for (i = 0; i < SVC_TR_FAIL_MAX; i++)
		if (tr_failed[i].va == page_va &&
		    time_before(jiffies, tr_failed[i].at + SVC_TR_FAIL_HOLD))
			return true;
	return false;
}

static void svc_tr_note_failure(u64 page_va)
{
	tr_failed[tr_fail_next].va = page_va;
	tr_failed[tr_fail_next].at = jiffies;
	tr_fail_next = (tr_fail_next + 1) % SVC_TR_FAIL_MAX;
}

/*
 * A successful resolve invalidates any earlier failure hold for the page:
 * the hold exists to stop rescanning a VA that was not resolvable, and a
 * fresh verified translation proves the guest has since mapped it. Without
 * this, a page resolved through a pin/cache after a failed scan stayed
 * blocked from the targeted scan for the rest of the 60 s window.
 */
static void svc_tr_clear_failure(u64 page_va)
{
	u32 i;

	for (i = 0; i < SVC_TR_FAIL_MAX; i++)
		if (tr_failed[i].va == page_va)
			tr_failed[i].va = 0;
}

static int svc_targeted_resolve(struct nv_vgpu_device *vgpu, u64 gpu_va,
				u64 *pa_out)
{
	u8 *buf;
	u64 gpa, end;
	u64 page_va = gpu_va & ~(u64)(SEMA_PAGE_SIZE - 1);
	u64 direct_base = svc.direct_base;

	if (!direct_base)
		return -ENOENT;
	if (svc_tr_recently_failed(page_va))
		return -ENOENT;

	if (tr_va && tr_va != page_va) {
		/*
		 * The scan slot is owned by another page. If that page is
		 * still being looked up (the pump retries its GPFIFO entry
		 * every pass) let it finish; if it has not been seen for a
		 * second, its entry was consumed or skipped and the slot
		 * would otherwise stay wedged for the full 30 s scan window,
		 * starving every live page behind it (observed: a skipped GR
		 * entry left CE memops pages unresolvable until the scan
		 * timed out).
		 */
		if (time_before(jiffies, tr_last + HZ))
			return -EAGAIN;	/* another VA owns the active scan */
		tr_va = 0;
	}
	if (!tr_va) {
		tr_va = page_va;
		tr_cursor = 0;
		tr_start = jiffies;
	}
	tr_last = jiffies;
	if (time_after(jiffies, tr_start + 30 * HZ)) {
		/* The guest stopped giving us its memory: abandon the scan. */
		svc_tr_note_failure(tr_va);
		tr_va = 0;
		return -ENOENT;
	}

	buf = kmalloc(SVC_TR_CHUNK, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	end = tr_cursor + SVC_TR_SLICE;
	if (end > SEMA_PA_MAX)
		end = SEMA_PA_MAX;

	for (gpa = tr_cursor; gpa < end; gpa += SVC_TR_CHUNK) {
		u64 chunk = min_t(u64, SVC_TR_CHUNK, end - gpa);
		u32 off;

		if (svc_read(vgpu, gpa, buf, chunk))
			continue;

		for (off = 48; off + 16 <= chunk; off += 8) {
			u64 cpu_va, found_gpu_va, pa;
			u32 type;
			u64 mapped_on;

			memcpy(&cpu_va, buf + off, 8);
			memcpy(&found_gpu_va, buf + off + 8, 8);
			if (cpu_va < KVA_LO || cpu_va >= KVA_HI)
				continue;
			if (found_gpu_va != page_va)
				continue;
			/* Validate the rm_mem header. */
			memcpy(&type, buf + off - 48, 4);
			memcpy(&mapped_on, buf + off - 40, 8);
			if ((type != 0 && type != 1) ||
			    (mapped_on & 0x3) != 0x3)
				continue;
			if (cpu_va < direct_base)
				continue;
			pa = cpu_va - direct_base;
			if (pa >= SEMA_PA_MAX || (pa & 0xfff))
				continue;

			*pa_out = pa | (gpu_va & (SEMA_PAGE_SIZE - 1));
			svc_pin_store(page_va, pa, SVC_APERTURE_SYS);
			svc_lat_store(page_va, pa, SVC_APERTURE_SYS);
			svc_tr_clear_failure(page_va);
			tr_va = 0;
			tr_scans++;
			pr_info("sema-svc: targeted resolve va=0x%llx -> pa=0x%llx (gpa=0x%llx off=%u, scan #%llu)\n",
				page_va, pa, gpa, off, tr_scans);
			kfree(buf);
			return 0;
		}
	}

	tr_cursor = end;
	kfree(buf);
	if (tr_cursor >= SEMA_PA_MAX) {
		pr_info("sema-svc: targeted resolve va=0x%llx: full RAM scan found nothing (scan #%llu)\n",
			page_va, tr_scans);
		svc_tr_note_failure(page_va);
		tr_va = 0;
		return -ENOENT;
	}
	/* Not found yet; the caller treats it as a miss and the next call
	 * continues the scan from tr_cursor. */
	return -EAGAIN;
}

/*
 * True while a full-RAM targeted scan for this VA's page owns the scan slot
 * (and has not aged out). The pump uses it to hold an entry whose translation
 * may land within the scan instead of consuming it as stale.
 */
static bool svc_resolve_in_progress(u64 va)
{
	u64 page = va & ~(u64)(SEMA_PAGE_SIZE - 1);

	if (!tr_va || tr_va != page)
		return false;
	if (time_after(jiffies, tr_start + 30 * HZ))
		return false;
	return true;
}

/*
 * Translate a GPU VA using trusted sources only: a pinned translation, the
 * learned cache, the discovered map, the directories the driver published and
 * the self-discovered directory. The final vidmem window convention is
 * deliberately NOT part of this path: it answers with a vidmem offset for any
 * VA above the window base, including sysmem-backed VAs, so callers that must
 * not act on a guess (push execution) use this variant.
 */
static int svc_lookup_trusted(struct nv_vgpu_device *vgpu, u64 va, u64 *addr,
			      int *ap)
{
	u64 pa = 0;

	if (!svc_pin_lookup_any(va, addr, ap)) {
		return 0;
	}
	if (!svc_lat_lookup(va, addr, ap))
		return 0;
	if (!svc_map_lookup(va, &pa)) {
		*addr = pa;
		*ap = SVC_APERTURE_SYS;
		svc_lat_store(va, pa, SVC_APERTURE_SYS);
		return 0;
	}
	if (!svc_walk_vaspaces(vgpu, va & ~0xfffULL, addr, ap)) {
		*addr += va & 0xfff;
		svc_lat_store(va, *addr, *ap);
		return 0;
	}
	if (!svc_walk_discovered(vgpu, va & ~0xfffULL, addr, ap)) {
		*addr += va & 0xfff;
		svc_lat_store(va, *addr, *ap);
		return 0;
	}
	if (!svc_pd_found) {
		/*
		 * Retryable discovery: on a boot where the directory is found
		 * only after the client's page tables appear, a later call
		 * with fresh verified pairs re-runs the scan. svc_pd_discover
		 * self-gates (evidence, attempt cap), so this is cheap when
		 * nothing changed.
		 */
		svc_pd_discover(vgpu);
		if (!svc_walk_discovered(vgpu, va & ~0xfffULL, addr, ap)) {
			*addr += va & 0xfff;
			svc_lat_store(va, *addr, *ap);
			return 0;
		}
	}
	/* Targeted resolve: scan RAM for the specific rm_mem record with this VA. */
	if (!svc_targeted_resolve(vgpu, va, &pa)) {
		*addr = pa;
		*ap = SVC_APERTURE_SYS;
		svc_lat_store(va, pa, SVC_APERTURE_SYS);
		return 0;
	}
	return -ENOENT;
}

/*
 * Translate a GPU VA: the trusted sources, then the vidmem window convention
 * (a structural guess that is correct for the driver's vidmem window).
 */
static int svc_lookup(struct nv_vgpu_device *vgpu, u64 va, u64 *addr, int *ap)
{
	if (!svc_lookup_trusted(vgpu, va, addr, ap))
		return 0;
	if (va >= SVC_VIDMEM_VA_BASE &&
	    va - SVC_VIDMEM_VA_BASE + 4 <= svc_fb_shadow_size(vgpu)) {
		*addr = va - SVC_VIDMEM_VA_BASE;
		*ap = SVC_APERTURE_FB;
		svc_lat_store(va, *addr, *ap);
		return 0;
	}
	return -ENOENT;
}

/*
 * Resolve a VA for the bridge/IO helpers: try the CE operand path first (the
 * bridge's operands are the same kind of client device pointers the copy data
 * path resolves, including the incremental targeted scan and its pending
 * semantics), then the general lookup with its vidmem window convention.
 */
static int svc_io_resolve(struct nv_vgpu_device *vgpu, u64 va, u64 *addr,
			  int *ap)
{
	u64 pa = 0;
	u32 aper = 0;

	if (!svc_op_translate(vgpu, va, &pa, &aper)) {
		*addr = pa;
		/* CE_APERTURE_VID is 0 (defined with the CE section below). */
		*ap = (aper == 0) ? SVC_APERTURE_FB : SVC_APERTURE_SYS;
		return 0;
	}
	return svc_lookup(vgpu, va, addr, ap);
}

static int svc_resolve_va(struct nv_vgpu_device *vgpu, u64 va, u64 *addr,
			  u32 *aperture)
{
	int ap = SVC_APERTURE_SYS;

	/*
	 * Semaphore I/O must never go through the vidmem window convention.
	 * The convention turns any VA above the window base into a vidmem
	 * offset, and the client's GPU semaphores are sysmem objects mapped
	 * into its address space at those same VAs: the write would land in
	 * the vidmem shadow instead of the page the client polls, silently
	 * losing the release. Trusted translations only; an unresolved
	 * semaphore is counted as a miss so the gap stays visible.
	 */
	if (svc_lookup_trusted(vgpu, va, addr, &ap))
		return -ENOENT;
	/*
	 * Pin the resolved page: the discovered map is rebuilt wholesale on a
	 * rolling cadence and its yield swings with guest activity, which can
	 * drop a live semaphore entry (observed: probe NO ENTRY for the pool
	 * page after a rebuild). Pins survive rebuilds, so a page that was
	 * resolvable stays resolvable for the boot.
	 */
	svc_pin_store(va, *addr, ap);
	/*
	 * Raw aperture code, matching svc_lookup_trusted/svc_pool_pa_resolve:
	 * a boolean 0/1 encoding here invited truthiness conversions
	 * downstream that mapped SYS (1) to FB.
	 */
	*aperture = svc_ap_of(ap);
	return 0;
}

/*
 * CE channel-pool semaphores: the completion words UVM allocates for the CE
 * channels (observed at 0x121000000 + 4*ce_index inside the CE window
 * 0x120000000..0x121400000). They are sysmem objects the client polls
 * directly, and the learned cache / content-scanned VA map can hold a
 * stale/wrong PA for them: a release written through such a translation
 * lands in a page the client never reads (observed: the pool semaphore
 * stayed at 1 while the guest spun in
 * uvm_page_table_range_vec_init -> uvm_tracker_wait). Pool releases resolve
 * pin -> verified cache -> targeted rm_mem record, never the learned
 * sources first; the GR/CE completion counters (0x2040xxxxx) are outside
 * this range and keep their exact-slot eager logic untouched.
 */
#define SVC_POOL_SEM_VA_LO	0x121000000ULL
#define SVC_POOL_SEM_VA_HI	0x122000000ULL

static inline bool svc_pool_sem_va(u64 va)
{
	return va >= SVC_POOL_SEM_VA_LO && va < SVC_POOL_SEM_VA_HI;
}

static inline bool svc_pool_hold_active(void)
{
	return svc.last_chan_reg &&
	       time_before(jiffies, svc.last_chan_reg + 5 * HZ);
}

/*
 * m165 (D-F2a): the blanket pool hold exists to stop a release decoded
 * before the guest's own injection lands from being applied through a
 * stale translation. Once a host-verified injected pin for THIS VA is
 * present, that premise is gone: the pin source is the resolver's first
 * choice (read-back proven) and the ipin table is wiped at session flush,
 * so it is this session's ground truth. r156 measured every pool release
 * waiting the full registration+5.00 s with the pin ready all along.
 */
static bool svc_pool_hold_active_va(u64 va)
{
	u64 ipa = 0;
	int iap = 0;

	if (!svc_pool_hold_active())
		return false;
	if (!gsp_sema_pool_hold_fresh)
		return true;
	if (svc_ipin_lookup(va, &ipa, &iap) == 0)
		return false;
	return true;
}

/*
 * Verified pool-semaphore translations, keyed by page VA. An entry is only
 * created from an injected pin or from a targeted rm_mem resolve whose page
 * was read back successfully; the learned cache and the discovered map are
 * never cached here. Plain per-page state on the service thread, mirroring
 * counter_pa / svc_cnt_der lifetime; a failed write or an unreadable cached
 * page forgets the entry so the next pass re-resolves from the live record.
 */
#define SVC_POOL_PA_MAX		64
#define SVC_POOL_PA_LOG_MAX	32
#define SVC_POOL_PA_HIT_LOG_MAX	32
#define SVC_POOL_WR_LOG_MAX	64

struct svc_pool_pa {
	u64	va_page;
	u64	pa_page;
	int	ap;
};

static struct svc_pool_pa svc_pool_pa[SVC_POOL_PA_MAX];
static u32 svc_pool_pa_n;
static u32 svc_pool_pa_next;
static u64 svc_pool_pa_logged[SVC_POOL_PA_LOG_MAX];
static u32 svc_pool_pa_logged_n;
/*
 * fail4: the completion-hint window was 10 s. It outlived short-lived
 * clients: after a client freed its RM events the window kept re-posting
 * hint events every 0.5 s, and a post already queued in the status ring
 * could be read after the guest's own free processing - the guest ISR
 * then ran a freed RC callback and the guest panicked in interrupt
 * (rm_run_rc_callback+0x0). 1.5 s still covers a waiter that arrives
 * after the edge while shrinking the post-free exposure ~7x.
 */
#define SVC_POST_HINT_MS 1500
static u64 svc_pool_pa_miss_log;
static u32 svc_pool_pa_hit_log;
static u32 svc_pool_wr_log;
static u32 svc_pool_ident_rej_dbg;

/* First-use-per-page proof line; bounded for the boot. */
static void svc_pool_pa_note(u32 h, u64 va, u64 pa, const char *src)
{
	u64 page = va & ~(u64)(SEMA_PAGE_SIZE - 1);
	u32 i;

	for (i = 0; i < svc_pool_pa_logged_n; i++)
		if (svc_pool_pa_logged[i] == page)
			return;
	if (svc_pool_pa_logged_n >= SVC_POOL_PA_LOG_MAX)
		return;
	svc_pool_pa_logged[svc_pool_pa_logged_n++] = page;
	pr_info("vgsp-sema: pool-pa ch=0x%x va=0x%llx pa=0x%llx src=%s\n",
		h, va, pa, src);
}

static void svc_pool_pa_miss_note(u64 va)
{
	if (svc_pool_pa_miss_log >= 16)
		return;
	svc_pool_pa_miss_log++;
	pr_info("vgsp-sema: sem-pa-miss va=0x%llx (using fallback)\n", va);
}

/*
 * Bounded per-write proof line: the first 64 pool writes always print, later
 * ones are rate-limited. Every release apply funnels through svc_sem_write
 * (direct release, deferred pending apply with h=0, and hold-expired apply),
 * so this covers all three with the handle of the originating call site.
 */
static void svc_pool_wr_note(u32 h, u64 va, u64 pa, const char *src,
			     u32 cur, u32 val, const char *res)
{
	if (svc_pool_wr_log < SVC_POOL_WR_LOG_MAX) {
		svc_pool_wr_log++;
		pr_info("vgsp-sema: pool-wr ch=0x%x va=0x%llx pa=0x%llx src=%s cur=%u -> val=%u %s\n",
			h, va, pa, src, cur, val, res);
	} else {
		pr_info_ratelimited("vgsp-sema: pool-wr ch=0x%x va=0x%llx pa=0x%llx src=%s cur=%u -> val=%u %s\n",
			h, va, pa, src, cur, val, res);
	}
}

/* r372: landing-table entries repaired from a fresh pin (stale-ledger class). */
static u64 svc_ledger_pin_repairs;
/* r372: pool alt fan-outs skipped because the primary pin moved on. */
static u64 svc_pool_alt_skipped;
/* r372: bounded page-note resolution diagnostics (va/pa/ap/branch). */
static u32 svc_gr_pagenote_log;
static u32 svc_fbhpa_log;

/*
 * Fan a pool release out to the last displaced translation of the same page
 * (see svc_ipin_alt): the primary target may be the stale one when two host
 * tools disagreed, and the client polls whichever page its own mapping
 * names. Forward-only and read-back proven like every other write, but
 * best-effort: a failure here never fails the release, the primary write
 * already succeeded. Only for sequential clients (the current contract);
 * with concurrent clients on the same VA the fan-out would need a session
 * key, which the single-session flush model deliberately does not have yet.
 */
static void svc_pool_alt_apply(struct nv_vgpu_device *vgpu, u32 h, u64 va,
			       u32 val)
{
	u64 pa = 0;
	u64 page = va & ~(u64)(SEMA_PAGE_SIZE - 1);
	u32 cur = 0;
	u32 back = 0;
	int ap;

	if (svc_ipin_alt_lookup(va, &pa, &ap))
		return;
	if ((pa & ~(u64)(SEMA_PAGE_SIZE - 1)) == page)
		return;	/* never write an identity translation */
	/*
	 * r372 (stale-ledger corruption class): fan out ONLY while the
	 * current primary pin for this VA still names the displaced page.
	 * Once a newer pin has displaced it, the old page belongs to a
	 * buffer the guest has freed - writing it lands on whatever the
	 * guest kernel reused the page for. A missing current pin is
	 * equally unprovable: skip. The primary release write already
	 * succeeded either way, so this is a lost best-effort, not a
	 * failure.
	 */
	{
		u64 cpa = 0;
		int cap = SVC_APERTURE_SYS;

		if (svc_ipin_lookup(va, &cpa, &cap) ||
		    ((cpa & ~(u64)(SEMA_PAGE_SIZE - 1)) !=
		     (pa & ~(u64)(SEMA_PAGE_SIZE - 1)))) {
			svc_pool_alt_skipped++;
			return;
		}
	}
	if (svc_read_ap(vgpu, pa, svc_ap_of(ap), &cur, sizeof(cur)))
		return;
	if (cur >= val)
		return;
	if (svc_write_ap(vgpu, pa, svc_ap_of(ap), &val, sizeof(val)))
		return;
	if (svc_read_ap(vgpu, pa, svc_ap_of(ap), &back, sizeof(back)))
		return;
	if (back != val)
		return;
	svc.pool_alt_applied++;
	svc_pool_wr_note(h, va, pa, "ipin-alt", cur, val, "ok");
}

/*
 * Identity translations for pool semaphore VAs are never legitimate: the
 * pool is a client GPU-VA range whose backing pages live at distinct guest
 * PAs. A degenerate source (stale/misparsed rm_mem record, walk over a
 * recycled directory, heuristic map entry) can yield PA == VA; the
 * read-back proof does NOT catch it because the SYS aperture happily
 * reads/writes at that address, and once cached it poisons every pool
 * release: the completion write lands where the guest never polls, the
 * client's first tracker wait never wakes, and the guest wedges
 * (WEDGE-COMPARE-r7-vs-r10.md: wedges wrote pa=0x121000000 src=trusted,
 * greens pa=<guest RAM> src=pin). Never accept or cache one.
 */
static inline bool svc_pool_pa_identity(u64 va, u64 pa)
{
	return (pa & ~(u64)(SEMA_PAGE_SIZE - 1)) ==
	       (va & ~(u64)(SEMA_PAGE_SIZE - 1));
}

static void svc_pool_boot_store(u64 va, u64 pa, int ap);	/* m168 */
static bool svc_dst_guard_hold(u64 va);			/* m169b */
static bool svc_dst_guard_should_hold(u64 va);		/* r609 */
static void svc_dst_guard_age(void);			/* r609 */
static void svc_dst_guard_reset(void);			/* r609 */
static bool svc_dst_guard_pending(u64 va);		/* r231 */
static u32 svc_read_order_log;				/* r231 budget */
static u32 svc_atrace_log;				/* r234 A-TRACE budget */

static int svc_pool_pa_lookup(u64 va, u64 *pa, int *ap)
{
	u64 page = va & ~(u64)(SEMA_PAGE_SIZE - 1);
	u32 i;

	for (i = 0; i < svc_pool_pa_n; i++) {
		if (svc_pool_pa[i].va_page == page) {
			/* A poisoned (identity) entry must not serve. */
			if (svc_pool_pa_identity(page,
						svc_pool_pa[i].pa_page)) {
				svc_pool_pa[i].va_page = ~0ULL;
				return -ENOENT;
			}
			*pa = svc_pool_pa[i].pa_page |
			      (va & (SEMA_PAGE_SIZE - 1));
			*ap = svc_pool_pa[i].ap;
			return 0;
		}
	}
	return -ENOENT;
}

static void svc_pool_pa_store(u64 va, u64 pa, int ap)
{
	u64 page = va & ~(u64)(SEMA_PAGE_SIZE - 1);
	u32 i;

	/* Never cache an identity translation (see svc_pool_pa_identity). */
	if (svc_pool_pa_identity(page, pa))
		return;
	/* m168: every proven resolution also feeds the boot-scoped cache. */
	svc_pool_boot_store(va, pa, ap);
	for (i = 0; i < svc_pool_pa_n; i++) {
		if (svc_pool_pa[i].va_page == page) {
			svc_pool_pa[i].pa_page =
				pa & ~(u64)(SEMA_PAGE_SIZE - 1);
			svc_pool_pa[i].ap = ap;
			return;
		}
	}
	if (svc_pool_pa_n < SVC_POOL_PA_MAX) {
		i = svc_pool_pa_n++;
	} else {
		i = svc_pool_pa_next++ % SVC_POOL_PA_MAX;
	}
	svc_pool_pa[i].va_page = page;
	svc_pool_pa[i].pa_page = pa & ~(u64)(SEMA_PAGE_SIZE - 1);
	svc_pool_pa[i].ap = ap;
}

static void svc_pool_pa_forget(u64 va)
{
	u64 page = va & ~(u64)(SEMA_PAGE_SIZE - 1);
	u32 i;

	for (i = 0; i < svc_pool_pa_n; i++)
		if (svc_pool_pa[i].va_page == page)
			svc_pool_pa[i].va_page = 0;
}

/*
 * m168 (D-F2c): boot-scoped verified pool-page cache. Within one guest boot
 * the UVM semaphore pool (gpu->semaphore_pool, a 4 KB sysmem rm_mem at
 * 0x121000000 whose 1024 words are the per-channel tracker slots) belongs
 * to the shared GPU object; clients of the same boot reuse the pages while
 * their per-process vaspaces come and go. The session flush wipes
 * svc_pool_pa deliberately (a VA may name a new allocation for the next
 * client), but wiping the POOL page forces every new client through the
 * slow resolver: r170's clients 4-6 starved 2+ minutes on
 * "pending release starved ... pool/waiter page" while the scanner learned
 * the live tracker sems. This cache survives the flush; it is filled ONLY
 * from read-back-proven resolutions (pin/cache/walk/vaspaces/targeted) and
 * every use re-proves the exact offset readable, so a page that moved
 * fails the proof and is dropped. A fresh injected pin always overwrites
 * it (pins are the resolver's first source and run before this cache).
 */
struct svc_pool_boot_pa {
	u64	va_page;
	u64	pa_page;
	int	ap;
	/*
	 * r539: secondary candidate. The pool VA can be answered by two
	 * read-back-proven sources that disagree (the injected pin - the
	 * guest kernel's own tracker->page->rm_mem chain - and the host
	 * GMMU walk of the client's page tables). Either can be the page
	 * the client actually polls: the r536 fix preferred the walk and
	 * the r538 init-stall boot showed the pin and the walk flapping
	 * every resolve while a client sat in uvm channel_pool_add ->
	 * uvm_push_end_and_wait. A release written only to the losing page
	 * strands the tracker. Keep BOTH pages and fan every pool release
	 * out to the secondary as well: the word is a forward-only
	 * monotonic counter, so a duplicate write is absorbed. The
	 * secondary is dropped when it stops being readable and ages out
	 * after SVC_POOL_DUAL_TTL_MS of not being re-proven by any source
	 * (a page the guest has since freed must not be written).
	 */
	u64	pa2_page;
	int	ap2;
	unsigned long seen;	/* last proof time of the primary */
	unsigned long seen2;	/* last proof time of the secondary */
};

static struct svc_pool_boot_pa svc_pool_boot[SVC_POOL_PA_MAX];
static u32 svc_pool_boot_n;
static u32 svc_pool_boot_next;
static u32 svc_pool_boot_conflicts;
static u32 svc_pool_boot_hits;
/* r539: fresh-secondary window; the flapping sources (the watcher's ~2 s
 * pool re-inject, the per-resolve walk) re-prove both candidates well inside
 * this, while a page the guest has since freed and reused stops being
 * re-proven and ages out before any write can land on it (the r372
 * stale-page corruption rule). */
#define SVC_POOL_DUAL_TTL_MS	10000u

static int svc_pool_boot_lookup(u64 va, u64 *pa, int *ap)
{
	u64 page = va & ~(u64)(SEMA_PAGE_SIZE - 1);
	u32 i;

	for (i = 0; i < svc_pool_boot_n; i++) {
		if (svc_pool_boot[i].va_page == page) {
			if (svc_pool_pa_identity(page,
						 svc_pool_boot[i].pa_page))
				return -ENOENT;
			*pa = svc_pool_boot[i].pa_page |
			      (va & (SEMA_PAGE_SIZE - 1));
			*ap = svc_pool_boot[i].ap;
			return 0;
		}
	}
	return -ENOENT;
}

static void svc_pool_boot_store(u64 va, u64 pa, int ap)
{
	u64 page = va & ~(u64)(SEMA_PAGE_SIZE - 1);
	u64 pa_page = pa & ~(u64)(SEMA_PAGE_SIZE - 1);
	u32 i;

	if (svc_pool_pa_identity(page, pa))
		return;
	for (i = 0; i < svc_pool_boot_n; i++) {
		if (svc_pool_boot[i].va_page == page) {
			if (svc_pool_boot[i].pa_page == pa_page) {
				svc_pool_boot[i].ap = ap;
				svc_pool_boot[i].seen = jiffies;
				return;
			}
			if (svc_pool_boot[i].pa2_page == pa_page) {
				/* The previously-secondary page is the
				 * freshest proof: promote it, demote the
				 * old primary. No conflict line: both
				 * candidates stay live and both receive
				 * the fan-out. */
				u64 op = svc_pool_boot[i].pa_page;
				int oap = svc_pool_boot[i].ap;
				unsigned long oseen = svc_pool_boot[i].seen;

				svc_pool_boot[i].pa_page = pa_page;
				svc_pool_boot[i].ap = ap;
				svc_pool_boot[i].seen = jiffies;
				svc_pool_boot[i].pa2_page = op;
				svc_pool_boot[i].ap2 = oap;
				svc_pool_boot[i].seen2 = oseen;
				return;
			}
			/*
			 * r539: a second, DIFFERENT page. Keep the old
			 * primary as the secondary candidate instead of
			 * discarding it - the r538 init-stall boot had the
			 * pin and the walk flapping forever, and the client
			 * polls whichever page its own mapping names.
			 */
			svc_pool_boot_conflicts++;
			pr_info_ratelimited("sema-svc: pool-boot second candidate va=0x%llx primary=0x%llx -> 0x%llx (old primary kept as secondary)\n",
				page, svc_pool_boot[i].pa_page, pa_page);
			svc_pool_boot[i].pa2_page = svc_pool_boot[i].pa_page;
			svc_pool_boot[i].ap2 = svc_pool_boot[i].ap;
			svc_pool_boot[i].seen2 = svc_pool_boot[i].seen;
			svc_pool_boot[i].pa_page = pa_page;
			svc_pool_boot[i].ap = ap;
			svc_pool_boot[i].seen = jiffies;
			return;
		}
	}
	if (svc_pool_boot_n < SVC_POOL_PA_MAX) {
		i = svc_pool_boot_n++;
	} else {
		i = svc_pool_boot_next++ % SVC_POOL_PA_MAX;
	}
	svc_pool_boot[i].va_page = page;
	svc_pool_boot[i].pa_page = pa_page;
	svc_pool_boot[i].ap = ap;
	svc_pool_boot[i].pa2_page = 0;
	svc_pool_boot[i].ap2 = 0;
	svc_pool_boot[i].seen = jiffies;
	svc_pool_boot[i].seen2 = 0;
}

/*
 * r539: fan one applied pool release out to the secondary candidate page
 * (see struct svc_pool_boot_pa). Forward-only and read-back proven, exactly
 * like the primary write; a failure is counted, never propagated - the
 * primary write already landed. A secondary that stopped being readable is
 * dropped; one that was not re-proven by any source for
 * SVC_POOL_DUAL_TTL_MS is left alone (the guest may have reused the page).
 */
static void svc_pool_boot_fanout(struct nv_vgpu_device *vgpu, u32 h, u64 va,
				 u32 val)
{
	u64 page = va & ~(u64)(SEMA_PAGE_SIZE - 1);
	u64 pa = 0;
	int ap = SVC_APERTURE_SYS;
	u32 cur = 0;
	u32 back = 0;
	u32 i;

	for (i = 0; i < svc_pool_boot_n; i++)
		if (svc_pool_boot[i].va_page == page)
			break;
	if (i == svc_pool_boot_n || !svc_pool_boot[i].pa2_page)
		return;
	if (!svc_pool_boot[i].seen2 ||
	    time_after(jiffies, svc_pool_boot[i].seen2 +
		       msecs_to_jiffies(SVC_POOL_DUAL_TTL_MS)))
		return;
	pa = svc_pool_boot[i].pa2_page | (va & (SEMA_PAGE_SIZE - 1));
	ap = svc_pool_boot[i].ap2;
	if (svc_pool_pa_identity(va, pa))
		return;
	if (svc_read_ap(vgpu, pa, svc_ap_of(ap), &cur, sizeof(cur))) {
		/* The page is gone: drop the stale secondary. */
		svc_pool_boot[i].pa2_page = 0;
		return;
	}
	if (cur >= val)
		return;	/* forward-only: nothing to add */
	if (svc_write_ap(vgpu, pa, svc_ap_of(ap), &val, sizeof(val)))
		return;
	if (svc_read_ap(vgpu, pa, svc_ap_of(ap), &back, sizeof(back)))
		return;
	if (back != val)
		return;
	svc.pool_dual_applied++;
	if (svc.pool_dual_log < 128) {
		svc.pool_dual_log++;
		pr_info("vgsp-sema: pool-fanout ch=0x%x va=0x%llx pa2=0x%llx cur=%u -> val=%u (secondary candidate received the release)\n",
			h, va, pa, cur, val);
	}
}

static void svc_pool_boot_forget(u64 va)
{
	u64 page = va & ~(u64)(SEMA_PAGE_SIZE - 1);
	u32 i;

	for (i = 0; i < svc_pool_boot_n; i++)
		if (svc_pool_boot[i].va_page == page)
			svc_pool_boot[i].va_page = 0;
}

/*
 * Resolve one pool-semaphore target the way the successful deferred apply did:
 * injected pin (host-verified ground truth), the verified cache, then the
 * targeted rm_mem record scan, whose result is read back before it is cached.
 * The learned cache, the discovered map and the page-directory walks are
 * deliberately skipped: each can answer with a stale page for a pool
 * semaphore, and a write there is silently lost. Returns -ENOENT when no
 * source applies; the caller then uses the historical order. The cache is
 * keyed by VA page only and shared by every caller: the handle is logging
 * only, never part of the key. `src`, when non-NULL, names the source that
 * answered (for the write proof line).
 */
static int svc_pool_pa_resolve(struct nv_vgpu_device *vgpu, u32 h, u64 va,
			       u64 *addr, int *ap, const char **src)
{
	u64 page = va & ~(u64)(SEMA_PAGE_SIZE - 1);
	u64 pa = 0;
	int a = SVC_APERTURE_SYS;
	u32 probe = 0;
	u64 wpa = 0;
	int wap = SVC_APERTURE_SYS;

	if (!svc_ipin_lookup(va, &pa, &a)) {
		/*
		 * An injected pair is client-session evidence and normally
		 * exact, but a stale injection (the guest reallocated or moved
		 * the pool) resolves to an address that is not readable at
		 * all; keeping it first then poisoned every pool release
		 * (observed: deliveries stop, the tracker watermark freezes,
		 * and the guest never writes the next pushes' content). Prove
		 * the injected page is readable before trusting it; a failed
		 * proof falls through to the read-back-validated cache, the
		 * structural walk and the targeted rm_mem record.
		 *
		 * r536: the read-back proof does NOT catch a moved pool whose
		 * OLD page is still readable - the write then lands on the old
		 * page while the client polls the new one and the tracker
		 * starves (observed: "pending release starved va=0x12100000x
		 * tries=64" for ~45 s after the pool moved, with the stale pin
		 * pa=0x120b30000 still readable; the fresh pin pa=0x130e9d000
		 * arrived 45 s later). The client's OWN page tables are the
		 * GPU/UVM ground truth for where the tracker reads, so when a
		 * structural walk resolves a DIFFERENT page than the pin, the
		 * walk wins (both are read-back proven at the exact offset).
		 */
		u32 probe = 0;

		if (!svc_read_ap(vgpu, pa, svc_ap_of(a), &probe,
				 sizeof(probe))) {
			u64 wpa = 0;
			int wap = SVC_APERTURE_SYS;
			bool walk_hit = false;

			if (!svc_walk_discovered(vgpu, page, &wpa, &wap) ||
			    !svc_walk_vaspaces(vgpu, page, &wpa, &wap))
				walk_hit = true;
			if (walk_hit &&
			    (wpa & ~(u64)(SEMA_PAGE_SIZE - 1)) !=
				    (pa & ~(u64)(SEMA_PAGE_SIZE - 1)) &&
			    !svc_pool_pa_identity(va, wpa)) {
				u32 wprobe = 0;
				u64 exact = (wpa & ~(u64)(SEMA_PAGE_SIZE - 1)) |
					    (va & (SEMA_PAGE_SIZE - 1));

				if (!svc_read_ap(vgpu, exact, svc_ap_of(wap),
						 &wprobe, sizeof(wprobe))) {
					/*
					 * r539: record the PIN as the
					 * secondary candidate before the walk
					 * page becomes the primary. The walk
					 * is not infallible (the r538 boot:
					 * pin and walk flapped on every
					 * resolve and the client polled the
					 * pin's page); keeping both means the
					 * release fan-out reaches whichever
					 * page the client actually polls.
					 */
					svc_pool_boot_store(va, pa, a);
					svc_pool_pa_store(va, exact, wap);
					svc_tr_clear_failure(page);
					if (src)
						*src = "walk-over-pin";
					svc_pool_pa_note(h, va, exact,
							 "walk-over-pin");
					*addr = exact;
					*ap = wap;
					return 0;
				}
			}
			svc_tr_clear_failure(page);
			if (src)
				*src = "pin";
			svc_pool_pa_note(h, va, pa, "pin");
			svc_pool_boot_store(va, pa, a);
			*addr = pa;
			*ap = a;
			return 0;
		}
	}
	/*
	 * m168: boot-scoped page, survives the session flush. Every use
	 * re-proves the exact offset readable: a page that moved fails the
	 * proof and is dropped (the fresh pin path above always wins when a
	 * pin exists).
	 */
	if (!svc_pool_boot_lookup(va, &pa, &a)) {
		u32 bprobe = 0;

		/*
		 * r580: the boot cache survives session flushes, but a pool
		 * page MOVES between sessions (the client's new allocation)
		 * while the old page often stays readable - the read-back
		 * proof cannot tell. The client's own page tables are the
		 * ground truth for where ITS tracker reads, so try the
		 * structural walk BEFORE trusting the cache: a differing,
		 * read-proven walk page wins and the cached page stays as the
		 * fan-out's secondary candidate. Live evidence (r579 boot):
		 * releases were written to the stale cache pa=0x11e6d9000
		 * while the current page was 0x134730000 (the pin) and the
		 * client's tracker starved; the pool-wr line said
		 * src=bootcache.
		 */
		{
			u64 wpa2 = 0;
			int wap2 = SVC_APERTURE_SYS;
			bool walk_hit = false;

			if (!svc_walk_discovered(vgpu, page, &wpa2, &wap2) ||
			    !svc_walk_vaspaces(vgpu, page, &wpa2, &wap2))
				walk_hit = true;
			if (walk_hit &&
			    (wpa2 & ~(u64)(SEMA_PAGE_SIZE - 1)) !=
				    (pa & ~(u64)(SEMA_PAGE_SIZE - 1)) &&
			    !svc_pool_pa_identity(va, wpa2)) {
				u64 exact = (wpa2 & ~(u64)(SEMA_PAGE_SIZE - 1)) |
					    (va & (SEMA_PAGE_SIZE - 1));

				if (!svc_read_ap(vgpu, exact, svc_ap_of(wap2),
						 &bprobe, sizeof(bprobe))) {
					svc_pool_boot_store(va, pa, a);
					svc_pool_pa_store(va, exact, wap2);
					svc_tr_clear_failure(page);
					if (src)
						*src = "walk-over-boot";
					svc_pool_pa_note(h, va, exact,
							 "walk-over-boot");
					*addr = exact;
					*ap = wap2;
					return 0;
				}
			}
		}

		if (!svc_read_ap(vgpu, pa, svc_ap_of(a), &bprobe,
				 sizeof(bprobe))) {
			svc_tr_clear_failure(page);
			svc_pool_boot_hits++;
			if (src)
				*src = "bootcache";
			*addr = pa;
			*ap = a;
			return 0;
		}
		pr_info("sema-svc: pool-boot stale va=0x%llx pa=0x%llx (read-back failed; dropping)\n",
			va, pa);
		svc_pool_boot_forget(va);
	}
	if (!svc_pool_pa_lookup(va, &pa, &a)) {
		svc_tr_clear_failure(page);
		if (svc_pool_pa_hit_log < SVC_POOL_PA_HIT_LOG_MAX) {
			svc_pool_pa_hit_log++;
			pr_info("vgsp-sema: pool-pa hit ch=0x%x va=0x%llx pa=0x%llx\n",
				h, va, pa);
		}
		if (src)
			*src = "cache";
		*addr = pa;
		*ap = a;
		return 0;
	}
	/*
	 * Structural ground truth before the content scan: the client's own
	 * page tables (the self-discovered directory; the driver-published
	 * directories are tried by svc_lookup_trusted). A walk result is
	 * deterministic and cannot pick a stale rm_mem duplicate. It is only
	 * accepted when the exact release offset is readable through it, the
	 * same read-back proof every other source must pass. On every boot
	 * where the directory does not contain this VA the walk misses and
	 * the sequence falls through unchanged.
	 */
	if (!svc_walk_discovered(vgpu, page, &wpa, &wap) &&
	    wap == SVC_APERTURE_SYS) {
		u64 exact = (wpa & ~(u64)(SEMA_PAGE_SIZE - 1)) |
			    (va & (SEMA_PAGE_SIZE - 1));

		if (!svc_pool_pa_identity(va, exact) &&
		    !svc_read_ap(vgpu, exact, SVC_APERTURE_SYS, &probe,
				 sizeof(probe))) {
			svc_pool_pa_store(va, exact, SVC_APERTURE_SYS);
			svc_tr_clear_failure(page);
			if (src)
				*src = "walk";
			svc_pool_pa_note(h, va, exact, "walk");
			*addr = exact;
			*ap = SVC_APERTURE_SYS;
			return 0;
		}
	}
	/*
	 * Kernel-native driver-published ground truth: walk the VAS page
	 * directories the guest's driver publishes to us via
	 * svc_walk_vaspaces - the same walker svc_lookup_trusted has always
	 * used for ring/VA translations, but deliberately absent from this
	 * pool resolver until now.
	 *
	 * The pool resolver could previously translate only from
	 * watcher-injected pins, the read-back cache, the self-discovered
	 * directory and a targeted rm_mem scan. On boots where the userspace
	 * watcher races (its kprobes arm after the client's first CE push,
	 * the scanner misses the injection window, ...) and the
	 * self-discovered directory has not learned the pool's page tables
	 * yet, every one of those sources can miss. The completion release
	 * for the client's last CE push then sits in svc_pending[] forever:
	 * svc_apply_pending() logs "not translatable yet: keep" every pass,
	 * the guest's uvm_tracker_wait_for_entry never wakes, the client
	 * never creates its GR channels, and the CUDA context setup spins at
	 * DEVICE with an empty GR ring. That is the stalled-boot signature
	 * (ISSUE-0001); walking the driver-published directories removes
	 * the watcher race from the completion path instead of retrying
	 * around it. Read-back proven like every other source, so a stale
	 * directory entry cannot poison a release.
	 */
	if (!svc_walk_vaspaces(vgpu, page, &wpa, &wap)) {
		u64 exact = (wpa & ~(u64)(SEMA_PAGE_SIZE - 1)) |
			    (va & (SEMA_PAGE_SIZE - 1));

		if (!svc_pool_pa_identity(va, exact) &&
		    !svc_read_ap(vgpu, exact, svc_ap_of(wap), &probe,
				 sizeof(probe))) {
			svc_pool_pa_store(va, exact, wap);
			svc_tr_clear_failure(page);
			if (src)
				*src = "vaspaces";
			svc_pool_pa_note(h, va, exact, "vaspaces");
			*addr = exact;
			*ap = wap;
			return 0;
		}
	}
	if (!svc_targeted_resolve(vgpu, va, &pa)) {
		/* Read back before trusting: an unreadable page is not kept. */
		if (!svc_pool_pa_identity(va, pa) &&
		    !svc_read_ap(vgpu, pa, SVC_APERTURE_SYS, &probe,
				 sizeof(probe))) {
			svc_pool_pa_store(va, pa, SVC_APERTURE_SYS);
			svc_tr_clear_failure(page);
			if (src)
				*src = "targeted";
			svc_pool_pa_note(h, va, pa, "targeted");
			*addr = pa;
			*ap = SVC_APERTURE_SYS;
			return 0;
		}
	}
	/*
	 * Last resort: the general resolver chain (watcher pins of any kind,
	 * the learned latency/map caches, the driver-published and
	 * self-discovered walks, then svc_pd_discover(), whose one-shot
	 * page-directory discovery is NOT reachable from any source above -
	 * svc_pd_discover() only ever runs from inside svc_lookup_trusted()).
	 * Without this call the pool resolver could miss forever on a boot
	 * where the self-discovered directory has not been populated yet
	 * even though the driver-published page tables are present in guest
	 * RAM. Proof-gated like every other source.
	 */
	if (!svc_lookup_trusted(vgpu, va, &pa, ap)) {
		/*
		 * The last resort can return a degenerate identity mapping
		 * (PA == VA) that the read-back proof cannot catch; accepting
		 * it caches a poisoned translation and the completion write
		 * lands where the guest never polls (the wedge class:
		 * WEDGE-COMPARE-r7-vs-r10.md). Reject and miss instead so the
		 * release queues in svc_pending[] and retries until the real
		 * (pin/walk) translation lands.
		 */
		if (svc_pool_pa_identity(va, pa)) {
			if (svc_pool_ident_rej_dbg < 16) {
				svc_pool_ident_rej_dbg++;
				pr_info("vgsp-sema: pool-pa identity rejected ch=0x%x va=0x%llx pa=0x%llx (never legit; release queues for the real pin)\n",
					h, va, pa);
			}
			return -ENOENT;
		}
		if (!svc_read_ap(vgpu, pa, svc_ap_of(*ap), &probe,
				 sizeof(probe))) {
			svc_pool_pa_store(va, pa, *ap);
			svc_tr_clear_failure(page);
			if (src)
				*src = "trusted";
			svc_pool_pa_note(h, va, pa, "trusted");
			*addr = pa;
			return 0;
		}
	}
	return -ENOENT;
}

static int svc_sem_read(struct nv_vgpu_device *vgpu, u64 va, u32 *val)
{
	u64 addr = 0;
	u32 ap = 0;

	if (svc_pool_sem_va(va)) {
		if (!svc_pool_pa_resolve(vgpu, 0, va, &addr, &ap, NULL)) {
			if (!svc_read_ap(vgpu, addr, svc_ap_of(ap), val,
					 sizeof(*val)))
				return 0;
			/*
			 * The verified translation became unreadable (the
			 * guest reallocated the pool). Re-resolve the live
			 * record once and retry: only a targeted resolve that
			 * also fails drops the entry, so one transient read
			 * failure cannot evict a translation the following
			 * write depends on (this was the v17 bypass).
			 */
			if (!svc_targeted_resolve(vgpu, va, &addr)) {
				svc_pool_pa_store(va, addr, SVC_APERTURE_SYS);
				if (!svc_read_ap(vgpu, addr,
						 SVC_APERTURE_SYS, val,
						 sizeof(*val)))
					return 0;
			}
			svc_pool_pa_forget(va);
		}
	}
	if (svc_resolve_va(vgpu, va, &addr, &ap))
		return -ENOENT;
	return svc_read_ap(vgpu, addr, svc_ap_of(ap), val, sizeof(*val));
}

static void svc_pending_add(u64 va, u32 payload, u32 op);
/* r34x: defined with the pending ring / opdef slots (later in the file);
 * the acquire gate drains/appraises withheld releases before it holds. */
static void svc_apply_pending(struct nv_vgpu_device *vgpu);
static bool svc_wait_pend_release(u64 va);

/*
 * F1: GR release-word authorship checks. Defined next to the svc_fwd_req
 * slot; forward-declared because the sweep writer runs earlier in the file.
 */
static bool svc_gr_rel_match(u64 va, u32 *payload);
static bool svc_gr_rel_inflight(u64 va, u32 *payload);

static int svc_sem_write(struct nv_vgpu_device *vgpu, u32 h, u64 va, u32 val)
{
	u64 addr = 0, old_addr;
	u32 ap = 0;
	u32 back = 0;
	u32 cur = 0;
	const char *src = "fallback";
	bool is_pool = svc_pool_sem_va(va);
	int wap, rc;
	bool verified = false;
	bool rb_ok = false;
	static u32 sem_sw_dev_log;	/* r619: non-pool device-VA write budget */

	/*
	 * Pool semaphores resolve pin -> verified cache -> targeted rm_mem
	 * record before any learned translation; the learned cache and the
	 * discovered map may hold a stale PA for them and a write through it
	 * is lost (see svc_pool_pa_resolve). Every other VA keeps the
	 * historical order below.
	 */
	if (is_pool) {
		if (!svc_pool_pa_resolve(vgpu, h, va, &addr, &ap, &src)) {
			verified = true;
		} else {
			/*
			 * A pool semaphore must never be written through the
			 * learned/content-scanned map: a stale PA there is
			 * silently lost (observed PA==VA fallback writes)
			 * while the client polls the real slot forever. The
			 * exact slot is known from the decoded release, so
			 * queue the absolute target for the retry pass until
			 * the verified resolver (pin -> read-back cache ->
			 * walk -> targeted rm_mem with read-back) can
			 * translate it. svc_apply_pending() retries every
			 * service pass and drops the entry once it lands.
			 */
			svc_pool_pa_miss_note(va);
			svc_pending_add(va, val, 0);
			return -ENOENT;
		}
	}
	if (!verified && svc_resolve_va(vgpu, va, &addr, &ap)) {
		/*
		 * No trusted translation at all. One last exact resolve: the
		 * targeted rm_mem scan validates the live record header for
		 * this VA and pins the page. Bounded: one slice per call and a
		 * full-scan miss is cached for SVC_TR_FAIL_HOLD, so a genuinely
		 * unmapped semaphore is not rescanned on every pass.
		 */
		if (svc_targeted_resolve(vgpu, va, &addr))
			return -ENOENT;
		ap = SVC_APERTURE_SYS;
		src = "targeted-direct";
	}
	/*
	 * Raw aperture code, never a truthiness test: a SYS resolve (1) used
	 * to turn into FB here and the release landed in the vidmem shadow.
	 */
	wap = svc_ap_of(ap);
	if (wap == SVC_APERTURE_FB)
		svc.vidmem_writes++;
	old_addr = addr;
	if (is_pool)
		(void)svc_read_ap(vgpu, addr, wap, &cur, sizeof(cur));
	rc = svc_write_ap(vgpu, addr, wap, &val, sizeof(val));
	rb_ok = !rc && !svc_read_ap(vgpu, addr, wap, &back, sizeof(back));
	/*
	 * ISSUE-0002 diagnosis: record every release write into UVM's
	 * sysmem semaphore range (0x792..), with the resolver provenance and
	 * the read-back, so the second session's translations can be
	 * compared with the first session's for the same VA. Bounded.
	 *
	 * r619 diag: the same proof for NON-pool device-VA writes (the VAS
	 * window >= 0x200000000; e.g. 0x20480fef0 push releases, 0x204827f7c
	 * QMD releases). The r618 hung math client read 0 at 0x20480fef0
	 * while the host's deferred releases logged `cur` 97..105 on its own
	 * target - a write-target divergence that was invisible because this
	 * range never printed `pa`. r620: the first cut used the 1 TiB
	 * SVC_VAS_FLOOR and excluded this very window (no lines ever);
	 * bounded per boot (512).
	 */
	if (((va >= 0x79240000000ULL && va < 0x79260000000ULL &&
	      svc.sem_sw_log < 8192) ||
	     (va >= 0x200000000ULL && !is_pool && sem_sw_dev_log < 4096))) {
		if (va >= 0x79240000000ULL && va < 0x79260000000ULL)
			svc.sem_sw_log++;
		else
			sem_sw_dev_log++;
		pr_info("sema-sw: h=0x%x va=0x%llx pa=0x%llx ap=%d src=%s val=0x%x rc=%d rb_ok=%d back=0x%x pool=%d\n",
			h, va, addr, wap, src, val, rc, rb_ok, back, is_pool);
	}
	if (rb_ok && back == val) {
		if (is_pool) {
			svc_pool_wr_note(h, va, addr, src, cur, val, "ok");
			svc_pool_alt_apply(vgpu, h, va, val);
			svc_pool_boot_fanout(vgpu, h, va, val);
		}
		return 0;
	}

	/*
	 * The value is not visible through the translation we just wrote:
	 * the entry can be a stale content-scanned cache line or an
	 * unvalidated self-pin whose page is not the one the client polls.
	 * Re-resolve the exact VA through the targeted rm_mem record scan
	 * (the live record names the client's current PA) and rewrite once.
	 * Bounded: exactly one re-resolve; its result is read back but never
	 * re-resolved again, so a hopeless VA costs one extra attempt.
	 */
	if (is_pool)
		svc_pool_pa_forget(va);	/* stale: rebuild from the live record */
	if (!svc_targeted_resolve(vgpu, va, &addr)) {
		back = 0;
		if (!svc_write_ap(vgpu, addr, SVC_APERTURE_SYS, &val,
				  sizeof(val)) &&
		    !svc_read_ap(vgpu, addr, SVC_APERTURE_SYS, &back,
				 sizeof(back)) && back == val) {
			if (is_pool) {
				svc_pool_pa_store(va, addr, SVC_APERTURE_SYS);
				svc_pool_wr_note(h, va, addr, "targeted", cur,
						 val, "reresolve");
				svc_pool_alt_apply(vgpu, h, va, val);
				svc_pool_boot_fanout(vgpu, h, va, val);
			}
			svc.sem_write_reresolve++;
			pr_info_ratelimited("vgsp-sema: sem-write re-resolve va=0x%llx pa=0x%llx old=0x%llx new=0x%x\n",
				va, addr, old_addr, val);
			return 0;
		}
	}
	if (!rc) {
		if (is_pool) {
			svc_pool_wr_note(h, va, old_addr, src, cur, val,
					 "advisory");
			svc_pool_alt_apply(vgpu, h, va, val);
			svc_pool_boot_fanout(vgpu, h, va, val);
		}
		return 0;	/* the original write landed; read-back is advisory */
	}
	if (is_pool)
		svc_pool_wr_note(h, va, old_addr, src, cur, val, "fail");
	return rc;
}

/* ------------------------------------------------------------------ */
/* discovery                                                          */
/* ------------------------------------------------------------------ */

struct base_candidate {
	u64 base;
	u32 count;
};

/*
 * Pass 1 of a rebuild: walk guest RAM looking for
 *   (a) self-referential pointers: value V at offset `off` of page `gpa`
 *       such that V - (gpa + off) is a 1 GB aligned kernel address. This
 *       gives the direct-map base (page_offset_base), because such pointers
 *       are common (list heads, self-references) and consistent.
 *   (b) {kernel VA, GPU VA} pairs stored adjacently (UVM's rm_mem style:
 *       vas[CPU] followed by vas[GPU]), collected raw for pass 2.
 */
#define PAIR_MAX	32768
struct raw_pair { u64 cpu_va; u64 gpu_va; u8 valid_hdr; };

static void svc_scan_pass(struct nv_vgpu_device *vgpu, u8 *buf,
			  struct base_candidate *cands, u32 *ncand,
			  struct raw_pair *pairs, u32 *npairs)
{
	u64 gpa;
	u32 nonz = 0;

	/*
	 * r534: read guest RAM in SVC_SCAN_CHUNK (64 KB) blocks instead of
	 * one 4 KB page per vfio_dma_rw call. The full 6 GB scan is the
	 * rebuild's whole cost (1.5 M guest reads ~= 10-11 s per rebuild,
	 * once per 10 s: the pump got one pass per rebuild and the second
	 * client's resolutions could wait minutes). A 64 KB read amortizes
	 * the iommu walk + pin over 16 pages, cutting the scan to well under
	 * a second with identical pair/base detection (the inner page loop
	 * is byte-for-byte the old per-page body).
	 */
	for (gpa = 0; gpa < SEMA_PA_MAX; gpa += SVC_SCAN_CHUNK) {
		u32 po;

		if (READ_ONCE(svc_sess_flush))
			break;	/* ISSUE-0002: a flush is waiting on this scan */
		if (svc_read(vgpu, gpa, buf, SVC_SCAN_CHUNK))
			continue;

		for (po = 0; po < SVC_SCAN_CHUNK; po += SEMA_PAGE_SIZE) {
			u8 *page = buf + po;
			u64 pg = gpa + po;
			u32 off;

			for (off = 0; off + 16 <= SEMA_PAGE_SIZE; off += 8) {
				u64 a, b;

				memcpy(&a, page + off, 8);
				memcpy(&b, page + off + 8, 8);

				/* (a) self-pointer -> base candidate */
				if (a >= KVA_LO && a < KVA_HI &&
				    (a & 0xfff) == ((pg + off) & 0xfff)) {
					u64 cb = a - pg - off;
					u32 i;

					if ((cb & 0x3fffffffULL) == 0) {
						for (i = 0; i < *ncand; i++) {
							if (cands[i].base == cb) {
								cands[i].count++;
								break;
							}
						}
						if (i == *ncand && *ncand < 8) {
							cands[*ncand].base = cb;
							cands[*ncand].count = 1;
							(*ncand)++;
						}
					}
				}

				/* (b) {cpu_va, gpu_va} pair (page aligned: real mappings) */
				if (a >= KVA_LO && a < KVA_HI &&
				    b >= SEMA_VA_LO && b < SEMA_VA_HI &&
				    (a & 0xfff) == 0 && (b & 0xfff) == 0 &&
				    *npairs < PAIR_MAX) {
					u8 ok = 0;

					/*
					 * UVM's uvm_rm_mem_t stores vas[UVM_ID_CPU]
					 * (offset 48) directly before vas[UVM_ID_GPU0]
					 * (offset 56), so a pair taken from a live rm_mem
					 * is preceded by the header {u32 type; bitmap
					 * mapped_on}. Validate it when it fits in the same
					 * page: freed allocations and unrelated tables
					 * that happen to hold KVA/VA pairs do not match,
					 * and a stale entry for the same VA must not
					 * shadow the live one.
					 */
					if (off >= 48) {
						u32 type;
						u64 mapped_on;

						memcpy(&type, page + off - 48, 4);
						memcpy(&mapped_on, page + off - 40, 8);
						if ((type == 0 || type == 1) &&
						    (mapped_on & 0x3) == 0x3)
							ok = 1;
					}
					pairs[*npairs].cpu_va = a;
					pairs[*npairs].gpu_va = b;
					pairs[*npairs].valid_hdr = ok;
					(*npairs)++;
				}
			}
			nonz++;
		}
	}
}

static void svc_add_map(u64 gpu_va, u64 pa)
{
	if (svc.map_n < SEMA_MAP_MAX) {
		svc.map[svc.map_n].gpu_page =
			gpu_va & ~(u64)(SEMA_PAGE_SIZE - 1);
		svc.map[svc.map_n].pa_page =
			pa & ~(u64)(SEMA_PAGE_SIZE - 1);
		svc.map_n++;
	}
}

/* Index of a GPU VA page in a sorted map sub-range, -1 if absent. */
static int svc_map_find_range(u64 page, u32 to)
{
	int lo = 0, hi = (int)to - 1;

	while (lo <= hi) {
		int mid = (lo + hi) / 2;

		if (svc.map[mid].gpu_page == page)
			return mid;
		if (svc.map[mid].gpu_page < page)
			lo = mid + 1;
		else
			hi = mid - 1;
	}
	return -1;
}

/*
 * Merge one scanned pair into the map: a VA already present in the sorted
 * range gets its translation updated in place (the fresh scan wins), a new VA
 * is appended. Used by svc_rebuild so that rebuilds extend the map instead of
 * replacing it wholesale: the scan yield collapses with guest activity
 * (observed 27811 -> 314 pairs after a context teardown) and replacing the map
 * dropped live translations that the pump and the release path still needed.
 */
static void svc_add_pair_merge(u64 base, const struct raw_pair *p, u32 sorted_n)
{
	u64 pa, page;
	int idx;

	if (p->cpu_va < base)
		return;
	pa = p->cpu_va - base;
	if (pa >= SEMA_PA_MAX || (pa & 0xfff))
		return;
	if (p->gpu_va < SEMA_VA_LO || p->gpu_va >= SEMA_VA_HI)
		return;

	page = p->gpu_va & ~(u64)(SEMA_PAGE_SIZE - 1);
	idx = svc_map_find_range(page, sorted_n);
	if (idx >= 0) {
		svc.map[idx].pa_page = pa & ~(u64)(SEMA_PAGE_SIZE - 1);
		svc.pairs_seen++;
		return;
	}
	svc_add_map(page, pa);
	svc.pairs_seen++;
}

static int svc_map_cmp(const void *a, const void *b)
{
	const struct sema_map_entry *x = a, *y = b;

	if (x->gpu_page < y->gpu_page)
		return -1;
	if (x->gpu_page > y->gpu_page)
		return 1;
	return 0;
}

/*
 * Deduplicate (first-wins: the guest keeps stale copies of freed allocations
 * around and the first pair seen for a VA is the live one) and sort so lookups
 * can binary search. The map is large enough that the old linear scan both
 * missed mappings (it stopped at the cap) and cost too much per release.
 */
static void svc_map_finalize(void)
{
	u32 i, n = 0;
	u32 hash_mask = ARRAY_SIZE(svc_map_hash) - 1;

	memset(svc_map_hash, 0, sizeof(svc_map_hash));

	for (i = 0; i < svc.map_n; i++) {
		u64 page = svc.map[i].gpu_page;
		u32 h = (u32)((page >> SEMA_PAGE_SHIFT) * 2654435761u) &
			hash_mask;
		u32 probe = 0;

		for (;;) {
			u32 slot = (h + probe) & hash_mask;
			u32 val = svc_map_hash[slot];

			if (!val) {
				svc_map_hash[slot] = n + 1;
				svc.map[n++] = svc.map[i];
				break;
			}
			if (svc.map[val - 1].gpu_page == page)
				break;	/* stale duplicate */
			if (++probe > 64)
				break;
		}
	}
	svc.map_n = n;

	sort(svc.map, svc.map_n, sizeof(svc.map[0]), svc_map_cmp, NULL);
}

static int svc_map_lookup(u64 gpu_va, u64 *pa)
{
	u64 gpu_page = gpu_va & ~(u64)(SEMA_PAGE_SIZE - 1);
	int lo = 0, hi = (int)svc.map_n - 1;

	while (lo <= hi) {
		int mid = (lo + hi) / 2;

		if (svc.map[mid].gpu_page == gpu_page) {
			*pa = svc.map[mid].pa_page +
			      (gpu_va & (SEMA_PAGE_SIZE - 1));
			return 0;
		}
		if (svc.map[mid].gpu_page < gpu_page)
			lo = mid + 1;
		else
			hi = mid - 1;
	}
	return -ENOENT;
}

/* Binary search over a sorted sub-range (used while the tail is unsorted). */
static int svc_map_lookup_range(u64 gpu_va, u32 from, u32 to, u64 *pa)
{
	u64 gpu_page = gpu_va & ~(u64)(SEMA_PAGE_SIZE - 1);
	int lo = (int)from, hi = (int)to - 1;

	while (lo <= hi) {
		int mid = (lo + hi) / 2;

		if (svc.map[mid].gpu_page == gpu_page) {
			*pa = svc.map[mid].pa_page +
			      (gpu_va & (SEMA_PAGE_SIZE - 1));
			return 0;
		}
		if (svc.map[mid].gpu_page < gpu_page)
			lo = mid + 1;
		else
			hi = mid - 1;
	}
	return -ENOENT;
}

static void svc_session_flush(void);	/* defined next to the pending queue */

/*
 * Ledger sizing + counters hoisted above svc_rebuild so the periodic diag
 * can report the table's fill state: a full table degrades the write/read
 * authority silently (home replacement evicts another VA's landing), which
 * is exactly the D2H "reads back prior content" window.
 */
#define SVC_LEDGER_MAX		(1u << 14)
#define SVC_LEDGER_MASK		(SVC_LEDGER_MAX - 1u)
#define SVC_LEDGER_PROBE	16u
/*
 * STALLFREE: eviction burst threshold for the cap-and-degrade reset. A
 * cluster keeps 16 same-home VA pages; EXIT_RESET evictions inside one session
 * means the table is thrashing (pin churn / leftover crashed clients), and
 * the half-evicted table silently strands the evicted pages' landing
 * authority. At the threshold the cache is cleared and rebuilt from live
 * writes (uniform resolver fallback instead of silent partial authority).
 */
#define SVC_LEDGER_EVICT_RESET	256u
static u32 svc_ledger_n;
static u64 svc_ledger_diverges;
static u64 svc_ledger_pinwins;		/* r336: pin-backed divergence wins */
static u32 svc_d2hmap_log;		/* D2H-MAP per-page destination budget */
/*
 * r336/r34x: host-semaphore acquire (C56F SEM_EXECUTE op 0/2/3/4/5) wait
 * state. The decoder captures EVERY acquire of the ring entry currently
 * being decoded (svc_waits[], reset per entry at the top of
 * svc_decode_stream), and svc_run_ops honors them before running any of
 * the entry's work, so a copy cannot execute ahead of the dependency its
 * push waits on (the streams2 readback-before-scale class). Per-entry
 * capture is essential: the wait state used to leak across entries (a
 * later launch's self-release wait, e.g. need=85 while the held push
 * releases 84, gated an earlier entry that carries no acquire at all -
 * the r340 over-hold). The re-decode re-parses the entry, so the state
 * is refreshed on every pass.
 *
 * Semantics per op (class contract, see svc_wait_satisfied):
 *   0 ACQUIRE = (v == p); 2 ACQ_STRICT_GEQ = v >= p; 3 ACQ_CIRC_GEQ =
 *   circular (s32)(v - p) >= 0; 4 ACQ_AND = (v & p) != 0;
 *   5 ACQ_NOR = ~(v | p) != 0.
 */
#define SVC_WAIT_MAX		8
/*
 * r401: bounded acquire wait (fail-open), now a module parameter. The
 * original 100 ms bound was shorter than a single GR launch's completion
 * latency in this emulation (observed 0.5-1.6 s per launch), so a copy
 * that waited on a launch's tracker (streams2: the D2H readback's
 * ACQ_CIRC_GEQ on the scale channel's progress counter) gave up and ran
 * BEFORE the launch wrote its output - the host read pre-scale data
 * (bad=32767, c2 all wrong). 4 s covers several launch latencies; the
 * bound still guarantees the entry is never parked forever (a genuinely
 * unsatisfiable acquire fails open late, after the dependency's own work
 * would have landed - late-but-correct instead of early-and-wrong).
 */
unsigned gsp_sema_wait_hold_ms = 4000;
struct svc_wait_op {
	u64	va;
	u32	payload;
	u8	op;		/* C56F SEM_EXECUTE operation */
	u32	off;		/* method offset in the entry (order) */
};
static struct svc_wait_op svc_waits[SVC_WAIT_MAX];
static u32 svc_wait_n;			/* acquires captured this entry */
/*
 * r484 THE STAGING-DRAIN COMPLETION EDGE: when the acquire gate holds an
 * entry, the op can still have executed on an earlier decode whose gate did
 * not trigger (svc_wait_n was 0 on that pass), and the once-only done
 * bitmap then suppresses it on the first pass whose gate finally passes -
 * the pass at which the dependency just became installed and the op's
 * inputs changed. The release then applies and the guest drains a staging
 * buffer holding the PRE-dependency bytes (streams_events s=2: the D2H
 * copy read dc2 before the vadd_into wrote it, ran early on gate-less
 * passes, was once-only-skipped on the passing pass, and the client
 * drained a2+b2 instead of a2+b2+c1). Remember the last held (channel,
 * entry) and force exactly ONE re-run of its ops on the first passing
 * pass.
 */
static u32 svc_wait_hold_h;
static u32 svc_wait_hold_idx = 0xffffffffu;
static bool svc_wait_repass;
static u32 svc_wait_ovf;		/* acquires dropped past the array */
static u64 svc_wait_held;
static u64 svc_wait_pass;
static u64 svc_wait_giveup;
static u64 svc_wait_extended;		/* r613: give-up deferred while a
					 * GR forward is owed */
static u32 svc_wait_ext_log;
/*
 * r613: episode extension bound while a GR forward is owed. Comfortably
 * above wait-hold (default 4000 ms) + the absolute launch defer cap
 * (SVC_GR_DEFER_CAP_MS, 15000 ms) + margin, and far below every client-side
 * timeout (>= 60 s).
 */
#define SVC_WAIT_EXT_CAP_MS	25000u
static u32 svc_wait_log;		/* per-session held-row print budget */
static u32 svc_wait_pass_log;		/* per-session resolved-row budget */
static u32 svc_remapconst_log;		/* r343 FILL: SET_REMAP_CONST_A rows */
static u32 svc_pitch_log;		/* r402: 2D (pitched) op builds */
static u32 svc_fill_raw_log;		/* r365 FILL-RAW: raw dropped-fill dumps */
static u32 svc_lowfill_log;		/* r365b LOWFILL-WIT: below-floor fills */
static u32 svc_tabcopy_log;		/* r367 TABLE-COPY: table-page copies */
static u32 svc_fill_noremap;		/* r343 FILL: fail-closed holds */
static u64 svc_wait_rel_va;		/* this entry's own release (mirror) */
static u32 svc_wait_rel_payload;
static u32 svc_wait_rel_off;		/* its method offset (order check) */
static bool svc_wait_rel_have;
/*
 * Per-channel first-hold clock for the bounded wait: a gate evaluation
 * that cannot satisfy the acquire arms a 100 ms budget per hold episode;
 * expiry fails open (ops run) with a loud 'give-up' row. The table is
 * tiny (a handful of channels), service-thread only, cleared per pass
 * resolution / session flush.
 */
struct svc_wait_hold {
	bool		active;
	u32		h;
	unsigned long	since;
};
#define SVC_WAIT_HOLD_MAX 16
static struct svc_wait_hold svc_wait_holds[SVC_WAIT_HOLD_MAX];
static u32 svc_dst_div_log;		/* r402: copy-dst ledger/probe divergence */
static u64 svc_ledger_stores;
static u64 svc_ledger_evictions;
static u64 svc_ledger_evict_since_reset;
static u64 svc_ledger_evict_resets;
static u64 svc_ledger_rewrites;
static u64 svc_ledger_reloc_diverges;
static u32 svc_ledger_store_log;
/*
 * STALLFREE: pending-ring overflow telemetry (the negative queue silently
 * overwrote its oldest entry when full). Hoisted here so svc_rebuild's diag
 * can print it; the ring itself is defined with the pending queue below.
 */
static u64 svc_pending_ovf;
static u32 svc_pending_ovf_log;
/* STALLFREE: rescue scans that hit their wall-clock cap (bounded service). */
static u64 svc_rescue_scan_capped;

static void svc_rebuild(struct nv_vgpu_device *vgpu)
{
	static u8 *buf;
	static struct base_candidate cands[8];
	static struct raw_pair pairs[PAIR_MAX];
	u32 ncand = 0, npairs = 0, i;
	u64 best_base = 0;
	u32 best_count = 0;
	u32 old_n;

	/*
	 * ISSUE-0002: the session-end flush is executed by svc_thread at the
	 * top of its loop, the only writer of the discovery state; a channel
	 * registration waits for it (channel_add). It must never run from
	 * here: a scan pass racing the wipe could repopulate stale pairs
	 * after it. A flush requested while this rebuild scans (channel_del
	 * runs on the RPC thread) aborts the scan below.
	 */
	if (READ_ONCE(svc_sess_flush))
		return;

	if (!buf) {
		/* r534: sized for svc_scan_pass's 64 KB chunked guest reads. */
		buf = kmalloc(SVC_SCAN_CHUNK, GFP_KERNEL);
		if (!buf)
			return;
	}

	/*
	 * Merge across rebuilds: keep the previous entries and let the new
	 * scan update a VA it re-finds (the fresh translation wins) or append
	 * VAs it did not know. The scan yield swings with guest activity
	 * (observed 27811 -> 314 pairs when a context tears down its
	 * allocations), and replacing the map wholesale dropped live
	 * translations. When the map is nearly full, compact once from
	 * scratch to make room for new VAs.
	 */
	old_n = svc.map_n;
	if (old_n > SEMA_MAP_MAX - SEMA_MAP_MAX / 4)
		old_n = svc.map_n = 0;

	svc_scan_pass(vgpu, buf, cands, &ncand, pairs, &npairs);

	for (i = 0; i < ncand; i++) {
		if (cands[i].count > best_count) {
			best_count = cands[i].count;
			best_base = cands[i].base;
		}
	}

	if (best_base && best_count >= 2) {
		u32 n_valid;

		svc.direct_base = best_base;

		/*
		 * Live rm_mem-style records first (merge updates old entries
		 * in place, new VAs are appended), then headerless candidates
		 * only for VAs the validated set does not cover - a freed
		 * allocation or an unrelated table holding a stale pair for the
		 * same VA must not shadow the live record.
		 */
		for (i = 0; i < npairs; i++) {
			if (pairs[i].valid_hdr)
				svc_add_pair_merge(best_base, &pairs[i],
						   old_n);
		}
		/* The old range was sorted; the merge appends an unsorted tail. */
		sort(svc.map, svc.map_n, sizeof(svc.map[0]), svc_map_cmp, NULL);
		n_valid = svc.map_n;
		for (i = 0; i < npairs; i++) {
			u64 dummy;

			if (pairs[i].valid_hdr)
				continue;
			if (!svc_map_lookup_range(pairs[i].gpu_va, 0, n_valid,
						 &dummy))
				continue;
			svc_add_pair_merge(best_base, &pairs[i], n_valid);
		}
	}

	/* The learned cache is a cache: a stale entry must not shadow the
	 * merged map's fresh translation for a reused VA. */
	memset(svc.lat, 0, sizeof(svc.lat));

	svc_map_finalize();
	svc.builds++;
	svc.last_build = jiffies;

	pr_info("sema-svc: rebuild #%llu base=0x%llx (count=%u) pairs=%u map=%u seen=%llu applied=%llu miss=%llu stale=%llu jump=%llu walks=%llu/%llu lat=%llu scan=0x%llx\n",
		svc.builds, best_base, best_count, npairs, svc.map_n,
		svc.releases_seen, svc.releases_applied, svc.releases_missed,
		svc.releases_stale, svc.releases_jumped,
		svc.walks_ok, svc.walks_ok + svc.walks_miss, svc.lat_hits,
		svc_scan_cursor);
	pr_info("sema-svc:   pages=%llu pushes=%llu pending=%llu nomap=%llu memset=%llu/%llu/%llu ringops=%llu denied=%llu false=%llu skip=%llu resc=%llu faked=%llu rec=%llu crel=%llu\n",
		svc.pages_decoded, svc.pushes_seen, svc.pushes_pending,
		svc.pushes_nomap, svc.memsets_done, svc.memsets_nomap,
		svc.memsets_fail, svc.ring_ops, svc.ops_denied,
		svc.false_trans, svc.gpfifo_skipped, svc.gpfifo_rescued,
		svc.releases_faked,
		svc.releases_recovered, svc.counter_rel_applied);
	pr_info("sema-svc:   drain held=%llu starved=%llu forwarded=%llu faked=%llu rec=%llu ops_once=%llu reident=%llu opdef=%llu/%llu/%llu gr_nocap=%llu/%llu gr_owed=%llu gr_hold_exp=%llu gr_swrel=%llu gr_wedge=%llu pend_ovf=%llu\n",
		svc.gpfifo_held, svc.gpfifo_starved, svc.releases_forwarded,
		svc.releases_faked, svc.releases_recovered,
		svc.ops_once_skipped, svc.ops_reident,
		svc.opdef_held, svc.opdef_applied, svc.opdef_expired,
		svc.gr_nocap_held, svc.gr_nocap_consumed,
		svc.gr_owed_resolved,
		svc.fwd_gr_hold_exp, svc.fwd_gr_stall_swrel,
		svc.gr_stale_wedge, svc_pending_ovf);
	pr_info("sema-svc:   counter pub_calls=%llu gr_rel=%llu reresolve=%llu pushpg_fb=%llu altw=%llu residue=%llu wait=%llu/%llu giveup=%llu ovf=%u\n",
		svc.counter_pub_calls, svc.gr_rel_applied,
		svc.sem_write_reresolve, svc.pushpg_fallback,
		svc.pool_alt_applied, svc.pool_residue,
		svc_wait_held, svc_wait_pass, svc_wait_giveup,
		svc_wait_ovf);
	if (svc.resc_run || svc_rescue_scan_capped)
		pr_info("sema-svc:   rescue_run=%llu scan_capped=%llu (multi-page content pins)\n",
			svc.resc_run, svc_rescue_scan_capped);
	pr_info("sema-svc:   gpfifo done=%llu nomap=%llu vidmem_writes=%llu ring_auto=%u pb=%u/%u pins=%u/%llu ipins=%u/%llu\n",
		svc.gpfifo_entries_done, svc.gpfifo_nomap,
		svc.vidmem_writes, svc_ring_n, svc_pb_n, svc_pb_passes,
		svc.pin_n, svc.pin_drop, svc.ipin_n, svc.ipin_drop);
	pr_info("sema-svc:   va-shadow pages=%u/%u writes=%llu reads=%llu shadowed=%llu\n",
		svc_vas_n, SVC_VAS_SLOTS, svc.vas_writes, svc.vas_reads,
		svc.vas_shadowed);
	/*
	 * D2H-source authority visibility (r220): a full ledger degrades to
	 * home-slot replacement, which silently evicts another VA's landing
	 * and lets readers fall back to the resolver - the "reads back prior
	 * content" window. n approaching SVC_LEDGER_MAX or evict > 0 in a
	 * client's window is the tell.
	 */
	pr_info("sema-svc:   ledger n=%u/%u stores=%llu evict=%llu resets=%llu diverges=%llu pinwins=%llu reloc_div=%llu rewrites=%llu pinrep=%llu alt_skip=%llu dual=%llu/%u\n",
		svc_ledger_n, SVC_LEDGER_MAX, svc_ledger_stores,
		svc_ledger_evictions, svc_ledger_evict_resets,
		svc_ledger_diverges, svc_ledger_pinwins,
		svc_ledger_reloc_diverges, svc_ledger_rewrites,
		svc_ledger_pin_repairs, svc_pool_alt_skipped,
		svc.pool_dual_applied, svc_pool_boot_conflicts);
	/*
	 * P6b wave 1: guest-forwarding summary. Printed whenever any counter
	 * moved (not only on requests) so a run that captured no candidate is
	 * still diagnosable from the log.
	 */
	if (svc.fwd_guest_req || svc.fwd_cand_none || svc.fwd_cand_sys_sys ||
	    svc.fwd_cand_mixed || svc.fwd_cand_vid_vid ||
	    svc.fwd_guest_resolve_fail)
		pr_info("sema-svc:   work_guest req=%llu ok=%llu fallback=%llu cand_none=%llu cand_sys_sys=%llu cand_mixed=%llu cand_vid_vid=%llu resolve_fail=%llu\n",
			svc.fwd_guest_req, svc.fwd_guest_ok,
			svc.fwd_guest_fallback, svc.fwd_cand_none,
			svc.fwd_cand_sys_sys, svc.fwd_cand_mixed,
			svc.fwd_cand_vid_vid, svc.fwd_guest_resolve_fail);
	/*
	 * P6b wave-1.5: deferred-release/hold summary. Printed whenever any
	 * counter moved so an armed run that never engaged a hold is still
	 * diagnosable from the log. P6b wave 2 adds the copy accounting.
	 */
	if (svc.fwd_copy_skipped || svc.fwd_copy_soft || svc.fwd_copy_fail ||
	    svc.fwd_rel_deferred || svc.fwd_rel_applied ||
	    svc.fwd_rel_fallback || svc.fwd_rel_pending ||
	    svc.fwd_rel_overflow || svc.fwd_hold_engaged ||
	    svc.fwd_hold_timeouts || svc.fwd_hold_canceled ||
	    svc.fwd_gr_sw_rel)
		pr_info("sema-svc:   work_guard deferred=%llu applied=%llu fallback=%llu pending=%llu overflow=%llu engaged=%llu timeouts=%llu canceled=%llu copy_skipped=%llu copy_soft=%llu copy_fail=%llu direct=%llu gr_sw_rel=%llu\n",
			svc.fwd_rel_deferred, svc.fwd_rel_applied,
			svc.fwd_rel_fallback, svc.fwd_rel_pending,
			svc.fwd_rel_overflow, svc.fwd_hold_engaged,
			svc.fwd_hold_timeouts, svc.fwd_hold_canceled,
			svc.fwd_copy_skipped, svc.fwd_copy_soft,
			svc.fwd_copy_fail, svc.rel_hold_direct,
			svc.fwd_gr_sw_rel);
	/* show a few entries so mappings can be verified from dmesg */
	if (gsp_sema_dbg) {
		u32 shown;

		for (shown = 0; shown < svc.map_n && shown < 8; shown++)
			pr_info("sema-svc:   map[%u] va=0x%llx -> pa=0x%llx\n",
				shown, svc.map[shown].gpu_page,
				svc.map[shown].pa_page);
	}
}

/* ------------------------------------------------------------------ */
/* push application                                                   */
/* ------------------------------------------------------------------ */

/* C5B5 (TURING_DMA_COPY_A) methods, from the class interface. */#define CE_M_SET_SEMAPHORE_A	0x240
#define CE_M_SET_SEMAPHORE_B	0x244
#define CE_M_SET_SEMAPHORE_PAY	0x248
#define CE_M_SET_SRC_PHYS_MODE	0x260
#define CE_M_SET_DST_PHYS_MODE	0x264
#define CE_M_LAUNCH_DMA		0x300
#define CE_M_OFFSET_IN_UPPER	0x400
#define CE_M_OFFSET_IN_LOWER	0x404
#define CE_M_OFFSET_OUT_UPPER	0x408
#define CE_M_OFFSET_OUT_LOWER	0x40c
#define CE_M_LINE_LENGTH_IN	0x418
#define CE_M_LINE_COUNT		0x41c
#define CE_M_PITCH_IN		0x410
#define CE_M_PITCH_OUT		0x414
#define CE_M_SET_REMAP_CONST_A	0x700
#define CE_M_SET_REMAP_CONST_B	0x704
#define CE_M_SET_REMAP_COMPONENTS 0x708

/*
 * NVC5C0 (compute class) GRCE methods: the compute engine also has a DMA
 * path whose source is the push's own inline data. CUDA uses it for small
 * HtoD copies (observed: 256-byte cuMemcpyHtoD on the GR channel as
 * LINE_LENGTH_IN=256, OFFSET_OUT=<device VA>, LAUNCH_DMA=0x41, then
 * LOAD_INLINE_DATA with the 64 payload dwords, then the channel's
 * SET_REPORT_SEMAPHORE release). The CE-shaped decoder never runs GR work;
 * these methods are decoded so the inline-data write lands.
 */
#define GRCE_M_LINE_LENGTH_IN	0x180
#define GRCE_M_LINE_COUNT	0x184
#define GRCE_M_OFFSET_OUT_UPPER	0x188
#define GRCE_M_OFFSET_OUT	0x18c
#define GRCE_M_LAUNCH_DMA	0x1b0
#define GRCE_M_LOAD_INLINE_DATA	0x1b4

/*
 * C5C0 (compute class) inline-QMD launch methods: SET_INLINE_QMD_ADDRESS_A/B
 * carry the shifted QMD device address, LOAD_INLINE_QMD_DATA the 64 QMD words.
 * The driver emits them as one INC run covering 0x318..0x41c (observed:
 * op=1 count=66 at 0x318) or as several runs; the host CUDA bridge
 * (gsp_cuda_bridge.c) accumulates the words and turns a completed QMD into a
 * daemon job.
 */
#define SVC_QMD_ADDR_A		0x318
#define SVC_QMD_ADDR_B		0x31c
#define SVC_QMD_DATA		0x320
#define SVC_QMD_WORDS		64

/*
 * Recent GRCE LOAD_INLINE_DATA destinations, newest at (next - 1). CUDA
 * writes the launch arguments into the QMD's parameter bank at an arbitrary
 * offset with these writes (observed: mail args at bank+0x160), so the host
 * CUDA bridge searches this ring for the argument block instead of reading
 * bank+0. Service thread only, so no lock.
 */
#define SVC_GRCE_DST_MAX	32

/* LAUNCH_DMA fields. */
#define DMA_DATA_TRANSFER_TYPE(v)	((v) & 0x3)
#define DMA_SEMAPHORE_TYPE(v)		(((v) >> 3) & 0x3)
#define DMA_DST_MEMORY_LAYOUT_PITCH(v)	(((v) >> 8) & 0x1)
#define DMA_REMAP_ENABLE(v)		(((v) >> 10) & 0x1)
#define DMA_SRC_TYPE_PHYSICAL(v)	(((v) >> 12) & 0x1)
#define DMA_DST_TYPE_PHYSICAL(v)	(((v) >> 13) & 0x1)
#define DMA_SEM_REDUCTION(v)		(((v) >> 14) & 0xf)
#define DMA_SEM_REDUCTION_EN(v)		(((v) >> 19) & 0x1)
#define SEM_RELEASE_ONE_WORD		1
#define SEM_RELEASE_FOUR_WORD		2
#define SEM_REDUCTION_INC		6

/* Aperture targets (SET_*_PHYS_MODE). */
#define CE_APERTURE_VID		0
#define CE_APERTURE_SYS		1
#define CE_APERTURE_SYS_NC	2

#define SVC_MAX_MEMSETS		32

struct svc_memset_op {
	u32	type;	/* 0 = fill, 1 = copy */
	u64	dst;
	u64	value;	/* fill value, up to 8 bytes */
	u32	elem;	/* 1, 4 or 8 */
	u32	count;	/* elements */
	u32	phys;	/* DST_TYPE physical */
	u32	aperture; /* when physical */
	u64	src;	/* copy source */
	u64	bytes;	/* copy length */
	u32	src_phys;
	u32	src_aperture;
	/*
	 * r402: 2D (pitched) transfers. rows > 1 selects row-wise mode:
	 * the op runs `rows` times with the destination advancing by
	 * dpitch (and the source by spitch) per row, each row carrying
	 * `bytes` (copy) or elem*count (fill) bytes. cudaMemset2D and
	 * cudaMemcpy2D issue exactly this shape (LINE_COUNT rows,
	 * PITCH_OUT/PITCH_IN in bytes); without it the fill/copy ran flat
	 * and the partial-width rows corrupted the neighbouring columns
	 * (victory_memset2d bad>12M, memcpy_roundtrip pitched class).
	 */
	u32	rows;
	u32	dpitch;
	u32	spitch;
};

/* Decoder state carried across the methods of one push. */
struct svc_push_state {
	u32	remap_a, remap_b, remap_comp;
	u32	dst_phys_mode, src_phys_mode;
	u32	have_dst_mode, have_src_mode;
	u64	offset_out, offset_in;
	u32	have_in, have_out;
	u32	line_length;
	u32	gr_line_count;	/* GRCE LINE_COUNT */
	/*
	 * r402: 2D transfer geometry (CE class): PITCH_IN/PITCH_OUT in
	 * bytes and LINE_COUNT rows. A pitched fill/copy whose pitch
	 * exceeds the row length must run row-wise; a flat transfer leaves
	 * pitch == line_length (or no pitch method at all).
	 */
	u32	pitch_in, pitch_out;
	u32	have_pitch_in, have_pitch_out;
	u32	line_count;
	u32	sem_va_hi, sem_va_lo, sem_payload;
	u32	have_sem;
	u32	have_remap;
	u32	have_remap_a, have_remap_b, have_remap_c;
	u32	release_dma;
	u32	sem_inc;
	u32	rs_upper, rs_lower, rs_payload;
	u32	have_rs_addr, have_rs_payload;
	u64	rel_va;		/* last release decoded in this push */
	u32	rel_payload;
	u32	have_rel;
	/* inline-QMD launch accumulation (GR compute channel) */
	u64	qmd_dev_va;	/* devVA decoded from ADDRESS_A/B */
	u32	qmd_hi, qmd_lo;	/* ADDRESS_A / ADDRESS_B payloads */
	u32	qmd_have;	/* A/B seen bitmap */
	u32	qmd_n;		/* QMD words collected so far */
	u64	qmd_bits;	/* received-word bitmap */
	u32	qmd_hdr;	/* push offset of the 0x318 run header */
	u32	qmd_end;	/* push offset just past that run */
	u64	push_va;	/* push VA, for launch logging */
	u32	qmd[SVC_QMD_WORDS];
};

/* Host CUDA bridge (gsp_cuda_bridge.c): launch transport + service hook
 * (prototypes in gsp_cuda_bridge.h; helpers exported to it below). */

/* VA/semaphore helpers exported to gsp_cuda_bridge.c. */
int gsp_sema_service_va_read(struct nv_vgpu_device *vgpu, u64 va, void *buf,
			     size_t len);
int gsp_sema_service_va_write(struct nv_vgpu_device *vgpu, u64 va,
			      const void *buf, size_t len);
int gsp_sema_service_va_resolve(struct nv_vgpu_device *vgpu, u64 va, u64 *pa,
				u32 *ap);
int gsp_sema_service_va_translate(struct nv_vgpu_device *vgpu, u64 va,
				  u64 *pa, u32 *ap);
void gsp_sema_service_va_explain(struct nv_vgpu_device *vgpu, u64 va);
void gsp_sema_service_trace_window(u32 ms);
int gsp_sema_service_sem_read(struct nv_vgpu_device *vgpu, u64 va, u32 *val);
int gsp_sema_service_sem_write(struct nv_vgpu_device *vgpu, u32 h, u64 va,
			       u32 val);

/* ------------------------------------------------------------------ */
/* CE execution                                                       */
/* ------------------------------------------------------------------ */

/*
 * Translate a CE operand VA. Host-pinned translations (injected truth) are
 * consulted before the content-scanned map: the CE push buffer and the UVM
 * semaphore pool only exist in the pin tables (their VAs have no entry in
 * the merged map), so map-only translation dropped every push-data copy
 * (observed: `memcopy dst=0x204020 src=0x12000007c rc=-2` for UVM's inline
 * notifier writes, and the same for the HtoD payload copy). Returns the CE
 * aperture for the translated address.
 */
static int svc_op_translate(struct nv_vgpu_device *vgpu, u64 va, u64 *addr,
			    u32 *aperture)
{
	u64 pa = 0;
	int ap = SVC_APERTURE_SYS;

	svc.op_tr_src = 0;

	if (!svc_pin_lookup_any(va, &pa, &ap)) {
		*addr = pa;
		*aperture = (ap == SVC_APERTURE_FB) ? CE_APERTURE_VID :
						      CE_APERTURE_SYS;
		svc.op_tr_src = 1;
		return 0;
	}
	if (!svc_map_lookup(va, &pa)) {
		*addr = pa;
		*aperture = CE_APERTURE_SYS;
		svc.op_tr_src = 2;
		return 0;
	}
	/*
	 * Virtual operands can also live in a page directory the driver
	 * published (the UVM client VA space). With the walk decode fixed,
	 * this resolves CE copies whose src/dst is a plain GPU VA that never
	 * entered the content-scanned map.
	 */
	if (!svc_walk_vaspaces(vgpu, va & ~0xfffULL, &pa, &ap)) {
		*addr = pa + (va & 0xfff);
		*aperture = (ap == SVC_APERTURE_FB) ? CE_APERTURE_VID :
						      CE_APERTURE_SYS;
		svc.op_tr_src = 3;
		return 0;
	}
	if (!svc_walk_discovered(vgpu, va & ~0xfffULL, &pa, &ap)) {
		*addr = pa + (va & 0xfff);
		*aperture = (ap == SVC_APERTURE_FB) ? CE_APERTURE_VID :
						      CE_APERTURE_SYS;
		svc.op_tr_src = 4;
		return 0;
	}
	/*
	 * Targeted resolve: the RAM scan for the rm_mem record that owns this
	 * VA. svc_lookup_trusted has always had this fallback (the GRCE HtoD
	 * resolves the client's device pointer through it), but this operand
	 * path did not: a boot whose content-scanned map or published page
	 * directories happen not to cover the operand failed the copy with
	 * -ENOENT (observed: the DtoH copy of the cdt2 payload, rc=-2, while
	 * the HtoD for the same source VA resolved). That is the boot-to-boot
	 * 64/64 vs 0/64 variance.
	 */
	if (!svc_targeted_resolve(vgpu, va & ~0xfffULL, &pa)) {
		*addr = pa + (va & 0xfff);
		*aperture = CE_APERTURE_SYS;
		if (svc.op_tr_log < 64) {
			svc.op_tr_log++;
			pr_info("sema-op-tr: va=0x%llx -> pa=0x%llx\n",
				va, *addr);
		}
		svc.op_tr_src = 5;
		return 0;
	}
	/*
	 * The RAM scan is incremental (-EAGAIN = scan slice done, keep
	 * calling for this same page). Tell the pump so it can hold the entry
	 * and retry it while the scan is in progress: a copy whose operand is
	 * only resolvable by the scan needs several passes.
	 *
	 * ISSUE-0002 (r58/r62): hold on ANY unresolvable operand, not only
	 * while a targeted scan is already running. The guest's pma scrub
	 * submits memsets whose operand translations (client buffer VAs
	 * pinned by the scanner) land ~1 s after the push; the one-pass skip
	 * lost that work forever (r58 c3: three bigop memsets rc=-22, their
	 * pins one pass later, the channel frozen with the client in
	 * scrubCheckAndWaitForSize). The pump holds the entry AND withholds
	 * its releases (svc_opdef_release) until the retried decode runs
	 * every op, bounded by SVC_OPDEF_HOLD_MS. Retrying the op without
	 * withholding the release corrupted the next session (r59: the late
	 * memset overwrote refilled data after the client had passed the
	 * release), so the two must move together.
	 *
	 * r383 (streams2 big-copy class): name the missed VA through the
	 * same stalled-VA demand channel the GR fill uses. The userspace pin
	 * stream watches the "stalled VA" row and pushes the VA to the
	 * in-guest scanner, so the pin lands on the next scanner pass
	 * instead of waiting out a full scan cadence. The hold itself is
	 * unchanged; this only shortens the window in which the entry sits
	 * op-pending (r377: a held H2D copy executed ~1.5 s late and read a
	 * staging page the client had since refilled with the next copy's
	 * bytes - the neighbor-data class).
	 */
	svc_log_stalled_va(va & ~(u64)(SEMA_PAGE_SIZE - 1));
	svc.op_tr_pending = 1;
	return -ENOENT;
}

/*
 * Does a destination address fall inside either 16 KB watch window
 * (sema_copy_dst / sema_copy_dst2)? The window is what makes the page-table
 * write chain observable: root PD, child tables and PTE pages all sit in
 * distinct pages a whole run apart.
 */
static bool svc_dst_watched(u64 dst)
{
	if (gsp_sema_copy_dst &&
	    dst >= (gsp_sema_copy_dst & ~0x3fffULL) &&
	    dst < (gsp_sema_copy_dst & ~0x3fffULL) + 0x4000)
		return true;
	if (gsp_sema_copy_dst2 &&
	    dst >= (gsp_sema_copy_dst2 & ~0x3fffULL) &&
	    dst < (gsp_sema_copy_dst2 & ~0x3fffULL) + 0x4000)
		return true;
	return false;
}

/*
 * COPYAUDIT shared budget (see the svc_copy comment for the contract):
 * every copy at/above SVC_COPY_AUDIT_MIN is logged once with want/done and
 * gets a first/last-16-bytes destination readback vs the written bytes
 * (COPY-MISMATCH). One budget covers every copy path in this file so a
 * whole cycle stays visible.
 */
#define SVC_COPY_AUDIT_MIN	(32u << 10)	/* >32 KB copies audited */
#define SVC_COPY_AUDIT_MAX	2048u		/* per-boot line budget */
#define SVC_CEAUDIT_MAX		4096u		/* per-boot CEAUDIT budget */
static u64 svc_copy_audit_n;
static u64 svc_ceaudit_n;

/* COPYAUDIT for a finished fill: log want/done and check the first 16
 * destination bytes against the repeated pattern. The readback uses the
 * accessor matching the aperture the fill wrote through. */
static void svc_fill_audit(struct nv_vgpu_device *vgpu, u64 va0, u64 addr,
			   u32 aperture, size_t total, const u8 *pat, u32 elem)
{
	u8 exp[16], got[16] = {0};
	size_t i;
	bool ok = false;

	if (total < SVC_COPY_AUDIT_MIN || svc_copy_audit_n >= SVC_COPY_AUDIT_MAX)
		return;
	/*
	 * The fill writes the 8-byte pattern group repeatedly (pat is the
	 * element zero-padded to 8 bytes), so the expectation mirrors that:
	 * byte i of the destination equals pat[i % 8].
	 */
	for (i = 0; i < sizeof(exp); i++)
		exp[i] = pat[i % 8];
	if (aperture == CE_APERTURE_VID) {
		u8 *base = vgpu->bars[1].vaddr;

		if (base && addr + sizeof(got) <= svc_fb_shadow_size(vgpu)) {
			memcpy(got, base + addr, sizeof(got));
			ok = true;
		}
	} else if (!svc_read(vgpu, addr, got, sizeof(got))) {
		ok = true;
	}
	svc_copy_audit_n++;
	pr_info("vgsp: COPYAUDIT path=sema-fill va=0x%llx len=0x%llx done=0x%llx\n",
		va0, (u64)total, (u64)total);
	if (ok && memcmp(exp, got, sizeof(exp)))
		pr_info_ratelimited("vgsp: COPY-MISMATCH va=0x%llx off=0x0 path=sema-fill want=%*phN got=%*phN\n",
				    va0, 16, exp, 16, got);
}

/*
 * Write `count` elements of `value` (element size `elem`) starting at
 * `addr`, in vidmem or guest RAM depending on the aperture DST_TYPE
 * selected. Returns 0 on success.
 */
static void svc_ledger_store(u64 va, u64 pa, u32 ap);	/* R2 ledger, defined below */
static int svc_ledger_lookup(u64 va, u64 *pa, u32 *ap);	/* R2 ledger, defined below */
static void svc_ledger_clear(void);	/* STALLFREE: cap-and-degrade reset */

/*
 * r384 (the guest boot-corruption lottery, root-caused 2026-10-20):
 * page-table pages of the guest kernel's direct map were found ZEROED
 * (two adjacent 4 KiB PTE pages at gpa 0x12d3c2000/0x3000 => two 2 MiB
 * holes in the guest physmap, kernel objects inside them unreachable,
 * multi-oops panic). The only emulation writers of page-sized ZERO runs
 * are the virtual FILL executor (svc_fill / CE memsets), whose large
 * >= SVC_VAS_FLOOR destinations resolve through the walk/scan when no
 * pin and no ledger answer exists - and that resolver is demonstrably
 * non-deterministic (four executions of the same 8 KiB engine-window
 * clear resolved to four different guest pages, all refused by the
 * below-floor guard).
 *
 * Two nets, mirroring the m169/r378 copy guards:
 *  1. svc_fill_guard_hold(): a LARGE (>= 64 KiB) virtual fill whose only
 *     authority is the walk/scan (no pin, no ledger) is held through a
 *     short bounded window and its VA pushed to the pin-demand channel
 *     (the userspace pin stream injects the guest-pagemap truth), so the
 *     retried decode resolves through a real pin. Fail-open after the
 *     bound with the historical behaviour, like the copy guard.
 *  2. svc_fill_target_is_pt(): a ZERO fill about to land in guest RAM on
 *     a page whose first 64 qwords are all PTE-shaped (present, NX,
 *     physical address in range) is REFUSED loudly. A page table page is
 *     never a legitimate zero-fill destination; this directly blocks the
 *     observed corruption shape even when some other resolver approved
 *     the target. Pin-backed resolutions are exempt (the guest's own
 *     pagemap is truth - if it says the VA maps the page, obey it).
 */
unsigned gsp_sema_fill_guard_ms = 800;
bool gsp_sema_fill_guard = true;
#define SVC_FILL_GUARD_SLOTS	16
static struct {
	u64		va_page;
	unsigned long	first;
} svc_fill_guard[SVC_FILL_GUARD_SLOTS];
static u32 svc_fill_guard_next;
static u32 svc_fill_held;
static u32 svc_fill_pt_refused;
static u32 svc_fill_exec_log;	/* r384 FILL-EXEC witness budget */

/* true = the guard may hold this fill; false = fail-open, run it. */
static bool svc_fill_guard_hold(u64 va)
{
	u64 page = va & ~(u64)(SEMA_PAGE_SIZE - 1);
	unsigned long now = jiffies;
	u32 i, slot = SVC_FILL_GUARD_SLOTS;

	for (i = 0; i < SVC_FILL_GUARD_SLOTS; i++) {
		if (svc_fill_guard[i].va_page == page) {
			if (time_before(now, svc_fill_guard[i].first +
					msecs_to_jiffies(
						gsp_sema_fill_guard_ms)))
				return true;
			if (svc_fill_guard[i].first) {
				svc_fill_guard[i].first = 0;
				pr_info("sema-svc: fill guard released without a pin va=0x%llx (using the walk translation)\n",
					page);
			}
			return false;
		}
		if (!svc_fill_guard[i].va_page)
			slot = i;
	}
	if (slot == SVC_FILL_GUARD_SLOTS)
		slot = svc_fill_guard_next++ % SVC_FILL_GUARD_SLOTS;
	svc_fill_guard[slot].va_page = page;
	svc_fill_guard[slot].first = now;
	return true;
}

/*
 * A guest-kernel page table page: the first SVC_PT_SCAN qwords are all
 * present PTEs (bit 0), non-executable (bit 63 - kernel data mappings),
 * with a physical address inside the 34-bit guest range. Random payload
 * qwords pass all three conditions with probability far below the 75%
 * threshold at SVC_PT_SCAN=64; a genuine table passes at 100%.
 */
#define SVC_PT_SCAN	64u
#define SVC_PT_MIN	48u
static bool svc_fill_target_is_pt(struct nv_vgpu_device *vgpu, u64 addr)
{
	u64 ents[SVC_PT_SCAN];
	u32 i, hits = 0;

	if (addr & (SEMA_PAGE_SIZE - 1))
		return false;	/* only a page-aligned table shape */
	if (svc_read(vgpu, addr, ents, sizeof(ents)))
		return false;
	for (i = 0; i < SVC_PT_SCAN; i++) {
		u64 e = ents[i];

		if (!(e & 1ull))
			continue;
		if (!(e & (1ull << 63)))
			continue;
		if ((e & 0x000ffffffffff000ull) == 0)
			continue;
		if ((e & 0x000ffffffffff000ull) >= (1ull << 34))
			continue;
		hits++;
	}
	return hits >= SVC_PT_MIN;
}

/*
 * r391 per-page destination resolution for a VIRTUAL fill (the r390
 * guest-panic class). A device VA's pages are independent guest allocations
 * - the pin stream shows split runs (va=0x7c36c7400000 -> 29 pages at
 * 0x131b63000, the next run at 0x131a80000) - so resolving only the fill's
 * first page and writing `total` bytes contiguously past it writes over
 * whatever memory follows the first run. On r390 a 383620-byte zero fill
 * did exactly that: the contiguous write covered the guest kernel's
 * page-table pages (0x131ba1000/0x131ba2000/0x131bab000), the direct map
 * grew holes, and the guest died with "Fatal exception in interrupt"
 * (unmap_page_range / cpuacct / psi faults). svc_copy has always translated
 * virtual operands per 4 KB page; the fill must do the same.
 *
 * Authority order mirrors the top-level resolution (and svc_copy's per-page
 * dst): a fresh pin (guest pagemap truth) wins and repairs the landing
 * table, then the landing table (the page a previous write of this VA
 * landed on), then the resolver chain. A page with no resolution returns
 * -ENOENT: the caller fails the fill loudly instead of writing through a
 * contiguous guess.
 */
static int svc_fill_dst_page_pa(struct nv_vgpu_device *vgpu, u64 va,
				u64 *pa_out, u32 *ap_out, u32 *prov_out)
{
	u64 page = va & ~(u64)(SEMA_PAGE_SIZE - 1);
	u64 pa = 0, lpa = 0;
	u32 aper = 0, lap = 0;

	if (!svc_pin_lookup_any(page, &pa, &aper)) {
		*prov_out = 1;
		if (!svc_ledger_lookup(page, &lpa, &lap) &&
		    (((lpa & ~(u64)(SEMA_PAGE_SIZE - 1)) != page) ||
		     (u32)lap != (u32)aper)) {
			svc_ledger_pin_repairs++;
			if (svc_ledger_pin_repairs <= 32)
				pr_info("sema-ledger: PIN-WINS fill-page va=0x%llx ledger=0x%llx/%u pin=0x%llx/%u\n",
					page,
					lpa & ~(u64)(SEMA_PAGE_SIZE - 1),
					lap, pa, aper);
			svc_ledger_store(page, pa, aper);
		}
		*pa_out = pa;
		*ap_out = aper;
		return 0;
	}
	if (!svc_ledger_lookup(page, &pa, &aper)) {
		*prov_out = 2;
		*pa_out = pa;
		*ap_out = aper;
		return 0;
	}
	if (!svc_op_translate(vgpu, page, &pa, &aper)) {
		*prov_out = 3;
		*pa_out = pa;
		*ap_out = aper;
		return 0;
	}
	return -ENOENT;
}

static int svc_fill_1d(struct nv_vgpu_device *vgpu, u64 addr, u64 value,
		       u32 elem, u32 count, u32 phys, u32 aperture,
		       u64 *done_out);
static int svc_copy_1d(struct nv_vgpu_device *vgpu, u64 dst, u64 src,
		       size_t total, u32 dst_phys, u32 dst_aperture,
		       u32 src_phys, u32 src_aperture, u64 *done_out,
		       u32 owner_ch, u32 owner_idx, u64 owner_hash);

/*
 * r402 row-wise wrapper: a 2D (pitched) fill runs the 1D fill once per
 * row with the destination advancing by dpitch. Each row keeps the whole
 * per-page resolution, ledger-store and guard machinery of the 1D path
 * (no new resolution semantics), and a failed row's retry simply re-runs
 * the already-written rows with the same pattern - idempotent for fills.
 */
static int svc_fill(struct nv_vgpu_device *vgpu, u64 addr, u64 value, u32 elem,
		    u32 count, u32 phys, u32 aperture, u64 *done_out,
		    u32 rows, u32 dpitch)
{
	if (rows > 1 && dpitch) {
		u64 done = 0;
		int rc = 0;
		u32 r;

		for (r = 0; r < rows; r++) {
			u64 row_done = 0;

			rc = svc_fill_1d(vgpu, addr + (u64)r * dpitch,
					 value, elem, count, phys, aperture,
					 &row_done);
			done += row_done;
			if (rc)
				break;
		}
		if (done_out)
			*done_out = done;
		return rc;
	}
	return svc_fill_1d(vgpu, addr, value, elem, count, phys, aperture,
			   done_out);
}

static int svc_fill_1d(struct nv_vgpu_device *vgpu, u64 addr, u64 value, u32 elem,
		       u32 count, u32 phys, u32 aperture, u64 *done_out)
{
	u8 pat[8];
	u8 bounce[256];
	size_t total = (size_t)elem * count;
	size_t o;
	bool shadow = false;
	u64 va0 = addr;		/* original destination VA (fills, C2) */

	if (done_out)
		*done_out = 0;
	if (elem != 1 && elem != 2 && elem != 4 && elem != 8)
		return -EINVAL;
	if (!count || total > (256ULL << 20))
		return -EINVAL;

	memset(pat, 0, sizeof(pat));
	memcpy(pat, &value, elem);

	if (!phys) {
		/* Virtual destination: the VA shadow first (its pages stay
		 * authoritative), then a live pin (the guest's newest
		 * statement - r372: a re-pinned VA must not be written
		 * through a stale landing), then the unified landing table
		 * (the page a previous write of this VA landed on - always
		 * the authoritative location of the content), then the
		 * pinned map and the VA->PA map. */
		u64 pa;
		u32 aper;
		u32 prov = 0;	/* r384: 1 pin, 2 ledger, 3 walk/scan */

		/*
		 * r584: a VID-aperture fill whose destination is a vidmem
		 * WINDOW VA (the guest's 0x2xxxxxxxx family) is offset-
		 * mapped by construction: VA - SVC_VIDMEM_VA_BASE is the
		 * FB offset into the emulated BAR1 shadow (the svc_lookup
		 * window convention; see also the 0x200080000 rationale at
		 * SVC_VIDMEM_VA_BASE). The generic chain below (pin ->
		 * ledger -> translate) answered SYS for the r583 boot's CE
		 * channel-setup fill to 0x204820000 (a stale landing), the
		 * r369 below-floor guard refused it, the fill never ran,
		 * and its DSTPEND note stalled GR launches to the fail-
		 * closed cap. Window VAs resolve structurally - no guest
		 * page table can express an "engineering window" offset.
		 */
		if (aperture == CE_APERTURE_VID &&
		    va0 >= SVC_VIDMEM_VA_BASE &&
		    va0 - SVC_VIDMEM_VA_BASE + total <=
			    svc_fb_shadow_size(vgpu)) {
			addr = va0 - SVC_VIDMEM_VA_BASE;
			/* aperture stays CE_APERTURE_VID: the whole-range
			 * contiguity block below writes it into the shadow */
			prov = 4;	/* structural window convention */
			if (svc_lowfill_log < 64) {
				svc_lowfill_log++;
				pr_info("sema-lowfill-window va=0x%llx -> fb offset 0x%llx (vidmem window convention) elem=%u count=%u value=0x%llx\n",
					va0, addr, elem, count, value);
			}
		} else if (svc_vas_has(addr)) {
			shadow = true;
		} else if (!svc_pin_lookup_any(addr, &pa, &aper)) {
			u64 lpa = 0;
			u32 lap = 0;

			prov = 1;
			/*
			 * r372 pin-wins: repair the landing table when it
			 * still names the pre-re-pin page, so every later
			 * reader follows the pin too.
			 */
			if (!svc_ledger_lookup(addr, &lpa, &lap) &&
			    (((lpa & ~(u64)(SEMA_PAGE_SIZE - 1)) !=
			      (pa & ~(u64)(SEMA_PAGE_SIZE - 1))) ||
			     (u32)lap != (u32)aper)) {
				svc_ledger_pin_repairs++;
				if (svc_ledger_pin_repairs <= 32)
					pr_info("sema-ledger: PIN-WINS fill-dst va=0x%llx ledger=0x%llx/%u pin=0x%llx/%u\n",
						addr,
						lpa & ~(u64)(SEMA_PAGE_SIZE - 1),
						lap, pa, aper);
				svc_ledger_store(addr,
						 pa & ~(u64)(SEMA_PAGE_SIZE - 1),
						 aper);
			}
			addr = pa;
			aperture = (aper == SVC_APERTURE_FB) ?
				CE_APERTURE_VID : CE_APERTURE_SYS;
		} else if (!svc_ledger_lookup(addr, &pa, &aper)) {
			prov = 2;
			addr = pa;
			aperture = (aper == SVC_APERTURE_FB) ?
				CE_APERTURE_VID : CE_APERTURE_SYS;
		} else if (svc_op_translate(vgpu, addr, &pa, &aper)) {
			if (!svc_vas_can_shadow(addr))
				return -ENOENT;
			shadow = true;
			svc.vas_shadowed++;
		} else {
			prov = 3;
			addr = pa;
			aperture = aper;
		}
		/*
		 * r365b LOWFILL-WIT: a below-floor virtual fill (the guest's
		 * vidmem-window page-table writes) is a corruption risk: its
		 * resolution must be proven before the op is allowed to run
		 * (r365: 16-byte and 32 KB zero fills landed in guest RAM and
		 * killed the guest kernel). Log every resolution bounded.
		 */
		if (va0 < SVC_VAS_FLOOR && svc_lowfill_log < 64) {
			svc_lowfill_log++;
			pr_info("sema-lowfill: va=0x%llx shadow=%d resolved=0x%llx ap=%u elem=%u count=%u value=0x%llx\n",
				va0, shadow, addr, aperture, elem, count,
				value);
		}
		/*
		 * r369: a below-floor fill may ONLY land in vidmem. The
		 * 0x204020000 engine-window clear resolved to a DIFFERENT
		 * guest-RAM page on every execution (9 runs, 9 pages) and
		 * the guest died with its task_struct corrupted (gmain NULL
		 * deref in __fdget) - each wrong resolution zeroed 8 KB of
		 * guest kernel memory. Vidmem resolutions (the page-table
		 * region, ap=VID) are the emulation's own shadow and stay
		 * allowed; a SYS resolution for a window VA is refused and
		 * logged loudly.
		 */
		if (va0 < SVC_VAS_FLOOR && !shadow &&
		    aperture != CE_APERTURE_VID) {
			pr_err_ratelimited("vgsp-sema: LOWFILL-REFUSED va=0x%llx pa=0x%llx ap=%u elem=%u count=%u (below-floor fill resolved outside vidmem)\n",
					   va0, addr, aperture, elem, count);
			return -ENOENT;
		}
		/*
		 * r384 net 1 (pin-demand hold for unproven large fills): a
		 * >= 64 KiB virtual fill whose only authority is the
		 * walk/scan resolver (no pin, no landing-table entry) AND
		 * which would land in GUEST RAM (SYS aperture) is the class
		 * that zeroed the guest's page-table pages (see the guard
		 * commentary above svc_fill_guard_hold). Demand the VA
		 * through the pin channel and hold the op through a short
		 * bounded window so the retried decode resolves through the
		 * guest's own pagemap; fail open with the historical
		 * behaviour after the bound. Vidmem-shadow resolutions are
		 * the emulation's own memory and stay immediate.
		 */
		if (gsp_sema_fill_guard && va0 >= SVC_VAS_FLOOR && !shadow &&
		    total >= (64u << 10) && prov >= 3 &&
		    aperture == CE_APERTURE_SYS) {
			svc_log_stalled_va(va0);
			if (svc_fill_guard_hold(va0)) {
				svc_fill_held++;
				if (svc_fill_held <= 32)
					pr_info("sema-svc: FILL-HOLD va=0x%llx resolved=0x%llx ap=%u total=%zu value=0x%llx (unproven large fill; pin demanded)\n",
						va0, addr, aperture, total,
						value);
				return -ENOENT;
			}
		}
		/*
		 * r384 net 2 (page-table-shape refusal): a ZERO fill about
		 * to land in guest RAM on a page whose first 64 qwords are
		 * all present+NX+in-range PTEs is refused loudly - a page
		 * table page is never a legitimate zero-fill destination.
		 * This blocks the observed corruption shape (two adjacent
		 * PTE pages zeroed => two 2 MiB holes in the guest physmap)
		 * even when some other resolver approved the target, and
		 * irrespective of how wrong the resolution is. Pin-backed
		 * resolutions are exempt: the guest's own pagemap is truth
		 * there.
		 */
		if (gsp_sema_fill_guard && va0 >= SVC_VAS_FLOOR && !shadow &&
		    value == 0 && total >= SEMA_PAGE_SIZE &&
		    aperture == CE_APERTURE_SYS && prov != 1 &&
		    svc_fill_target_is_pt(vgpu, addr)) {
			svc_fill_pt_refused++;
			if (svc_fill_pt_refused <= 32)
				pr_err("vgsp-sema: FILL-PT-REFUSED va=0x%llx pa=0x%llx prov=%u total=%zu (zero fill target is a page table)\n",
				       va0, addr, prov, total);
			svc_log_stalled_va(va0);
			return -ENOENT;
		}
		/*
		 * r384 witness: where every >= 4 KiB virtual fill actually
		 * lands (va, pa, aperture, resolution provenance, pattern) -
		 * the decisive line for the boot-corruption forensics (the
		 * large zero fills were invisible until now). Bounded.
		 */
		if (va0 >= SVC_VAS_FLOOR && !shadow &&
		    total >= SEMA_PAGE_SIZE && svc_fill_exec_log < 64) {
			svc_fill_exec_log++;
			pr_info("sema-svc: FILL-EXEC va=0x%llx pa=0x%llx ap=%u prov=%u total=%zu value=0x%llx\n",
				va0, addr, aperture, prov, total, value);
		}
	}

	if (gsp_sema_dbg && !shadow && svc_dst_watched(addr) &&
	    svc.copy_dst_log < 192) {
		u8 pb[8];

		memset(pb, 0, sizeof(pb));
		memcpy(pb, pat, sizeof(pb));
		svc.copy_dst_log++;
		pr_info("sema-copy-dst: FILL dst=0x%llx off=0x%llx total=%zu elem=%u count=%u value=0x%llx prov=%u pat=%*phN h=0x%x\n",
			addr, addr & 0xfffULL, total, elem, count, value,
			svc.op_tr_src, elem, pb, svc.cur_ch);
	}

	if (shadow) {
		int rc = svc_vas_fill(addr, pat, elem, total);

		if (!rc && done_out)
			*done_out = (u64)total;
		return rc;
	}

	/*
	 * C2 (data class) + m180 unification: a large virtual fill is a
	 * write/read pair with the memset's readers like any H2D copy -
	 * record its landing pages so the engine fill and the D2H read of
	 * this VA use exactly the page the fill wrote. Only the VID
	 * (shadow) case is contiguous; a SYS landing is recorded per page
	 * in the loop below (r391: the contiguous `addr + po` store also
	 * poisoned the table with pages the fill never wrote).
	 */
	if (!phys && !shadow && va0 >= SVC_VAS_FLOOR &&
	    total >= (64u << 10) && aperture == CE_APERTURE_VID) {
		u64 po;

		for (po = 0; po < total; po += SEMA_PAGE_SIZE)
			svc_ledger_store(va0 + po, addr + po,
					 SVC_APERTURE_FB);
	}

	/*
	 * r391: a virtual device destination is translated per 4 KB page
	 * (see svc_fill_dst_page_pa) - never written through the first
	 * page's PA contiguously. The whole-range shadow write below only
	 * applies to a resolution that is contiguous by construction.
	 */
	if (aperture == CE_APERTURE_VID &&
	    !(va0 >= SVC_VAS_FLOOR && !phys && !shadow)) {
		u8 *base = vgpu->bars[1].vaddr;
		size_t size = svc_fb_shadow_size(vgpu);

		if (!base || addr + total > size)
			return -EINVAL;
		for (o = 0; o + 8 <= total; o += 8)
			memcpy(base + addr + o, pat, 8);
		if (o < total)
			memcpy(base + addr + o, pat, total - o);
		if (done_out)
			*done_out = (u64)total;
		svc_fill_audit(vgpu, va0, addr, aperture, total, pat, elem);
		return 0;
	}

	/* System memory: repeat the element through a bounce buffer. */
	for (o = 0; o < total; ) {
		size_t chunk = total - o;
		size_t i;
		u64 wpa = addr;
		u32 wap = aperture;
		bool per_page = !phys && !shadow && va0 >= SVC_VAS_FLOOR;

		if (chunk > sizeof(bounce))
			chunk = sizeof(bounce);
		/*
		 * r391: resolve THIS page's own landing (see
		 * svc_fill_dst_page_pa) and clamp the chunk to the page
		 * boundary - a virtual VA's pages are independent guest
		 * allocations and must never be written through the first
		 * page's PA contiguously.
		 */
		if (per_page) {
			u32 off = (u32)((va0 + o) & (SEMA_PAGE_SIZE - 1));
			u64 ppa = 0;
			u32 pap = 0, prov = 0;
			int prc;

			chunk = min_t(size_t, chunk, SEMA_PAGE_SIZE - off);
			prc = svc_fill_dst_page_pa(vgpu, va0 + o, &ppa,
						   &pap, &prov);
			if (prc) {
				if (done_out)
					*done_out = (u64)o;
				/*
				 * r391: demand the exact page through the pin
				 * channel (the userspace stream pushes this VA
				 * to the in-guest scanner) and hold the fill
				 * for a bounded retry - never write through a
				 * contiguous guess past a missing page.
				 */
				svc_log_stalled_va((va0 + o) &
						   ~(u64)(SEMA_PAGE_SIZE - 1));
				pr_err_ratelimited("vgsp: FILL-TRUNC va=0x%llx want=0x%llx done=0x%llx path=sema-fill (page 0x%llx unresolved)\n",
						   va0, (u64)total, (u64)o,
						   (va0 + o) &
						   ~(u64)(SEMA_PAGE_SIZE - 1));
				return -ENOENT;
			}
			wap = (pap == SVC_APERTURE_FB) ?
				CE_APERTURE_VID : CE_APERTURE_SYS;
			wpa = (ppa & ~(u64)(SEMA_PAGE_SIZE - 1)) + off;
			/*
			 * r391 net: the r384 page-table-shape refusal
			 * applied to EVERY page of a virtual zero fill.
			 * The r390 fill's first page was the client's
			 * buffer, the later pages were the guest's PTE
			 * pages - the first-page-only check could not see
			 * them. A page-table-shaped guest-RAM page is never
			 * a legitimate zero-fill target: skip it loudly
			 * instead of zeroing it. Pin-backed resolutions
			 * are exempt (the guest's pagemap is truth there).
			 */
			if (wap == CE_APERTURE_SYS && value == 0 && prov != 1 &&
			    svc_fill_target_is_pt(vgpu,
						  wpa & ~(u64)(SEMA_PAGE_SIZE - 1))) {
				svc_fill_pt_refused++;
				if (svc_fill_pt_refused <= 32)
					pr_err("vgsp-sema: FILL-PT-REFUSED va=0x%llx pa=0x%llx prov=%u total=%zu (zero fill page is a page table; page skipped)\n",
					       va0 + o, wpa, prov, total);
				o += chunk;
				continue;
			}
		}
		for (i = 0; i + 8 <= chunk; i += 8)
			memcpy(bounce + i, pat, 8);
		if (i < chunk)
			memcpy(bounce + i, pat, chunk - i);
		if (wap == CE_APERTURE_VID) {
			u8 *base = vgpu->bars[1].vaddr;
			size_t size = svc_fb_shadow_size(vgpu);

			if (!base || wpa + chunk > size) {
				if (done_out)
					*done_out = (u64)o;
				return -EINVAL;
			}
			memcpy(base + wpa, bounce, chunk);
		} else if (svc_write(vgpu, wpa, bounce, chunk)) {
			if (done_out)
				*done_out = (u64)o;
			if (total >= SVC_COPY_AUDIT_MIN)
				pr_err_ratelimited("vgsp: COPY-TRUNC va=0x%llx want=0x%llx done=0x%llx path=sema-fill rc=%d\n",
						   va0, (u64)total, (u64)o, -EIO);
			return -EIO;
		}
		/*
		 * r391: record this page's landing (the readers follow the
		 * table) - SYS and VID alike, exactly like the copy path.
		 */
		if (per_page)
			svc_ledger_store(va0 + o,
					 wpa & ~(u64)(SEMA_PAGE_SIZE - 1),
					 (wap == CE_APERTURE_VID) ?
					 SVC_APERTURE_FB : SVC_APERTURE_SYS);
		o += chunk;
	}
	if (done_out)
		*done_out = (u64)total;
	svc_fill_audit(vgpu, va0, addr, aperture, total, pat, elem);
	return 0;
}

/*
 * P6b wave-1 guest-forwarding candidate: the FIRST linear CE copy in the
 * decoded push whose operands the software path resolved successfully.
 * Captured by svc_copy() while the push's work runs, so the candidate is
 * exactly the copy the software path executed; one capture per decode pass,
 * consumed by svc_fwd_request() on the same service thread. Each operand
 * records its aperture kind and the resolver's page/offset: SYS holds a
 * page-aligned guest GPA, VID holds a page-aligned byte offset into the
 * emulated BAR1 vidmem shadow. The work item later turns a SYS operand into
 * an HPA through the guest-RAM backing file and a VID operand into an HPA
 * through the vmalloc backing of the shadow; no address is ever guessed.
 * Service-thread only, like the rest of the pump state.
 *
 * P6b wave 2: `skipped` records that the software copy was not run for this
 * capture because the hardware-primary path is armed to make the real engine
 * author the data. It is only ever set on a decode pass whose releases are
 * deferred through the wave-1.5 hold (or fall back to one service-thread
 * software copy); a skipped candidate is copied exactly once later by
 * svc_fwd_soft_copy() when the hardware does not deliver.
 */
struct svc_fwd_cand {
	bool valid;
	bool skipped;	/* P6b wave 2: software copy withheld */
	u8 src_kind;	/* SVC_APERTURE_SYS (GPA) / SVC_APERTURE_FB (shadow) */
	u8 dst_kind;
	u64 src_page, dst_page;	/* resolver page: GPA / shadow byte offset */
	u32 src_off, dst_off;	/* in-page offsets */
	u32 bytes;
};

static struct svc_fwd_cand svc_fwd_cand;

/*
 * GR (compute) forwarding candidate (gsp_phys_gr_forward=1 only). When a GR
 * channel decodes a completed 64-word inline QMD, the launch is captured here
 * instead of being handed straight to the host CUDA bridge: the QMD words, its
 * device VA, the push identity, the newest GRCE inline-write records and the
 * QMD fields the bridge decodes (release0, parameter bank, program, pointer
 * pairs). svc_fwd_request() consumes the capture on the same service thread:
 * it queues a physical GR submission, or falls back to the bridge (when
 * enabled) and then the unchanged software release path. `offered` is the
 * exactly-once latch: a capture is consumed at most once, and a rewind replay
 * never re-captures because the QMD gate skips replay passes. Service-thread
 * only, like every other decode/pump state.
 */
#define SVC_GR_QMD_WORDS	64
#define SVC_GR_INLINE_MAX	8
#define SVC_GR_INLINE_BYTES	64
#define SVC_GR_POINTER_MAX	8
#define SVC_GR_PAGES_MAX	16
/*
 * relfix PART 3 (fill candidate superset): maximum distinct candidate pages
 * per collection pass. Raised from 16 because the full-page scans added
 * below (aligned with the rewrite's own whole-page scan) can legitimately
 * carry more pointer-shaped words than the argument region alone; the old
 * cap silently dropped the extra words, which then resurfaced as RELOC-GAP
 * at rewrite time. It remains a hard bound with the historical silent-drop
 * semantics beyond it (n_cand is logged in the fill summary).
 */
#define SVC_GR_CAND_MAX		24u
/*
 * m99: guest data identity-map capacity. The forwarded kernel's global data
 * pages (discovered by scanning the param/const-0 page for device VAs) are
 * resolved on the service thread and relocated into the engine-visible
 * region. B-2: 32K records = 2x the grown region's 16384 pages of headroom,
 * so the hand-off array is never the binding limit.
 */
#define SVC_GR_DATA_MAX		32768
#define SVC_GR_PUSH_WORDS	256
#define SVC_GR_QMD_WORD_NONE	0xffffffffu
/* svc_gr_cand.rel_flags bits (decoded from qmd[24] and qmd[4]). */
#define SVC_GR_REL_REDUCTION	0x1u
#define SVC_GR_REL_ONE_WORD	0x2u
#define SVC_GR_REL_ENABLE	0x4u

struct svc_gr_inline {
	u64 dst_va;
	u32 len;
	u8 data[SVC_GR_INLINE_BYTES];
};

/* One resolved launch page carried in the request/backend hand-off. */
struct svc_gr_page {
	u64 va;		/* guest VA, page aligned */
	u64 pa;		/* guest PA, page aligned (0 = unresolved) */
	u8 ap;		/* SVC_APERTURE_* of pa, 0 when pa = 0 */
	u32 qmd_word;	/* QMD pointer pair word index, or NONE */
};

/* m99: one guest data page resolved on the service thread (VA -> guest PA). */
struct svc_gr_data {
	u64 va;		/* guest VA, page aligned */
	u64 pa;		/* guest PA, page aligned (0 = unresolved) */
	u64 reloc_va;	/* m102: server-managed VA the page maps to */
	u8 ap;		/* SVC_APERTURE_* of pa */
	/*
	 * r632: the page is served from the VA shadow lane instead of a guest
	 * page (no resolver and no landing answered for it). The submit build
	 * hands the shadow page's host address to the bounce machinery - see
	 * the fill's shadow-serve branch and the r632 note there.
	 */
	u8 shadow;
};

/*
 * m102: guest window -> relocated window base. The server only installs
 * page-directory entries in its managed region (the golden VAS reserves
 * [0x100000000, 0x11fffffff), 256 x 2 MB windows); guest CUDA VAs are
 * client-managed and refused with 0x1f. Data pages are mapped in the
 * managed region at an affine-relocated VA and the pointers in the bank
 * pages are rewritten to match.
 */
#define SVC_GR_DATA_WINS_MAX	31
struct svc_gr_data_win {
	u64 va_base;		/* guest window base (2 MB aligned) */
	u64 reloc_base;		/* relocated window base */
};

struct svc_gr_cand_rec {
	bool valid;
	bool offered;		/* consumed by a request or a fallback */
	/*
	 * STALLFREE: exactly-once latch for the candidate's QMD completion
	 * release when the launch is consumed without ever being forwarded
	 * (a data-stall/busy/nocap hold fell through). Zeroed with the rest
	 * of the candidate at capture.
	 */
	bool rel_done;
	unsigned long captured_jiffies;	/* STALLFREE: capture stamp for the
					 * GR-STALL waited_ms accounting */
	u32 h_object;
	u64 push_va;
	u32 push_len;
	u64 push_hash;
	u32 push_n;		/* raw tail words kept in raw[] */
	u32 push_qmd_hdr;	/* raw[] offset of the 0x318 run header */
	u32 push_qmd_end;	/* raw[] offset just past that run */
	u32 raw[SVC_GR_PUSH_WORDS];
	u32 qmd[SVC_GR_QMD_WORDS];
	u64 qmd_dev_va;
	u32 n_inline;
	struct svc_gr_inline inline_recs[SVC_GR_INLINE_MAX];
	/* Decoded by svc_gr_qmd_decode(); mirrors gsp_cuda_bridge.c:745-759. */
	u64 prog_va;
	u64 param_va;
	u32 param_size;
	u64 rel_va;
	u32 rel_payload;
	u32 rel_flags;		/* bit0 reduction, bit1 one-word, bit2 enable */
	u32 n_pointer;
	u64 pointer_va[SVC_GR_POINTER_MAX];
	u32 pointer_word[SVC_GR_POINTER_MAX];	/* QMD word of the pair */
};

/*
 * fail4: the capture was a single slot; two concurrent launches (streams2's
 * vadd pair on two channels) overwrote each other's candidate while the
 * first was kept for a retry (the candidate-overwrite witness) and the
 * engines ran crossed parameters (c1 == a2+b2). Keep up to four candidates
 * side by side in a ring; the accessor macro addresses the current slot,
 * so every existing use keeps working on the selected candidate, and
 * capture/consume select the slot instead of clobbering it.
 */
#define SVC_GR_CAND_RING	4
static struct svc_gr_cand_rec svc_gr_cand_ring[SVC_GR_CAND_RING];
static u32 svc_gr_cand_pos;
#define svc_gr_cand (svc_gr_cand_ring[svc_gr_cand_pos])

/*
 * r613: is a GR forward owed for this device - a captured candidate that has
 * not been offered (submitted or refused) yet? The wait gate uses this to
 * distinguish "the acquire's release can never be installed by firmware
 * alone" from "the release is pending behind OUR OWN launch deferral": the
 * r612 streams2 capture gave up a D2H readback's acquire (0x20480ffe0 pay=4,
 * cur=2) at waited_ms=10333 while the vadd launches that author that
 * semaphore sat deferred by the CE watermark for the full 15 s cap - the
 * readback then ran BEFORE the kernels and the client read zeros
 * (bad=65534). While a forward is owed, the episode extends (bounded by
 * wait-hold + defer cap + margin) instead of failing open.
 */
static bool svc_gr_forward_pending(void)
{
	u32 i;

	for (i = 0; i < SVC_GR_CAND_RING; i++)
		if (svc_gr_cand_ring[i].valid &&
		    !svc_gr_cand_ring[i].offered)
			return true;
	return false;
}
/*
 * r383: push-VA history of recent captures, beyond the (four-slot)
 * candidate ring's lifetime. A replayed decode of a complete QMD asks
 * "has this launch ever been captured?"; the ring alone can have rotated
 * past it, and a wrong "no" would re-capture (and re-execute) an already
 * forwarded launch. Bounded, service thread only.
 */
#define SVC_GR_CAP_HIST		8
static u64 svc_gr_cap_hist[SVC_GR_CAP_HIST];
static u32 svc_gr_cap_hist_pos;

/*
 * r401: robust session-scoped "already captured" memory for the r383
 * replay-capture path. The 4-slot candidate ring + 8-VA history evicted a
 * real capture within ~12 later captures, so a true replay of an
 * already-forwarded launch (identical push VA and content) was
 * re-captured and re-executed: the r399 soak log shows the same nine
 * launch pushes re-submitted every ~10-11 s for minutes (idempotent
 * kernels survive it; accumulators would not). The open-addressed table
 * keeps the (push_va, push_hash) identity of every capture of the
 * session, so a true replay always classifies as "seen" (LAUNCH-SKIP,
 * exactly once) while a genuinely new push - even at the same VA with
 * the same entry words - is captured through the normal
 * `trusted && !replay` path and never consults this table. Cleared by
 * svc_session_flush (a new client's identical-payload pushes restart
 * their release counters, so a boot-scoped table would wrongly suppress
 * them). Service-thread only.
 */
#define SVC_GR_SEEN_SLOTS	2048
#define SVC_GR_SEEN_PROBE	8
static struct {
	u64	push_va;
	u64	hash;
} svc_gr_seen[SVC_GR_SEEN_SLOTS];
static u64 svc_gr_seen_stale;	/* probe-chain evictions (telemetry) */

static u32 svc_gr_seen_mix(u64 push_va, u64 hash)
{
	u64 k = push_va * 0x9E3779B97F4A7C15ULL;

	k ^= hash + 0x9E3779B97F4A7C15ULL + (k << 6) + (k >> 2);
	return (u32)(k % SVC_GR_SEEN_SLOTS);
}

static bool svc_gr_seen_lookup(u64 push_va, u64 hash)
{
	u32 i, base = svc_gr_seen_mix(push_va, hash);

	if (!push_va)
		return false;
	for (i = 0; i < SVC_GR_SEEN_PROBE; i++) {
		u32 k = (base + i) % SVC_GR_SEEN_SLOTS;

		if (!svc_gr_seen[k].push_va)
			return false;
		if (svc_gr_seen[k].push_va == push_va &&
		    svc_gr_seen[k].hash == hash)
			return true;
	}
	return false;
}

static void svc_gr_seen_store(u64 push_va, u64 hash)
{
	u32 i, base = svc_gr_seen_mix(push_va, hash);

	if (!push_va)
		return;
	for (i = 0; i < SVC_GR_SEEN_PROBE; i++) {
		u32 k = (base + i) % SVC_GR_SEEN_SLOTS;

		if (!svc_gr_seen[k].push_va ||
		    (svc_gr_seen[k].push_va == push_va &&
		     svc_gr_seen[k].hash == hash)) {
			svc_gr_seen[k].push_va = push_va;
			svc_gr_seen[k].hash = hash;
			return;
		}
	}
	/* Full probe chain: replace the tail (oldest-ish) entry. */
	svc_gr_seen_stale++;
	svc_gr_seen[(base + SVC_GR_SEEN_PROBE - 1) % SVC_GR_SEEN_SLOTS].push_va =
		push_va;
	svc_gr_seen[(base + SVC_GR_SEEN_PROBE - 1) % SVC_GR_SEEN_SLOTS].hash =
		hash;
}

static_assert(SVC_GR_QMD_WORDS == GSP_PHYS_GR_QMD_WORDS,
	      "the sema GR QMD word count must match the backend ABI");
static_assert(SVC_GR_PUSH_WORDS == GSP_PHYS_GR_RAW_WORDS,
	      "the sema raw push cap must match the backend ABI");
static_assert(SVC_GR_INLINE_MAX <= GSP_PHYS_GR_MAX_INLINE,
	      "the sema GR inline capture must fit the backend ABI");
static_assert(sizeof(struct svc_gr_inline) == 80 &&
	      offsetof(struct svc_gr_inline, data) == 12,
	      "the sema GR inline record must stay layout-compatible with the backend");
static_assert(sizeof(struct svc_gr_inline) == sizeof(struct gsp_bridge_inline) &&
	      offsetof(struct svc_gr_inline, dst_va) ==
		      offsetof(struct gsp_bridge_inline, dst_va) &&
	      offsetof(struct svc_gr_inline, len) ==
		      offsetof(struct gsp_bridge_inline, len) &&
	      offsetof(struct svc_gr_inline, data) ==
		      offsetof(struct gsp_bridge_inline, data),
	      "the sema GR inline record must be castable to the CUDA bridge record");
static_assert(sizeof(struct svc_gr_inline) ==
		      sizeof(struct gsp_phys_gr_inline) &&
	      offsetof(struct svc_gr_inline, dst_va) ==
		      offsetof(struct gsp_phys_gr_inline, dst_va) &&
	      offsetof(struct svc_gr_inline, len) ==
		      offsetof(struct gsp_phys_gr_inline, len) &&
	      offsetof(struct svc_gr_inline, data) ==
		      offsetof(struct gsp_phys_gr_inline, data),
	      "the sema GR inline record must be castable to the backend record");
static_assert(SVC_GR_PAGES_MAX == GSP_PHYS_GR_MAX_PAGES,
	      "the sema GR page list must match the backend ABI");
static_assert(sizeof(struct svc_gr_page) == 24,
	      "the sema GR page descriptor must stay {u64,u64,u8,u32} = 24 bytes");

static u64 svc_push_hash(const u8 *p, u32 len);

/* QMD field decode: the exact shape the host CUDA bridge uses. */
static void svc_gr_qmd_decode(struct svc_gr_cand_rec *c)
{
	const u32 *q = c->qmd;
	u32 i;

	c->rel_va = q[23] | ((u64)(q[24] & 0xff) << 32);
	c->rel_payload = q[25];
	c->rel_flags = 0;
	if ((q[24] >> 26) & 1u)
		c->rel_flags |= SVC_GR_REL_REDUCTION;
	if ((q[24] >> 31) & 1u)
		c->rel_flags |= SVC_GR_REL_ONE_WORD;
	if ((q[4] >> 10) & 1u)
		c->rel_flags |= SVC_GR_REL_ENABLE;
	c->param_va = q[32] | ((u64)(q[33] & 0x1ffff) << 32);
	c->param_size = (q[33] >> 19) << 4;
	c->prog_va = q[48] | ((u64)(q[49] & 0x1ffff) << 32);
	c->n_pointer = 0;
	/* Pointer-region candidates 34..47; 48/49 is the program pair. */
	for (i = 0; i < SVC_GR_POINTER_MAX - 1; i++) {
		u32 w = 34 + 2 * i;
		u64 va = q[w] | ((u64)(q[w + 1] & 0x1ffff) << 32);

		if (!va)
			continue;
		c->pointer_va[c->n_pointer] = va;
		c->pointer_word[c->n_pointer] = w;
		c->n_pointer++;
	}
}

/* Capture one completed QMD as the current GR forwarding candidate. */
static void svc_gr_cand_capture(struct svc_channel *ch,
				const struct svc_push_state *st,
				const struct gsp_bridge_inline *recs, u32 n_recs,
				const u8 *push, u32 push_len, u64 push_va)
{
	u32 i, n;

	/*
	 * C9 (GAP-2 A4): a capture over a still-valid candidate (never
	 * offered) destroys an unforwarded launch - the single-slot
	 * overwrite hazard. Bounded, unconditional (gsp_sema_dbg is defined
	 * later in the file and this site may not reference it).
	 */
	/*
	 * fail4: never overwrite a DIFFERENT launch's unconsumed candidate -
	 * move to a free ring slot instead (same-push re-captures still
	 * refresh in place).
	 */
	if (svc_gr_cand.valid && !svc_gr_cand.offered &&
	    svc_gr_cand.push_va != push_va) {
		u32 ri;

		for (ri = 1; ri < SVC_GR_CAND_RING; ri++) {
			u32 rp = (svc_gr_cand_pos + ri) % SVC_GR_CAND_RING;

			if (!svc_gr_cand_ring[rp].valid ||
			    svc_gr_cand_ring[rp].offered) {
				svc_gr_cand_pos = rp;
				break;
			}
		}
	}
	if (svc_gr_cand.valid && svc_cand_ovw_log < 64) {
		svc_cand_ovw_log++;
		pr_info("sema-gr: CAND-OVERWRITE old_h=0x%x old_push=0x%llx new_push=0x%llx\n",
			svc_gr_cand.h_object, svc_gr_cand.push_va, push_va);
	}
	memset(&svc_gr_cand, 0, sizeof(svc_gr_cand));
	svc_gr_cand.valid = true;
	svc_gr_cand.captured_jiffies = jiffies;
	svc_gr_cand.h_object = ch->h_object;
	svc_gr_cand.push_va = push_va;
	svc_gr_cand.push_len = push_len;
	/* r383: remember the identity beyond this ring slot's lifetime. */
	svc_gr_cap_hist[svc_gr_cap_hist_pos % SVC_GR_CAP_HIST] = push_va;
	svc_gr_cap_hist_pos++;
	if (push && push_len)
		svc_gr_cand.push_hash = svc_push_hash(push, push_len);
	/* r401: the session-wide exactly-once memory (survives ring rotation;
	 * see svc_gr_seen_lookup). */
	svc_gr_seen_store(push_va, svc_gr_cand.push_hash);
	if (push && push_len >= 4) {
		u32 total = push_len / 4;
		u32 n = total < SVC_GR_PUSH_WORDS ? total : SVC_GR_PUSH_WORDS;
		u32 base = total - n;
		u32 hdr = st->qmd_hdr / 4;
		u32 end = st->qmd_end / 4;

		memcpy(svc_gr_cand.raw, push + base * 4, n * 4);
		svc_gr_cand.push_n = n;
		if (end > hdr && hdr >= base && end - base <= n) {
			svc_gr_cand.push_qmd_hdr = hdr - base;
			svc_gr_cand.push_qmd_end = end - base;
		}
	}
	memcpy(svc_gr_cand.qmd, st->qmd, sizeof(svc_gr_cand.qmd));
	svc_gr_cand.qmd_dev_va = st->qmd_dev_va;
	n = n_recs < SVC_GR_INLINE_MAX ? n_recs : SVC_GR_INLINE_MAX;
	for (i = 0; i < n; i++) {
		svc_gr_cand.inline_recs[i].dst_va = recs[i].dst_va;
		svc_gr_cand.inline_recs[i].len =
			recs[i].len < SVC_GR_INLINE_BYTES ?
			recs[i].len : SVC_GR_INLINE_BYTES;
		memcpy(svc_gr_cand.inline_recs[i].data, recs[i].data,
		       svc_gr_cand.inline_recs[i].len);
	}
	svc_gr_cand.n_inline = n;
	svc_gr_qmd_decode(&svc_gr_cand);
	pr_info("sema-gr: launch captured h=0x%x push=0x%llx len=%u qmd=0x%llx prog=0x%llx param=0x%llx size=0x%x rel=0x%llx/%u flags=0x%x ptr=%u inline=%u\n",
		ch->h_object, push_va, push_len, st->qmd_dev_va,
		svc_gr_cand.prog_va, svc_gr_cand.param_va,
		svc_gr_cand.param_size, svc_gr_cand.rel_va,
		svc_gr_cand.rel_payload, svc_gr_cand.rel_flags,
		svc_gr_cand.n_pointer, svc_gr_cand.n_inline);
	if (push && push_len >= 16) {
		u32 n = push_len / 4;
		u32 i, j;

		if (n > 256)
			n = 256;
		for (i = 0; i < n; i += 16) {
			char buf[160];
			u32 o = 0;

			for (j = i; j < i + 16 && j < n; j++)
				o += scnprintf(buf + o, sizeof(buf) - o,
					       "%08x ",
					       get_unaligned_le32(push + j * 4));
			pr_info("sema-gr: push[%u]: %s\n", i, buf);
		}
	}
}

/*
 * Consume the current GR candidate without forwarding it: hand the launch to
 * the host CUDA bridge when that path is enabled, then clear the candidate.
 * Exactly-once via `offered`. Called on the service thread (capture/refusal)
 * or the work item (a failed physical submission uses the request copy).
 */
static void svc_gr_bridge_fallback(struct nv_vgpu_device *vgpu)
{
	u32 n;

	if (!svc_gr_cand.valid || svc_gr_cand.offered)
		return;
	svc_gr_cand.offered = true;
	if (gsp_cuda_bridge_enabled()) {
		n = svc_gr_cand.n_inline;
		if (n > GSP_BRIDGE_INLINE_MAX)
			n = GSP_BRIDGE_INLINE_MAX;
		gsp_cuda_bridge_launch(vgpu, svc_gr_cand.h_object,
				       svc_gr_cand.qmd,
				       svc_gr_cand.qmd_dev_va,
				       svc_gr_cand.push_va,
				       (const struct gsp_bridge_inline *)
					       svc_gr_cand.inline_recs, n);
		svc.fwd_gr_bridge++;
	}
	svc_gr_cand.valid = false;
}

/*
 * Should this decode pass's releases be recorded instead of applied inline?
 * A captured CE copy defers under the existing CE deferral parameter; a
 * captured GR launch defers whenever GR forwarding is armed (its channel
 * release must land only on the physical submission's success/failure edge).
 * Both still require the guest-memory path that makes any hardware
 * submission possible. Service-thread only, like the captures.
 */
static bool svc_fwd_defer_arm(void)
{
	if (!gsp_phys_guest_mem_enabled())
		return false;
	if (gsp_phys_gr_forward_enabled()) {
		u32 ri;

		for (ri = 0; ri < SVC_GR_CAND_RING; ri++)
			if (svc_gr_cand_ring[ri].valid &&
			    !svc_gr_cand_ring[ri].offered)
				return true;
	}
	return svc_fwd_cand.valid &&
	       gsp_phys_work_defer_release_enabled();
}


/*
 * P6b wave-1.5 deferred guest releases: every release group the current
 * decode pass decoded while a forwarding candidate was captured is recorded
 * here instead of being applied inline. The record carries exactly what the
 * three release sites need to re-run their apply body from the service thread
 * when the hardware copy finishes: the encoding kind, the 906f semaphore op /
 * LAUNCH pending flag, the LAUNCH one-shot increment claim, the release VA and
 * payload, the GPFIFO entry index, and the raw LAUNCH_DMA word. Reset with
 * svc_fwd_cand at the start of every decode pass; consumed by the pump on the
 * same service thread.
 */
#define SVC_FWD_REL_MAX		8
#define SVC_FWD_REL_906F	1
#define SVC_FWD_REL_REPORTSEM	2
#define SVC_FWD_REL_LAUNCH	3

struct svc_fwd_rel {
	u8	kind;		/* SVC_FWD_REL_* */
	u8	op;		/* 906f: host sem op / launch: pending flag */
	u8	inc_claimed;	/* launch: one-shot inc release claimed */
	/*
	 * P6c completion relay: the release target resolved once at record
	 * time by svc_fwd_relay_note() (only while gsp_phys_relay is on and
	 * every relay guard passes). tgt_page is a page-aligned GPA (SYS) or
	 * BAR1 shadow byte offset (FB); tgt_off is the in-page offset; a
	 * false tgt_ok means the record is software-applied and never
	 * relayed.
	 */
	u8	tgt_ok;
	u8	tgt_kind;	/* SVC_APERTURE_SYS / SVC_APERTURE_FB */
	u64	tgt_page;
	u32	tgt_off;
	u64	va;
	u32	payload;
	u32	entry_idx;
	u32	dma;		/* launch: raw LAUNCH_DMA word */
};

static struct svc_fwd_rel svc_fwd_rel[SVC_FWD_REL_MAX];
static u8 svc_fwd_rel_n;
/* True while the current decode pass actually deferred a release. */
static bool svc_fwd_defer_armed;

/*
 * r633: PARKED push-level release records for a GR launch whose entry was
 * HELD before it could be forwarded. The records above are per-decode state
 * (reset at the top of every svc_decode_stream); the two GR hold paths
 * (busy-defer hold, m150 data-stalled hold) break out of the entry loop
 * BEFORE the release block runs, so the entry's records would be lost at
 * the next decode - and the eventual forward (queued from the capture ring
 * in a later pass, which does not re-decode the entry) would engage the
 * release hold with whatever records that pass happens to carry (often
 * none, or another entry's), leaving the push's tracking release unapplied
 * and the client spinning in cudaDeviceSynchronize forever (the r632 mail
 * MALLOC hang: push release 0x20480fff0 pay=112 never landed while the
 * client's word stayed at 111). Park keyed by (vgpu, channel, push VA);
 * restored into svc_fwd_rel[] by svc_gr_request when the launch is finally
 * queued, so the pump's hold-engage holds exactly the queued push's
 * records; delivered inline by the paths that consume a capture without a
 * forward. Service-thread only.
 */
#define SVC_GRPARK_SLOTS	8
static struct svc_grpark {
	struct nv_vgpu_device *vgpu;
	u32 h_object;
	u64 push_va;
	u8 n;
	struct svc_fwd_rel rel[SVC_FWD_REL_MAX];
} svc_grpark[SVC_GRPARK_SLOTS];
static u32 svc_grpark_pos;

static void svc_grpark_put(struct nv_vgpu_device *vgpu, u32 h_object,
			   u64 push_va, const struct svc_fwd_rel *rel, u8 n)
{
	u32 i, slot = ~0u;

	if (!vgpu || !push_va || !rel || !n)
		return;
	if (n > SVC_FWD_REL_MAX)
		n = SVC_FWD_REL_MAX;
	for (i = 0; i < SVC_GRPARK_SLOTS; i++) {
		if (svc_grpark[i].vgpu == vgpu &&
		    svc_grpark[i].h_object == h_object &&
		    svc_grpark[i].push_va == push_va) {
			slot = i;
			break;
		}
		if (slot == ~0u && !svc_grpark[i].push_va)
			slot = i;
	}
	if (slot == ~0u)
		slot = svc_grpark_pos++ % SVC_GRPARK_SLOTS;
	svc_grpark[slot].vgpu = vgpu;
	svc_grpark[slot].h_object = h_object;
	svc_grpark[slot].push_va = push_va;
	svc_grpark[slot].n = n;
	memcpy(svc_grpark[slot].rel, rel,
	       sizeof(svc_grpark[slot].rel));
}

static bool svc_grpark_get(struct nv_vgpu_device *vgpu, u32 h_object,
			   u64 push_va, struct svc_fwd_rel *out, u8 *n)
{
	u32 i;

	for (i = 0; i < SVC_GRPARK_SLOTS; i++) {
		if (svc_grpark[i].vgpu == vgpu &&
		    svc_grpark[i].h_object == h_object &&
		    svc_grpark[i].push_va == push_va) {
			if (out)
				memcpy(out, svc_grpark[i].rel,
				       sizeof(svc_grpark[i].rel));
			if (n)
				*n = svc_grpark[i].n;
			return true;
		}
	}
	return false;
}

static void svc_grpark_drop(struct nv_vgpu_device *vgpu, u32 h_object,
			    u64 push_va)
{
	u32 i;

	for (i = 0; i < SVC_GRPARK_SLOTS; i++)
		if (svc_grpark[i].vgpu == vgpu &&
		    svc_grpark[i].h_object == h_object &&
		    svc_grpark[i].push_va == push_va) {
			memset(&svc_grpark[i], 0, sizeof(svc_grpark[i]));
			return;
		}
}

static void svc_grpark_reset(void)
{
	memset(svc_grpark, 0, sizeof(svc_grpark));
	svc_grpark_pos = 0;
}

/* r633: bounded evidence that a parked set was restored/delivered. */
static u32 svc_grpark_log;

/*
 * P6b wave 2: positive sentinel returned by svc_copy() when the captured
 * forwarding candidate's software copy is deliberately withheld (the
 * hardware-primary path will have the real engine author the data).
 * svc_run_ops() treats it as "no software work": it is neither a success nor
 * a failure and touches no memsets counters.
 */
#define SVC_COPY_FORWARDED	1

/* Byte copy between two CE addresses (src/dst decoding mirrors svc_fill). */
/*
 * m171 (AGENT-F R2): write/read consistency ledger. A large H2D write to a
 * device VA records {va_page -> pa, aperture} for every page it wrote; the
 * later read of the same VA (the launch data fill, or a D2H copy) prefers
 * the recorded page whenever its own resolution disagrees. The pipeline
 * then reads exactly what was written regardless of which of the two
 * resolutions is stale - the r174/r175 first-page divergence (the write
 * landed on pa X, the fill read a stale page Y, and the engine computed on
 * old bytes) can no longer split a write/read pair. Session-scoped: cleared
 * with the flush; zero cost while empty. Apertures are stored in the SVC_
 * encoding, the canonical space for the svc accessors.
 */
struct svc_ledger_ent {
	u64	va_page;
	u64	pa_page;
	u32	ap;
};
/*
 * Unified VA->landing-page authority ("R2 ledger").
 *
 * m172 grew the original 256-entry ring to 2048, but a ring still evicts
 * unrelated VAs wholesale: one 4 MiB H2D plus one launch's data-page
 * record set is 4-6 K inserts, so an 8 MiB machine operand's early pages
 * were evicted before the launch fill looked them up, and the fill fell
 * back to its own (possibly stale) resolution - the exact "write path and
 * read path pick different pages" class.
 *
 * m180: keyed hash table instead of a ring. One entry per VA page, O(1)
 * update/lookup, no cross-VA eviction, and the insert of a page already
 * present rewrites it in place (a write is a new landing and is always
 * the truth). 16384 slots cover a full multi-buffer client's working set
 * (8 MB in + 8 MB out + engine records ~ 12 K pages); hash collisions
 * only occur between VA pages 64 MiB apart or across clients whose pages
 * do not co-reside in time.
 *
 * COPYAUDIT r220: SVC_LEDGER_MAX/MASK/PROBE and the counters live above
 * svc_rebuild (hoisted for the diag line); only the table and the home
 * helper stay here.
 */
static struct svc_ledger_ent svc_ledger[SVC_LEDGER_MAX];

static inline u32 svc_ledger_home(u64 page)
{
	return (u32)((page >> SEMA_PAGE_SHIFT) * 2654435761u) &
		SVC_LEDGER_MASK;
}

static void svc_ledger_store(u64 va, u64 pa, u32 ap)
{
	u64 page = va & ~(u64)(SEMA_PAGE_SIZE - 1);
	u64 pa_page = pa & ~(u64)(SEMA_PAGE_SIZE - 1);
	u32 home = svc_ledger_home(page);
	u32 p;

	for (p = 0; p < SVC_LEDGER_PROBE; p++) {
		struct svc_ledger_ent *e = &svc_ledger[(home + p) &
						       SVC_LEDGER_MASK];

		if (e->va_page == page) {
			/*
			 * A write path moving an existing page: its landing
			 * is the new truth. Logged (bounded) because a move
			 * is the write-side half of the DIVERGE class.
			 */
			if (e->pa_page != pa_page) {
				svc_ledger_rewrites++;
				if (svc_ledger_rewrites <= 16)
					pr_info("sema-ledger: rewrite va=0x%llx old=0x%llx new=0x%llx ap=%u\n",
						page, e->pa_page, pa_page,
						ap);
			}
			e->pa_page = pa_page;
			e->ap = ap;
			return;
		}
		if (!e->va_page) {
			e->va_page = page;
			e->pa_page = pa_page;
			e->ap = ap;
			svc_ledger_n++;
			svc_ledger_stores++;
			if (svc_ledger_store_log < 64) {
				svc_ledger_store_log++;
				pr_info("sema-ledger: store va=0x%llx pa=0x%llx ap=%u n=%u\n",
					page, pa_page, ap, svc_ledger_n);
			}
			return;
		}
	}
	/*
	 * Cluster full (16 same-home VA pages co-resident): replace the home
	 * slot. Bounded, rare, and only affects VAs whose pages hash to the
	 * identical home slot. r220: this is a SILENT loss of the evicted
	 * VA's landing authority (its later readers fall back to the
	 * resolver, possibly stale), so the first occurrences are logged and
	 * counted into the diag line.
	 *
	 * STALLFREE cap-and-degrade: a sustained eviction burst means the
	 * table is being thrashed (a pin storm / leftover crashed client
	 * churning VA pages faster than the working set), and a half-evicted
	 * table silently strands authority for exactly the evicted pages.
	 * Past SVC_LEDGER_EVICT_RESET evictions in one session the cache is
	 * cleared wholesale and rebuilt from live writes: every reader
	 * uniformly falls back to the resolver until its page is rewritten,
	 * which removes the stranded-authority class at a known, logged
	 * cost. The clear is a cache operation only (no control flow, no
	 * wait); the current store then lands in the empty table.
	 */
	svc_ledger_evictions++;
	svc_ledger_evict_since_reset++;
	if (svc_ledger_evict_since_reset >= SVC_LEDGER_EVICT_RESET) {
		svc_ledger_evict_since_reset = 0;
		svc_ledger_evict_resets++;
		pr_warn("sema-ledger: LEDGER-RESET evict=%llu resets=%llu (cluster thrash under churn; cache cleared, readers fall back to the resolver until rewritten)\n",
			svc_ledger_evictions, svc_ledger_evict_resets);
		svc_ledger_clear();
	}
	if (svc_ledger_evictions <= 32)
		pr_warn("sema-ledger: EVICT home=%u old_va=0x%llx new_va=0x%llx (cluster full; old landing authority lost until rewritten)\n",
			home, (u64)svc_ledger[home].va_page, page);
	svc_ledger[home].va_page = page;
	svc_ledger[home].pa_page = pa_page;
	svc_ledger[home].ap = ap;
	svc_ledger_stores++;
}

static int svc_ledger_lookup(u64 va, u64 *pa, u32 *ap)
{
	u64 page = va & ~(u64)(SEMA_PAGE_SIZE - 1);
	u32 home = svc_ledger_home(page);
	u32 p;

	for (p = 0; p < SVC_LEDGER_PROBE; p++) {
		const struct svc_ledger_ent *e =
			&svc_ledger[(home + p) & SVC_LEDGER_MASK];

		if (!e->va_page)
			return -ENOENT;
		if (e->va_page == page) {
			*pa = e->pa_page | (va & (SEMA_PAGE_SIZE - 1));
			*ap = e->ap;
			return 0;
		}
	}
	return -ENOENT;
}

static void svc_ledger_clear(void)
{
	memset(svc_ledger, 0, sizeof(svc_ledger));
	svc_ledger_n = 0;
	svc_ledger_rewrites = 0;
	svc_ledger_reloc_diverges = 0;
	svc_ledger_evict_since_reset = 0;
}

/*
 * COPYAUDIT (2026-10-18 copy-completeness audit): every copy at/above
 * SVC_COPY_AUDIT_MIN is logged once with its want/done byte counts, and
 * its first/last 16 destination bytes are read back immediately and
 * compared against the bytes just written (COPY-MISMATCH on difference).
 * COPY-TRUNC marks a copy that failed after partially writing (want>done),
 * so a partial transfer can never be silent. Pure diagnostics: no control
 * flow, locking or timing change; the readback uses the same accessor the
 * write just used. Definitions live with svc_fill (first user).
 */
static void svc_copy_audit_chunk(struct nv_vgpu_device *vgpu, u64 dst_va,
				 u64 o, const u8 *bounce, size_t chunk,
				 bool shadow, u64 pa_eff, u32 aper, bool tail)
{
	size_t n = chunk < 16 ? chunk : 16;
	size_t so = tail ? chunk - n : 0;	/* true end sample */
	u8 rb[16] = {0};

	if (shadow) {
		if (svc_vas_read(dst_va + o + so, rb, n))
			return;
	} else if (aper == CE_APERTURE_VID) {
		u8 *base = vgpu->bars[1].vaddr;

		if (!base || pa_eff + so + n > svc_fb_shadow_size(vgpu))
			return;
		memcpy(rb, base + pa_eff + so, n);
	} else if (svc_read(vgpu, pa_eff + so, rb, n)) {
		return;
	}
	if (memcmp(rb, bounce + so, n)) {
		pr_info_ratelimited("vgsp: COPY-MISMATCH va=0x%llx off=0x%llx path=ce-soft-copy want=%*phN got=%*phN\n",
				    dst_va + o + so, o + so, (int)n,
				    bounce + so, (int)n, rb);
		pr_info_ratelimited("vgsp: CEAUDIT-MISMATCH op=copy va=0x%llx off=0x%llx path=ce-soft-copy want=%*phN got=%*phN\n",
				    dst_va + o + so, o + so, (int)n,
				    bounce + so, (int)n, rb);
	}
}

#define SVC_COPY_TRUNC_RET(rc_)						\
	do {								\
		if (done_out)						\
			*done_out = (u64)o;				\
		if (total >= SVC_COPY_AUDIT_MIN)			\
			pr_err_ratelimited("vgsp: COPY-TRUNC va=0x%llx want=0x%llx done=0x%llx path=ce-soft-copy rc=%d\n",	\
					   dst_orig, (u64)total, (u64)o, (rc_));	\
		return (rc_);						\
	} while (0)

/*
 * fail4: pipeline-order source snapshot for held copies. The m169
 * device-dst guard defers a staged H2D (host->device) for up to 3 s;
 * the driver's ping-pong staging buffers are overwritten by the next
 * chunk meanwhile, so the deferred read returns the content of a later
 * chunk (vector_add: device a[i] pages held a[i+2 MB] - exactly the
 * 2x1 MB staging stride). A held copy snapshots its source at hold
 * time and the retried execution copies from the snapshot, matching
 * the hardware's in-order read of the staging.
 */
#define SVC_COPY_SNAP_N		16
#define SVC_COPY_SNAP_MAX	(4u << 20)
#define SVC_COPY_SNAP_TTL_MS	30000u
struct svc_copy_snap {
	u64 dst, src;
	size_t total;
	/*
	 * Owner identity (r444): the channel, ring entry and push-content
	 * hash of the decode pass that captured this snapshot. A snapshot
	 * exists to serve ONE entry's retried copy (the held staging read);
	 * keying it by (dst,src,total) alone let a snapshot captured for an
	 * earlier entry poison a later copy with the same operand triple -
	 * the wedge_ab "bad = mutated-element count" class: step N's H2D
	 * executed from step N-1's snapshot because the re-decode of the
	 * completed step N-1 entry re-captured its (unchanged) source after
	 * its copy had already run, and step N's copy then consumed it.
	 * The pass hash changes whenever the guest rewrites the push, so a
	 * ring slot reused by a fresh push can never match a stale owner.
	 */
	u64 owner_hash;
	u32 owner_ch;
	u32 owner_idx;
	u8 *buf;
	unsigned long stamp;
};
static struct svc_copy_snap svc_copy_snaps[SVC_COPY_SNAP_N];

static u8 *svc_copy_snap_lookup(u64 dst, u64 src, size_t total,
				u32 owner_ch, u32 owner_idx, u64 owner_hash)
{
	u32 i;

	for (i = 0; i < SVC_COPY_SNAP_N; i++)
		if (svc_copy_snaps[i].buf &&
		    svc_copy_snaps[i].dst == dst &&
		    svc_copy_snaps[i].src == src &&
		    svc_copy_snaps[i].total == total &&
		    svc_copy_snaps[i].owner_ch == owner_ch &&
		    svc_copy_snaps[i].owner_idx == owner_idx &&
		    svc_copy_snaps[i].owner_hash == owner_hash)
			return svc_copy_snaps[i].buf;
	return NULL;
}

static void svc_copy_snap_free(u64 dst, u64 src, size_t total,
			       u32 owner_ch, u32 owner_idx, u64 owner_hash)
{
	u32 i;

	for (i = 0; i < SVC_COPY_SNAP_N; i++)
		if (svc_copy_snaps[i].buf &&
		    svc_copy_snaps[i].dst == dst &&
		    svc_copy_snaps[i].src == src &&
		    svc_copy_snaps[i].total == total &&
		    svc_copy_snaps[i].owner_ch == owner_ch &&
		    svc_copy_snaps[i].owner_idx == owner_idx &&
		    svc_copy_snaps[i].owner_hash == owner_hash) {
			kfree(svc_copy_snaps[i].buf);
			svc_copy_snaps[i].buf = NULL;
			return;
		}
}

/*
 * r456/r457: the snapshot lifecycle is capture-once -> free on the copy's
 * own successful consumption (svc_copy) -> free on ring-slot reuse with a
 * new push hash (svc_copy_snap_capture) -> free when a re-decode skips an
 * already-done op (svc_run_ops) -> TTL. The old per-entry owner free was
 * removed from every opdef_clear caller: an entry whose release was
 * delivered can still be REPLAYED (the pin-batch rewind) with its copy
 * still owed, and freeing at that point let the replay re-capture the
 * driver's refilled ping-pong staging (the r457 mode-C b1 H2D wrote b2's
 * bytes into db1). A stale snapshot can only ever serve its own
 * (ch, idx, hash) owner, so the r444 cross-entry poisoning stays closed.
 */
static void __maybe_unused svc_copy_snap_free_owner(u32 owner_ch, u32 owner_idx)
{
	u32 i;

	for (i = 0; i < SVC_COPY_SNAP_N; i++)
		if (svc_copy_snaps[i].buf &&
		    svc_copy_snaps[i].owner_ch == owner_ch &&
		    svc_copy_snaps[i].owner_idx == owner_idx) {
			kfree(svc_copy_snaps[i].buf);
			svc_copy_snaps[i].buf = NULL;
		}
}

/* Capture the source of a virtual-operand copy about to be held. */
static void svc_copy_snap_capture(struct nv_vgpu_device *vgpu, u64 dst,
				  u64 src, size_t total, u32 owner_ch,
				  u32 owner_idx, u64 owner_hash)
{
	struct svc_copy_snap *s = NULL;
	u8 *buf;
	size_t o;
	u32 i;

	if (!total || total > SVC_COPY_SNAP_MAX)
		return;
	if (svc_copy_snap_lookup(dst, src, total, owner_ch, owner_idx,
				 owner_hash))
		return;	/* already captured */
	/*
	 * r456: evict any snapshot left by the SAME ring slot under a
	 * DIFFERENT push hash (the slot was reused by a fresh push). The
	 * surviving-across-retries snapshot (svc_opdef_clear APPLY no
	 * longer frees it) must never be readable by the next occupant of
	 * the slot; the pass hash changes whenever the guest rewrites the
	 * push, so a same-slot different-hash snapshot is by definition
	 * stale for the new push.
	 */
	for (i = 0; i < SVC_COPY_SNAP_N; i++) {
		if (svc_copy_snaps[i].buf &&
		    svc_copy_snaps[i].owner_ch == owner_ch &&
		    svc_copy_snaps[i].owner_idx == owner_idx &&
		    svc_copy_snaps[i].owner_hash != owner_hash) {
			kfree(svc_copy_snaps[i].buf);
			svc_copy_snaps[i].buf = NULL;
		}
	}
	for (i = 0; i < SVC_COPY_SNAP_N; i++) {
		if (!svc_copy_snaps[i].buf) {
			s = &svc_copy_snaps[i];
			break;
		}
		if (time_after(jiffies, svc_copy_snaps[i].stamp +
			       msecs_to_jiffies(SVC_COPY_SNAP_TTL_MS))) {
			kfree(svc_copy_snaps[i].buf);
			svc_copy_snaps[i].buf = NULL;
			s = &svc_copy_snaps[i];
			break;
		}
	}
	if (!s)
		return;	/* all slots live: keep the historical behaviour */
	buf = kmalloc(total, GFP_KERNEL);
	if (!buf)
		return;
	for (o = 0; o < total; ) {
		size_t chunk = min_t(size_t, 0x1000 - ((src + o) & 0xfff),
				     total - o);
		u64 pa = 0;
		u32 ap = 0;

		/* The source is a virtual host VA; resolve per page first. */
		if (svc_op_translate(vgpu, src + o, &pa, &ap) ||
		    svc_read(vgpu, pa, buf + o, chunk)) {
			kfree(buf);
			return;
		}
		o += chunk;
	}
	s->dst = dst;
	s->src = src;
	s->total = total;
	s->owner_ch = owner_ch;
	s->owner_idx = owner_idx;
	s->owner_hash = owner_hash;
	s->stamp = jiffies;
	s->buf = buf;
	pr_info_ratelimited("vgsp-sema: copy snapshot captured dst=0x%llx src=0x%llx total=%zu owner=0x%x/%u/%016llx first4=%08x %08x %08x %08x\n",
			    dst, src, total, owner_ch, owner_idx,
			    owner_hash,
			    total >= 4 ? *(const u32 *)buf : 0,
			    total >= 8 ? *(const u32 *)(buf + 4) : 0,
			    total >= 12 ? *(const u32 *)(buf + 8) : 0,
			    total >= 16 ? *(const u32 *)(buf + 12) : 0);
}

static int svc_fwd_operand_hpa(struct nv_vgpu_device *vgpu, u8 kind,
			       u64 pa, u32 off, u32 bytes, u64 *hpa,
			       u32 *out_off);

/* r402 row-wise wrapper: see svc_fill. The source advances by spitch. */
/* r402: read-only resolver probe (defined with the GR fill diagnostics). */
static const char *svc_gr_src_probe(struct nv_vgpu_device *vgpu, u64 va,
				    u64 *pa_out, u32 *ap_out);
static int svc_copy(struct nv_vgpu_device *vgpu, u64 dst, u64 src, size_t total,
		    u32 dst_phys, u32 dst_aperture, u32 src_phys, u32 src_aperture,
		    u64 *done_out, u32 rows, u32 dpitch, u32 spitch,
		    u32 owner_ch, u32 owner_idx, u64 owner_hash)
{
	if (rows > 1 && dpitch) {
		u64 done = 0;
		int rc = 0;
		u32 r;

		for (r = 0; r < rows; r++) {
			u64 row_done = 0;

			rc = svc_copy_1d(vgpu, dst + (u64)r * dpitch,
					 src + (u64)r * spitch, total,
					 dst_phys, dst_aperture, src_phys,
					 src_aperture, &row_done,
					 owner_ch, owner_idx, owner_hash);
			done += row_done;
			if (rc)
				break;
		}
		if (done_out)
			*done_out = done;
		return rc;
	}
	return svc_copy_1d(vgpu, dst, src, total, dst_phys, dst_aperture,
			   src_phys, src_aperture, done_out,
			   owner_ch, owner_idx, owner_hash);
}

static int svc_copy_1d(struct nv_vgpu_device *vgpu, u64 dst, u64 src, size_t total,
		       u32 dst_phys, u32 dst_aperture, u32 src_phys, u32 src_aperture,
		       u64 *done_out, u32 owner_ch, u32 owner_idx, u64 owner_hash)
{
	u8 bounce[256];
	size_t o;
	bool dst_shadow = false;
	bool src_shadow = false;
	bool dst_virt = false, src_virt = false;
	u64 dst_orig = dst, src_orig = src;
	u32 dst_prov = 0, src_prov = 0;
	bool bigcopy_this = false;
	bool audit = total >= SVC_COPY_AUDIT_MIN;
	u8 *snap = NULL;
	static u64 bigcopy_log;
	static u32 shadow_dst_log;	/* r614 diag: shadow-lane dst witness */
	bool trace64 = (total == 65536u);
	const char *dir = "?";

	if (done_out)
		*done_out = 0;	/* 0 until the first byte lands */
	if (!total || total > (256ULL << 20))
		return -EINVAL;
	/*
	 * fail4: name every copy the executor is asked to run (pre-
	 * resolution), so a copy that fails or is held before any witness
	 * still has an entry record.
	 */
	if (gsp_sema_dbg && svc.copyent_log < 128) {
		svc.copyent_log++;
		pr_info("sema-copyent: h=0x%x dst=0x%llx src=0x%llx total=%zu dphys=%u dap=%u sphys=%u sap=%u\n",
			svc.cur_ch, dst, src, total, dst_phys, dst_aperture,
			src_phys, src_aperture);
	}
	snap = svc_copy_snap_lookup(dst_orig, src_orig, total, owner_ch,
				    owner_idx, owner_hash);

	if (!dst_phys) {
		u64 pa;
		u32 aper;

		if (svc_vas_has(dst)) {
			dst_shadow = true;
		} else if (!svc_ledger_lookup(dst, &pa, &aper)) {
			/*
			 * r402 diagnostic (bounded): name the case where the
			 * ledger's landing page for a copy DESTINATION
			 * disagrees with the live resolver (pin/walk). The
			 * D2H staging writes failed on the class this
			 * witness detects: the writer follows the ledger
			 * while the guest's reader holds a different page,
			 * so the client reads stale data (streams2 c1
			 * zeros / smiley 3-of-4 passes). Read-only probe
			 * (svc_gr_src_probe stores nothing).
			 */
			if (gsp_sema_dbg && svc_dst_div_log < 64 &&
			    dst >= SVC_VAS_FLOOR) {
				u64 wpa = 0;
				u32 wap = 0;
				const char *src =
					svc_gr_src_probe(vgpu, dst, &wpa, &wap);

				if (wpa &&
				    (((wpa & ~(u64)(SEMA_PAGE_SIZE - 1)) !=
				      (pa & ~(u64)(SEMA_PAGE_SIZE - 1))) ||
				     ((wap == SVC_APERTURE_FB) !=
				      (aper == SVC_APERTURE_FB)))) {
					svc_dst_div_log++;
					pr_err_ratelimited("vgsp-sema: DST-DIVERGE va=0x%llx ledger=0x%llx/%u probe=%s 0x%llx/%u (write follows ledger)\n",
						dst, pa, aper, src, wpa, wap);
				}
			}
			/*
			 * m180 unification: a previous write of this VA is
			 * the authority for where the content lives (and so
			 * for where a new write lands); it also spares the
			 * m169 stale-walk hold below, which exists precisely
			 * because no pin was known.
			 *
			 * r376 pin-agreement: a FRESH pin that disagrees is
			 * newer than the recorded landing - the guest freed
			 * or moved the buffer - so the pin wins and the
			 * entry is repaired (the same rule the fills and the
			 * launch paths apply; without it a stale entry
			 * writes a freed page - the guest-corruption class).
			 */
			{
				u64 ipa = 0;
				int iap = SVC_APERTURE_SYS;

				if (!svc_ipin_lookup(dst, &ipa, &iap) &&
				    (((ipa & ~(u64)(SEMA_PAGE_SIZE - 1)) !=
				      (pa & ~(u64)(SEMA_PAGE_SIZE - 1))) ||
				     (u32)iap != (u32)aper)) {
					svc_ledger_pin_repairs++;
					if (svc_ledger_pin_repairs <= 64)
						pr_info("sema-ledger: PIN-WINS copy-dst va=0x%llx ledger=0x%llx/%u pin=0x%llx/%d\n",
							dst,
							pa & ~(u64)(SEMA_PAGE_SIZE - 1),
							aper, ipa, iap);
					svc_ledger_store(dst,
							 ipa & ~(u64)(SEMA_PAGE_SIZE - 1),
							 (u32)iap);
					pa = ipa;
					aper = (u32)iap;
				}
			}
			dst = pa;
			dst_aperture = (aper == SVC_APERTURE_FB) ?
				CE_APERTURE_VID : CE_APERTURE_SYS;
			dst_prov = 1;
			dst_virt = true;
		} else if (svc_op_translate(vgpu, dst, &pa, &aper)) {
			u64 lpa = 0;
			u32 lap = 0;

			if (!svc_ledger_lookup(dst, &lpa, &lap)) {
				dst = lpa;
				dst_aperture = (lap == SVC_APERTURE_FB) ?
					CE_APERTURE_VID : CE_APERTURE_SYS;
				dst_prov = 1;
				dst_virt = true;
			} else if (!svc_vas_can_shadow(dst)) {
				if (gsp_sema_dbg && svc.op_tr_log < 64) {
					svc.op_tr_log++;
					pr_info("sema-tr-miss: DST va=0x%llx h=0x%x\n",
						dst, svc.cur_ch);
				}
				return -ENOENT;
			} else {
				dst_shadow = true;
				svc.vas_shadowed++;
				/*
				 * r614 diag: the r613b red boot's matmul
				 * wedge began here - the H2D into the
				 * client's cudaMalloc'd buffer found no
				 * ledger/pin/walk answer, took the shadow
				 * silently, and the later GR fill could not
				 * consume the shadowed bytes (probe=none for
				 * every arg base; the launch held 15 s, then
				 * the degenerate refusal consumed it and the
				 * client spun). Name the first shadow-lane
				 * device-dst copies of a boot (bounded), so
				 * the next red boot is greppable where it
				 * starts instead of only at the launch.
				 */
				if (shadow_dst_log < 64 &&
				    dst_orig >= SVC_VAS_FLOOR) {
					shadow_dst_log++;
					pr_info("sema-shadow-dst: h=0x%x dst=0x%llx total=%zu (device VA with no ledger/pin/walk answer; copy runs into the shadow, a GR fill cannot consume it)\n",
						owner_ch, dst_orig, total);
				}
			}
		} else {
			dst = pa;
			dst_aperture = aper;
			dst_prov = svc.op_tr_src;
			dst_virt = true;
		}
	}
	/*
	 * m169 (AGENT-F R1): a device-lane destination translated only by a
	 * page-directory walk (prov 3/4) or the RAM scan (5) can be a stale
	 * PTE from the previous session - the table CONTENT is not wiped by
	 * the session flush - and a wrong-but-valid vidmem write is silent.
	 * r172 streams2_diag: the stream-1 a H2D ran rc=0 through a
	 * walk-resolved destination while the launch (pin-resolved) read the
	 * true page still holding the previous client's h_a; the engine
	 * computed from stale inputs and the client verified 32768 bad.
	 * Since the resolver tries pins FIRST, prov >= 3 means no pin existed
	 * at resolve time: hold the copy (-ENOENT feeds the m163 bounded
	 * hold), which re-decodes after the client's pins land (seconds) and
	 * is loud on expiry - never silent corruption. Device destinations
	 * only; sysmem copies keep the historical sources.
	 */
	if (dst_virt && dst_aperture == CE_APERTURE_VID &&
	    dst_prov >= 3 && dst_orig >= SVC_VAS_FLOOR &&
	    gsp_sema_copy_dst_pin_guard &&
	    svc_dst_guard_should_hold(dst_orig)) {
		svc.copy_dst_hold++;
		if (svc.copy_dst_hold <= 16)
			pr_info("sema-svc: device-dst copy held: dst=0x%llx prov=%u (no pin yet; stale-table guard)\n",
				dst_orig, dst_prov);
		/*
		 * fail4: the staging source is valid NOW; snapshot it so
		 * the deferred execution copies the pipeline-order bytes.
		 */
		if (!src_phys && src_orig >= SVC_VAS_FLOOR)
			svc_copy_snap_capture(vgpu, dst_orig, src_orig,
					      total, owner_ch, owner_idx,
					      owner_hash);
		return -ENOENT;
	}
	/*
	 * r378: the same stale-table class for SYS destinations resolved by
	 * the walk/scan (prov >= 3): a FRESH injected pin that disagrees is
	 * the guest's newest statement, so writing through the resolved page
	 * lands on a page the guest has freed/re-homed (the guest-corruption
	 * class). Hold through the same bounded re-decode path instead of
	 * writing; a missing pin keeps the historical behaviour (the
	 * resolution is then the write authority).
	 */
	if (dst_virt && dst_aperture == CE_APERTURE_SYS &&
	    dst_prov >= 3 && dst_orig >= SVC_VAS_FLOOR &&
	    gsp_sema_copy_dst_pin_guard) {
		u64 ipa = 0;
		int iap = SVC_APERTURE_SYS;

		if (!svc_ipin_lookup(dst_orig, &ipa, &iap) &&
		    (((ipa & ~(u64)(SEMA_PAGE_SIZE - 1)) !=
		      (dst & ~(u64)(SEMA_PAGE_SIZE - 1))) ||
		     svc_ap_of(iap) != SVC_APERTURE_SYS) &&
		    svc_dst_guard_hold(dst_orig)) {
			svc.copy_dst_hold++;
			if (svc.copy_dst_hold <= 16)
				pr_info("sema-svc: device-dst copy held: dst=0x%llx prov=%u pin=0x%llx (stale SYS target)\n",
					dst_orig, dst_prov, ipa);
			if (!src_phys && src_orig >= SVC_VAS_FLOOR)
				svc_copy_snap_capture(vgpu, dst_orig,
						      src_orig, total,
						      owner_ch, owner_idx,
						      owner_hash);
			return -ENOENT;
		}
	}
	/*
	 * r231 READ-ORDER guard/witness: a device-src copy whose source VA
	 * has a PENDING device-dst write hold reads the PRE-write content -
	 * the writer's bytes land only when the guard resolves while the
	 * reader executes immediately (the ctaid_probe RAWA round trip is
	 * the reproducer). Witnessed always (bounded); deferred only with
	 * sema_read_order_guard, through the same bounded-hold re-decode.
	 */
	if (src_orig >= SVC_VAS_FLOOR && svc_dst_guard_pending(src_orig)) {
		if (svc_read_order_log < 16) {
			svc_read_order_log++;
			pr_info("sema-svc: READ-ORDER-WIT device-src copy va=0x%llx reads while a device-dst write to the same VA is still held%s\n",
				src_orig, gsp_sema_read_order_guard ?
				" (deferring)" : " (guard off)");
		}
		if (gsp_sema_read_order_guard)
			return -ENOENT;
	}
	if (!src_phys) {
		u64 pa;
		u32 aper;

		if (svc_vas_has(src)) {
			src_shadow = true;
		} else if (src_orig >= SVC_VAS_FLOOR &&
			   !svc_ledger_lookup(src, &pa, &aper)) {
			/*
			 * r375 read-after-write authority: the landing table
			 * records where every write of this VA landed (writes
			 * store it, fresh pins repair it). A reader MUST read
			 * exactly that page or the engine's output is invisible
			 * (the sum=0 class). The walk/pin sources can answer
			 * differently - e.g. the same numeric pa in a different
			 * aperture - so the table wins for device VAs; only a
			 * VA with no recorded landing falls through to the
			 * resolver below.
			 *
			 * r376 pin-agreement: unless a FRESH pin disagrees -
			 * then the pin is newer (the guest re-pinned the VA)
			 * and wins, and the entry is repaired.
			 */
			{
				u64 ipa = 0;
				int iap = SVC_APERTURE_SYS;

				if (!svc_ipin_lookup(src, &ipa, &iap) &&
				    (((ipa & ~(u64)(SEMA_PAGE_SIZE - 1)) !=
				      (pa & ~(u64)(SEMA_PAGE_SIZE - 1))) ||
				     (u32)iap != (u32)aper)) {
					svc_ledger_pin_repairs++;
					if (svc_ledger_pin_repairs <= 64)
						pr_info("sema-ledger: PIN-WINS copy-src va=0x%llx ledger=0x%llx/%u pin=0x%llx/%d\n",
							src,
							pa & ~(u64)(SEMA_PAGE_SIZE - 1),
							aper, ipa, iap);
					svc_ledger_store(src,
							 ipa & ~(u64)(SEMA_PAGE_SIZE - 1),
							 (u32)iap);
					pa = ipa;
					aper = (u32)iap;
				}
			}
			src = pa;
			src_aperture = (aper == SVC_APERTURE_FB) ?
				CE_APERTURE_VID : CE_APERTURE_SYS;
			src_prov = 1;
			src_virt = true;
		} else if (svc_op_translate(vgpu, src, &pa, &aper)) {
			u64 lpa = 0;
			u32 lap = 0;

			/*
			 * m180 unification: read the page the last host write
			 * of this VA landed on when the resolver can no longer
			 * answer (same rule as the per-page loop below), instead
			 * of failing the whole copy.
			 */
			if (!svc_ledger_lookup(src, &lpa, &lap)) {
				src = lpa;
				src_aperture = (lap == SVC_APERTURE_FB) ?
					CE_APERTURE_VID : CE_APERTURE_SYS;
				src_prov = 1;
				src_virt = true;
			} else {
				if (gsp_sema_dbg && svc.op_tr_log < 64) {
					svc.op_tr_log++;
					pr_info("sema-tr-miss: SRC va=0x%llx h=0x%x\n",
						src, svc.cur_ch);
				}
				return -ENOENT;
			}
		} else {
			src = pa;
			src_aperture = aper;
			src_prov = svc.op_tr_src;
			src_virt = true;
			/*
			 * r375b: do NOT record a resolver answer into the
			 * landing table here. The resolver can return a stale
			 * PTE page (the m169 class) and the table is the WRITE
			 * authority - a poisoned entry makes every later write
			 * of this VA land on the stale page (r375 boot: slab
			 * GPF in kmem_cache_alloc at guest t=77s, before any
			 * client). The table is fed by writes and fresh pins
			 * only.
			 */
		}
	}

	/*
	 * Large-copy resolution proof (bounded): for every multi-MB copy log
	 * the resolved source/destination, aperture, provenance and the first
	 * 16 bytes on each side before the copy. The vadd data path is exactly
	 * these copies; this separates a wrong resolution from a wrong copy.
	 */
	if ((total >= SVC_COPY_AUDIT_MIN ||
	     (dst_virt && dst_orig >= SVC_VAS_FLOOR)) &&
	    (bigcopy_log < gsp_sema_bigcopy_log_max || total == 65536u)) {
		u8 sb[16] = {0}, db[16] = {0};
		/*
		 * r235: 64 KB copies are exempt from the bigcopy budget - the
		 * probe's A upload/readbacks must ALWAYS appear (the budget
		 * belongs to the multi-MB traffic and had absorbed every 64 KB
		 * probe copy in the r235 capture).
		 */
		bool trace64 = (total == 65536u);
		const char *dir =
			(dst_aperture == CE_APERTURE_VID &&
			 src_aperture == CE_APERTURE_SYS) ? "H2D" :
			(src_aperture == CE_APERTURE_VID &&
			 dst_aperture == CE_APERTURE_SYS) ? "D2H" :
			src_shadow ? "shadow->" : "phys";

		/*
		 * r235: 64 KB copies are exempt from the bigcopy budget - the
		 * probe's A upload/readbacks must ALWAYS appear (the budget
		 * belongs to the multi-MB traffic and had absorbed every 64 KB
		 * probe copy in the r235 capture).
		 */
		dir = (dst_aperture == CE_APERTURE_VID &&
		       src_aperture == CE_APERTURE_SYS) ? "H2D" :
		      (src_aperture == CE_APERTURE_VID &&
		       dst_aperture == CE_APERTURE_SYS) ? "D2H" :
		      src_shadow ? "shadow->" : "phys";

		bigcopy_log++;
		bigcopy_this = true;
		if (src_shadow) {
			svc_vas_read(src_orig, sb, sizeof(sb));
		} else if (src_aperture == CE_APERTURE_VID) {
			u8 *base = vgpu->bars[1].vaddr;

			if (base && src + sizeof(sb) <= svc_fb_shadow_size(vgpu))
				memcpy(sb, base + src, sizeof(sb));
		} else {
			svc_read(vgpu, src, sb, sizeof(sb));
		}
		if (dst_shadow) {
			svc_vas_read(dst_orig, db, sizeof(db));
		} else if (dst_aperture == CE_APERTURE_VID) {
			u8 *base = vgpu->bars[1].vaddr;

			if (base && dst + sizeof(db) <= svc_fb_shadow_size(vgpu))
				memcpy(db, base + dst, sizeof(db));
		} else {
			svc_read(vgpu, dst, db, sizeof(db));
		}
		pr_info("sema-bigcopy: dst_va=0x%llx -> pa=0x%llx ap=%u prov=%u shadow=%u | src_va=0x%llx -> pa=0x%llx ap=%u prov=%u shadow=%u | bytes=%zu vbase=%px\n",
			dst_orig, dst, dst_aperture, dst_prov, dst_shadow,
			src_orig, src, src_aperture, src_prov, src_shadow,
			total, (void *)vgpu->bars[1].vaddr);
		/*
		 * r348 diagnostic: for a high-VA SYS source name the exact
		 * host PA this read will touch (gpa_to_hpa) - the direct
		 * comparison against the svc-fwd-hpa writeback line.
		 */
		if (src_orig >= SVC_VAS_FLOOR &&
		    src_aperture == CE_APERTURE_SYS) {
			u64 shpa = 0;
			u32 soff = 0;

			if (!svc_fwd_operand_hpa(vgpu, SVC_APERTURE_SYS,
						 src, 0, SEMA_PAGE_SIZE,
						 &shpa, &soff) && !soff)
				pr_info("sema-bigcopy: src-hpa va=0x%llx gpa=0x%llx -> hpa=0x%llx\n",
					src_orig, src, shpa);
			else
				pr_info("sema-bigcopy: src-hpa va=0x%llx gpa=0x%llx -> UNMAPPED\n",
					src_orig, src);
		}
		pr_info("sema-bigcopy: src16=%16phN dst16_before=%16phN\n",
			sb, db);
		/*
		 * r234 A-TRACE: one labeled line per 64 KB copy so the probe A
		 * upload/readback is greppable end-to-end. pt=P1 = H2D source
		 * read (the uploaded bytes as ints), pt=P4 = D2H source read
		 * (the engine-authored page as ints). The expected content is
		 * ints 0,1,2,3,... for the probe A buffer.
		 */
		if (trace64 && svc_atrace_log < 128u) {
			u32 i0, i1, i2, i3, j0 = 0, j1 = 0, j2 = 0, j3 = 0;

			svc_atrace_log++;
			memcpy(&i0, sb, 4);
			memcpy(&i1, sb + 4, 4);
			memcpy(&i2, sb + 8, 4);
			memcpy(&i3, sb + 12, 4);
			memcpy(&j0, db, 4);
			memcpy(&j1, db + 4, 4);
			memcpy(&j2, db + 8, 4);
			memcpy(&j3, db + 12, 4);
			pr_info("vgsp: A-TRACE pt=%s dir=%s dst_va=0x%llx dst_pa=0x%llx dst_prov=%u | src_va=0x%llx src_pa=0x%llx src_prov=%u | src_int4=%d %d %d %d dst_int4_before=%d %d %d %d\n",
				!strcmp(dir, "H2D") ? "P1" : "P4", dir,
				dst_orig, dst, dst_prov, src_orig, src,
				src_prov, i0, i1, i2, i3, j0, j1, j2, j3);
		}
	}

	/*
	 * P6b wave 1: the software path has now resolved both operands, so
	 * this successful CE copy is the guest-forwarding candidate. Physical
	 * operands are the norm here (the guest pushes raw vidmem offsets as
	 * physical destinations, with virtual sources); after the block above,
	 * a virtual side already holds its resolved pa + aperture, while a
	 * physical side carries its raw address + the push's aperture, so the
	 * same page/offset/kind handling covers both. Eligibility stays
	 * conservative: one page per side, 4-aligned, 1..4096 bytes, and no
	 * same-page overlap within one aperture; anything doubtful is left to
	 * the ladder submission. Only the first eligible copy of the push is
	 * kept (svc_fwd_cand is reset per decode pass). Shadowed operands have
	 * no engine-reachable address, so they are never forwarding candidates.
	 */
	if (!svc_fwd_cand.valid && !src_shadow && !dst_shadow &&
	    total >= 1 && total <= SEMA_PAGE_SIZE && !(total & 3)) {
		u64 src_page = src & ~(u64)(SEMA_PAGE_SIZE - 1);
		u64 dst_page = dst & ~(u64)(SEMA_PAGE_SIZE - 1);
		u32 src_off = (u32)(src & (SEMA_PAGE_SIZE - 1));
		u32 dst_off = (u32)(dst & (SEMA_PAGE_SIZE - 1));
		u8 src_kind = (src_aperture == CE_APERTURE_VID) ?
			SVC_APERTURE_FB : SVC_APERTURE_SYS;
		u8 dst_kind = (dst_aperture == CE_APERTURE_VID) ?
			SVC_APERTURE_FB : SVC_APERTURE_SYS;
		/*
		 * Same-domain operands inside the same page must not overlap:
		 * the engine's copy direction would be undefined. Different
		 * domains (SYS vs VID) are disjoint by construction.
		 */
		bool overlap = src_kind == dst_kind && src_page == dst_page &&
			       src_off < dst_off + total &&
			       dst_off < src_off + total;

		if (!overlap && src_off + total <= SEMA_PAGE_SIZE &&
		    dst_off + total <= SEMA_PAGE_SIZE) {
			svc_fwd_cand.valid = true;
			svc_fwd_cand.skipped = false;
			svc_fwd_cand.src_kind = src_kind;
			svc_fwd_cand.dst_kind = dst_kind;
			svc_fwd_cand.src_page = src_page;
			svc_fwd_cand.dst_page = dst_page;
			svc_fwd_cand.src_off = src_off;
			svc_fwd_cand.dst_off = dst_off;
			svc_fwd_cand.bytes = (u32)total;

			/*
			 * m180 unification: record the destination landing
			 * even when the copy itself is deferred to the
			 * forwarded-request path (the software copy below
			 * never runs then, so the in-loop store would be
			 * skipped and the page would have no authority for
			 * the fill/D2H readers).
			 */
			if (dst_orig >= SVC_VAS_FLOOR)
				svc_ledger_store(dst_orig, dst_page, dst_kind);

			/*
			 * P6b wave 2: with the hardware-primary path armed
			 * (parameter on and all three prerequisites on, so the
			 * request can queue as a guest copy and its releases
			 * can be held), arm the defer machinery for this
			 * decode and withhold the software copy: the forwarded
			 * request's real copy authors the data and the
			 * wave-1.5 hold keeps the guest release behind it.
			 * Every fallback path (request refused/not queued as
			 * guest, hardware failure/timeout/abort, stop flush)
			 * runs the software copy exactly once through
			 * svc_fwd_soft_copy() before applying the releases.
			 * Returning here skips the copy loop and the watch
			 * logic exactly like an executed copy; svc_run_ops()
			 * ignores the sentinel.
			 */
			if (gsp_phys_work_hw_primary_enabled() &&
			    gsp_phys_work_defer_release_enabled() &&
			    gsp_phys_work_forward_enabled() &&
			    gsp_phys_guest_mem_enabled()) {
				svc_fwd_defer_armed = true;
				svc_fwd_cand.skipped = true;
				svc.fwd_copy_skipped++;
				return SVC_COPY_FORWARDED;
			}
		}
	}

	/*
	 * Data-path watch: for copies of exactly sema_copy_watch bytes, log
	 * the first 8 source and destination bytes so a broken link in the
	 * chain (wrong source page, wrong destination, silent wipe) is
	 * visible directly in the log. With sema_copy_pat set, any copy whose
	 * source or destination starts with that 8-byte value is logged too,
	 * whatever its size - this finds the push carrying a known payload.
	 */
	if (gsp_sema_dbg && !src_shadow && !dst_shadow &&
	    ((gsp_sema_copy_watch && total == gsp_sema_copy_watch) ||
	     gsp_sema_copy_pat)) {
		u8 sb[8] = {0}, db[8] = {0};

		if (src_aperture == CE_APERTURE_VID) {
			u8 *base = vgpu->bars[1].vaddr;

			if (base && src + 8 <= svc_fb_shadow_size(vgpu))
				memcpy(sb, base + src, 8);
		} else {
			svc_read(vgpu, src, sb, 8);
		}
		if (dst_aperture == CE_APERTURE_VID) {
			u8 *base = vgpu->bars[1].vaddr;

			if (base && dst + 8 <= svc_fb_shadow_size(vgpu))
				memcpy(db, base + dst, 8);
		} else {
			svc_read(vgpu, dst, db, 8);
		}
		if (gsp_sema_dbg && gsp_sema_copy_watch &&
		    total == gsp_sema_copy_watch &&
		    svc.copy_watch_log < 64) {
			svc.copy_watch_log++;
			pr_info("sema-copy-watch: total=%zu dst=0x%llx dap=%u src=0x%llx sap=%u src8=%02x %02x %02x %02x %02x %02x %02x %02x dst8_before=%02x %02x %02x %02x %02x %02x %02x %02x\n",
				total, dst, dst_aperture, src, src_aperture,
				sb[0], sb[1], sb[2], sb[3], sb[4], sb[5],
				sb[6], sb[7], db[0], db[1], db[2], db[3],
				db[4], db[5], db[6], db[7]);
		}
		if (gsp_sema_dbg && gsp_sema_copy_pat &&
		    svc.copy_pat_log < 64) {
			u64 sv = 0, dv = 0;

			memcpy(&sv, sb, 8);
			memcpy(&dv, db, 8);
			if (sv == gsp_sema_copy_pat || dv == gsp_sema_copy_pat) {
				svc.copy_pat_log++;
				pr_info("sema-copy-pat: %s h=0x%x total=%zu dst=0x%llx dap=%u src=0x%llx sap=%u src8=%02x %02x %02x %02x %02x %02x %02x %02x dst8=%02x %02x %02x %02x %02x %02x %02x %02x\n",
					sv == gsp_sema_copy_pat ? "SRC" : "DST",
					svc.cur_ch, total, dst, dst_aperture,
					src, src_aperture,
					sb[0], sb[1], sb[2], sb[3], sb[4],
					sb[5], sb[6], sb[7], db[0], db[1],
					db[2], db[3], db[4], db[5], db[6],
					db[7]);
			}
		}
	}

	/*
	 * Destination-keyed watch: dump the source bytes of every copy whose
	 * destination lies in the 16 KB window at gsp_sema_copy_dst. This
	 * reads the page-table entries the guest writes into vidmem directly,
	 * whatever the mechanism; `prov` names which translation layer
	 * answered for the source (1 pin, 2 map, 3 vaspaces, 4 discovered,
	 * 5 targeted RAM resolve).
	 */
	if (gsp_sema_dbg && !src_shadow && !dst_shadow &&
	    svc_dst_watched(dst) && svc.copy_dst_log < 192) {
		u8 peek[32];
		u32 n = total < sizeof(peek) ? (u32)total : sizeof(peek);

		memset(peek, 0, sizeof(peek));
		if (src_aperture == CE_APERTURE_VID) {
			u8 *base = vgpu->bars[1].vaddr;

			if (base && src + n <= svc_fb_shadow_size(vgpu))
				memcpy(peek, base + src, n);
		} else {
			svc_read(vgpu, src, peek, n);
		}
		svc.copy_dst_log++;
		pr_info("sema-copy-dst: dst=0x%llx off=0x%llx total=%zu src=0x%llx sap=%u prov=%u data=%*phN h=0x%x\n",
			dst, dst & 0xfffULL, total, src, src_aperture,
			svc.op_tr_src, n, peek, svc.cur_ch);
	}

	for (o = 0; o < total; ) {
		size_t chunk = total - o;
		u32 i;

		if (chunk > sizeof(bounce))
			chunk = sizeof(bounce);
		/*
		 * A virtual operand must be translated per 4 KB page: its
		 * pages are independent guest allocations (the pins show
		 * split runs), so a linear PA walk past the first page reads
		 * the wrong memory. Limit each bounce to the current page.
		 */
		if (src_virt)
			chunk = min_t(size_t, chunk,
				      0x1000 - ((src_orig + o) & 0xfff));
		if (dst_virt)
			chunk = min_t(size_t, chunk,
				      0x1000 - ((dst_orig + o) & 0xfff));

		if (snap) {
			/*
			 * r314: consume the decode-time staging snapshot.
			 * The capture machinery existed since cb50282b but
			 * the execution never read it (lookup at svc_copy's
			 * top, free on success, NO consumer) - every copy
			 * read the live staging, which the driver had
			 * refilled once the push's fence fired (the
			 * deterministic 786335-bad vector_add output,
			 * identical across boots). Reading from the
			 * snapshot also needs no live source translation,
			 * so the copies execute on their first allowed
			 * pass instead of storming 60+ rc=-2 retries.
			 */
			memcpy(bounce, snap + o, chunk);
		} else if (src_shadow) {
			if (svc_vas_read(src_orig + o, bounce, chunk))
				SVC_COPY_TRUNC_RET(-EIO);
		} else if (src_virt) {
			u64 pa = 0;
			u32 aper = 0;
			u64 lpa = 0;
			u32 lap = 0;

			/*
			 * r375: the landing table is the read-after-write
			 * authority for device VAs (see the top-level src
			 * resolve). Per page, the table wins whenever it has
			 * an entry; the resolver below only answers a VA the
			 * table has never seen. r376: a fresh disagreeing pin
			 * is newer than the table and wins (repaired).
			 */
			if (src_orig >= SVC_VAS_FLOOR &&
			    !svc_ledger_lookup(src_orig + o, &lpa, &lap)) {
				u64 ipa = 0;
				int iap = SVC_APERTURE_SYS;

				if (!svc_ipin_lookup(src_orig + o, &ipa, &iap) &&
				    (((ipa & ~(u64)(SEMA_PAGE_SIZE - 1)) !=
				      (lpa & ~(u64)(SEMA_PAGE_SIZE - 1))) ||
				     (u32)iap != (u32)lap)) {
					svc_ledger_pin_repairs++;
					svc_ledger_store(src_orig + o,
							 ipa & ~(u64)(SEMA_PAGE_SIZE - 1),
							 (u32)iap);
					lpa = ipa & ~(u64)(SEMA_PAGE_SIZE - 1);
					lap = (u32)iap;
				}
				pa = lpa;
				aper = (lap == SVC_APERTURE_FB) ?
					CE_APERTURE_VID : CE_APERTURE_SYS;
			} else if (svc_op_translate(vgpu, src_orig + o, &pa, &aper)) {
				/*
				 * m180 unification: a per-page resolution miss
				 * must not fail the whole copy when the unified
				 * table knows where this VA's content landed.
				 */
				if (svc_ledger_lookup(src_orig + o, &lpa, &lap))
					SVC_COPY_TRUNC_RET(-ENOENT);
				pa = lpa;
				aper = (lap == SVC_APERTURE_FB) ?
					CE_APERTURE_VID : CE_APERTURE_SYS;
			} else if (src_orig >= SVC_VAS_FLOOR &&
				   !svc_ledger_lookup(src_orig + o, &lpa, &lap) &&
				   ((lpa & ~(u64)(SEMA_PAGE_SIZE - 1)) !=
				      (pa & ~(u64)(SEMA_PAGE_SIZE - 1)) ||
				    (lap == SVC_APERTURE_FB) !=
				      (aper == CE_APERTURE_VID))) {
				/*
				 * m171 (AGENT-F R2): read-after-write - when
				 * a large H2D wrote this device VA page
				 * through a different translation, read the
				 * page the write landed on.
				 */
				svc_ledger_diverges++;
				if (svc_ledger_diverges <= 32)
					pr_info("sema-ledger: DIVERGE read va=0x%llx wrote=0x%llx read=0x%llx\n",
						src_orig + o, lpa, pa);
				pa = lpa;
				aper = (lap == SVC_APERTURE_FB) ?
					CE_APERTURE_VID : CE_APERTURE_SYS;
			}
			if (aper == CE_APERTURE_VID) {
				u8 *base = vgpu->bars[1].vaddr;

				if (!base || pa + chunk > svc_fb_shadow_size(vgpu))
					SVC_COPY_TRUNC_RET(-EINVAL);
				memcpy(bounce, base + pa, chunk);
			} else if (svc_read(vgpu, pa, bounce, chunk)) {
				SVC_COPY_TRUNC_RET(-EIO);
			}
		} else if (src_aperture == CE_APERTURE_VID) {
			u8 *base = vgpu->bars[1].vaddr;
			size_t size = svc_fb_shadow_size(vgpu);

			if (!base || src + o + chunk > size)
				SVC_COPY_TRUNC_RET(-EINVAL);
			memcpy(bounce, base + src + o, chunk);
		} else {
			if (svc_read(vgpu, src + o, bounce, chunk))
				SVC_COPY_TRUNC_RET(-EIO);
		}

		/*
		 * r367 TABLE-COPY witness: a page-table page/entry copy is
		 * the guest's authoritative table content; dump the carried
		 * bytes so a table that later walks as ZERO can be traced to
		 * the copy that built it (or proven the source was already
		 * zero). Bounded; table-shaped sizes only.
		 */
		if (!o && (total == 4096 || total == 16) &&
		    svc_tabcopy_log < 64) {
			svc_tabcopy_log++;
			pr_info("sema-tabcopy: dst_orig=0x%llx src_orig=0x%llx total=%zu dphys=%u dvirt=%d svirt=%d r_dst=0x%llx r_src=0x%llx first16=%16phN\n",
				dst_orig, src_orig, total, dst_phys, dst_virt,
				src_virt, dst, src, bounce);
		}

		if (dst_shadow) {
			if (svc_vas_write(dst_orig + o, bounce, chunk))
				SVC_COPY_TRUNC_RET(-ENOMEM);
			if (audit && (!o || o + chunk == total))
				svc_copy_audit_chunk(vgpu, dst_orig, o, bounce,
						     chunk, true, 0, 0,
						     (o != 0));
		} else if (dst_virt) {
			u64 pa = 0;
			u32 aper = 0;
			u64 lpa = 0;
			u32 lap = 0;
			u32 wprov = 0;

			if (svc_op_translate(vgpu, dst_orig + o, &pa, &aper)) {
				/*
				 * m180 unification: a per-page resolution miss
				 * lands on the known page instead of failing
				 * the whole copy (readers already use it).
				 */
				if (svc_ledger_lookup(dst_orig + o, &lpa, &lap))
					SVC_COPY_TRUNC_RET(-ENOENT);
				pa = lpa;
				aper = (lap == SVC_APERTURE_FB) ?
					CE_APERTURE_VID : CE_APERTURE_SYS;
				wprov = 0xF1;
			} else if (dst_orig >= SVC_VAS_FLOOR &&
				   !svc_ledger_lookup(dst_orig + o, &lpa, &lap) &&
				   ((lpa & ~(u64)(SEMA_PAGE_SIZE - 1)) !=
				      (pa & ~(u64)(SEMA_PAGE_SIZE - 1)) ||
				    (lap == SVC_APERTURE_FB) !=
				      (aper == CE_APERTURE_VID))) {
				svc_ledger_diverges++;
				if (svc.op_tr_src == 1) {
					/*
					 * r336 PIN-WINS (the r335 vector_add
					 * guest-panic class): a pin-backed
					 * translation (guest pagemap truth,
					 * op_tr_src == 1) that disagrees
					 * with the ledger means the guest
					 * remapped or reused this VA. The
					 * ledger page is where an earlier
					 * write landed; the guest has since
					 * freed or moved it, so writing it
					 * can land on memory the guest
					 * kernel now owns (observed: RM
					 * object fields overwritten with
					 * client c-data, slab freelist
					 * corruption, guest panic). Trust
					 * the pin for the write and re-home
					 * the ledger (the store after the
					 * write records the fresh page);
					 * readers then converge on the same
					 * page too.
					 */
					svc_ledger_pinwins++;
					if (svc_ledger_diverges <= 512)
						pr_info("sema-ledger: DIVERGE write va=0x%llx prev=0x%llx cur=0x%llx (pin wins)\n",
							dst_orig + o, lpa, pa);
					wprov = svc.op_tr_src;
				} else {
					/*
					 * m180 unification: keep ONE
					 * authoritative page per VA. A new
					 * write goes to the page the
					 * previous content landed on, and
					 * the fill/D2H readers (which
					 * prefer the table) stay consistent
					 * with it. Non-pin translations
					 * (2..5) can carry stale PTEs
					 * (m169), so the write history
					 * stays the authority there.
					 */
					if (svc_ledger_diverges <= 512)
						pr_info("sema-ledger: DIVERGE write va=0x%llx prev=0x%llx cur=0x%llx\n",
							dst_orig + o, lpa, pa);
					pa = lpa;
					aper = (lap == SVC_APERTURE_FB) ?
						CE_APERTURE_VID : CE_APERTURE_SYS;
					wprov = 0xF0;
				}
			} else {
				wprov = svc.op_tr_src;
			}
			/*
			 * D2H-MAP (diagnostic): per-page destination
			 * resolution of large host-dest copies - the direct
			 * witness for which guest pages a readback lands on.
			 * Bounded; one line per 4 KB page of copies >= 1 MB.
			 */
			if (total >= (1u << 20) && !(o & (SEMA_PAGE_SIZE - 1)) &&
			    svc_d2hmap_log < 4096u) {
				svc_d2hmap_log++;
				pr_info("sema-d2hmap: va=0x%llx o=%zu pa=0x%llx ap=%u prov=%u\n",
					dst_orig + o, o, pa, aper, wprov);
			}
			if (aper == CE_APERTURE_VID) {
				u8 *base = vgpu->bars[1].vaddr;

				if (!base || pa + chunk > svc_fb_shadow_size(vgpu))
					SVC_COPY_TRUNC_RET(-EINVAL);
				memcpy(base + pa, bounce, chunk);
			} else if (svc_write(vgpu, pa, bounce, chunk)) {
				SVC_COPY_TRUNC_RET(-EIO);
			}
			if (audit && (!o || o + chunk == total))
				svc_copy_audit_chunk(vgpu, dst_orig, o, bounce,
						     chunk, false, pa, aper,
						     (o != 0));
			/*
			 * m171/m180: a large device-dest write records its
			 * landing page - SYS and VID alike, because the
			 * sysmem-backed UVM buffers are the dominant
			 * device-visible case and were the half the table
			 * never saw. The later kernel fill / D2H read of the
			 * same VA then uses exactly this page even if its own
			 * resolution is stale.
			 */
			if (dst_orig >= SVC_VAS_FLOOR && total >= (64u << 10))
				svc_ledger_store(dst_orig + o, pa,
						 (aper == CE_APERTURE_VID) ?
						 SVC_APERTURE_FB :
						 SVC_APERTURE_SYS);
		} else if (dst_aperture == CE_APERTURE_VID) {
			u8 *base = vgpu->bars[1].vaddr;
			size_t size = svc_fb_shadow_size(vgpu);

			if (!base || dst + o + chunk > size)
				SVC_COPY_TRUNC_RET(-EINVAL);
			memcpy(base + dst + o, bounce, chunk);
			if (audit && (!o || o + chunk == total))
				svc_copy_audit_chunk(vgpu, dst_orig, o, bounce,
						     chunk, false, dst + o,
						     CE_APERTURE_VID,
						     (o != 0));
		} else {
			if (svc_write(vgpu, dst + o, bounce, chunk))
				SVC_COPY_TRUNC_RET(-EIO);
			if (audit && (!o || o + chunk == total))
				svc_copy_audit_chunk(vgpu, dst_orig, o, bounce,
						     chunk, false, dst + o,
						     CE_APERTURE_SYS,
						     (o != 0));
		}
		(void)i;
		o += chunk;
	}

	/*
	 * Large-copy landing proof: read the first 16 destination bytes back
	 * through the resolved destination so the log shows whether the copy
	 * landed where the resolver claims it should.
	 */
	if (bigcopy_this) {
		u8 da[16] = {0};

		if (dst_shadow) {
			svc_vas_read(dst_orig, da, sizeof(da));
		} else if (dst_aperture == CE_APERTURE_VID) {
			u8 *base = vgpu->bars[1].vaddr;

			if (base && dst + sizeof(da) <= svc_fb_shadow_size(vgpu))
				memcpy(da, base + dst, sizeof(da));
		} else {
			svc_read(vgpu, dst, da, sizeof(da));
		}
		pr_info("sema-bigcopy: dst16_after=%16phN (dst_va=0x%llx pa=0x%llx)\n",
			da, dst_orig, dst);
		/*
		 * r234 A-TRACE pt=P2/P4R: the destination content right after
		 * the copy - for H2D this is the landed upload (P2), for D2H
		 * the host-side readback result (P4R).
		 */
		if (trace64 && svc_atrace_log < 128u) {
			u32 i0, i1, i2, i3;

			svc_atrace_log++;
			memcpy(&i0, da, 4);
			memcpy(&i1, da + 4, 4);
			memcpy(&i2, da + 8, 4);
			memcpy(&i3, da + 12, 4);
			pr_info("vgsp: A-TRACE pt=%s dir=%s dst_va=0x%llx dst_pa=0x%llx dst_int4_after=%d %d %d %d\n",
				!strcmp(dir, "H2D") ? "P2" : "P4R", dir,
				dst_orig, dst, i0, i1, i2, i3);
		}
	}

	if (gsp_sema_dbg && !src_shadow && !dst_shadow &&
	    gsp_sema_copy_watch &&
	    total == gsp_sema_copy_watch &&
	    svc.copy_watch_log <= 64) {
		u8 da[8] = {0};

		if (dst_aperture == CE_APERTURE_VID) {
			u8 *base = vgpu->bars[1].vaddr;

			if (base && dst + 8 <= svc_fb_shadow_size(vgpu))
				memcpy(da, base + dst, 8);
		} else {
			svc_read(vgpu, dst, da, 8);
		}
		pr_info("sema-copy-watch: dst8_after=%02x %02x %02x %02x %02x %02x %02x %02x (dst=0x%llx)\n",
			da[0], da[1], da[2], da[3], da[4], da[5], da[6],
			da[7], dst);
	}
	if (gsp_sema_dbg && !src_shadow && !dst_shadow &&
	    svc_dst_watched(dst) && svc.copy_dst_log <= 192) {
		u8 da[16] = {0};
		u32 n = total < sizeof(da) ? (u32)total : sizeof(da);

		if (dst_aperture == CE_APERTURE_VID) {
			u8 *base = vgpu->bars[1].vaddr;

			if (base && dst + n <= svc_fb_shadow_size(vgpu))
				memcpy(da, base + dst, n);
		} else {
			svc_read(vgpu, dst, da, n);
		}
		pr_info("sema-copy-dst:  after dst=0x%llx dst16=%*phN\n",
			dst, n, da);
	}
	if (audit && svc_copy_audit_n < SVC_COPY_AUDIT_MAX) {
		svc_copy_audit_n++;
		pr_info("vgsp: COPYAUDIT path=ce-soft-copy va=0x%llx len=0x%llx done=0x%llx\n",
			dst_orig, (u64)total, (u64)o);
	}
	/*
	 * m180 parity with svc_fill: a large virtual-destination copy is a
	 * write/read pair with the launch rec-build readers - record its
	 * landing pages so the GR fill follows the page the copy actually
	 * wrote. Without this, a rec table built before the pins landed
	 * kept the stale pre-pin pages while the copy landed on the pinned
	 * page (streams2 r254: the b1 rec range carried the a2 pages and
	 * the vadd read a2's pattern as its second input).
	 *
	 * r627: NEVER overwrite a per-page landing the loop above already
	 * stored. That loop stores each page's true resolved PA; this
	 * pass's `dst + po` is a contiguity guess valid only while the VA
	 * range maps contiguously. For a scattered UVM host buffer (r623c
	 * saxpy: page 0 at pa 0x115781000, page 0x7f000 at pa 0x12e700000)
	 * the guess clobbered the true entries -
	 * `sema-ledger: rewrite va=0x70e64e77f000 old=0x12e700000
	 * new=0x115800000` - and the NEXT copy of the same VA then
	 * followed the poisoned ledger: 504x `sema-ledger: DIVERGE write
	 * va=0x70e64e7xxxxx prev=0x1158xxxxx cur=0x12e7xxxxx`; the
	 * non-pin branch keeps the ledger, so ~2 MiB of client c-data
	 * landed in guest pages the kernel had since re-used and the
	 * guest died in kchannelGetGfid_IMPL (r623c panic). The loop's
	 * per-page entries are the authority; this pass only seeds pages
	 * the loop did not reach.
	 */
	if (!dst_phys && dst_virt && dst_orig >= SVC_VAS_FLOOR &&
	    total >= (64u << 10)) {
		u32 cap = (dst_aperture == CE_APERTURE_VID) ?
			SVC_APERTURE_FB : SVC_APERTURE_SYS;
		size_t po;

		for (po = 0; po < total; po += SEMA_PAGE_SIZE) {
			u64 lpa = 0;
			u32 lap = 0;

			if (!svc_ledger_lookup(dst_orig + po, &lpa, &lap))
				continue;
			svc_ledger_store(dst_orig + po, dst + po, cap);
		}
	}
	if (snap)
		svc_copy_snap_free(dst_orig, src_orig, total, owner_ch,
				   owner_idx, owner_hash);
	if (done_out)
		*done_out = (u64)o;	/* o == total on the success path */
	return 0;
}

/*
 * GRCE inline-data write: the compute engine's DMA path takes its source
 * from the method stream itself (LOAD_INLINE_DATA). Resolve the destination
 * VA through the trusted sources (pins, discovered map, published page
 * directories, targeted rm_mem resolve), pin the page and write the bytes.
 */
static int svc_grce_inline_write(struct nv_vgpu_device *vgpu, u64 dst_va,
				 const u8 *data, u32 bytes, u32 ch_h)
{
	u64 pa = 0;
	int ap = SVC_APERTURE_SYS;

	if (!bytes || bytes > (1u << 20))
		return -EINVAL;
	/*
	 * The shadow is authoritative for pages it already holds; otherwise
	 * resolve through the trusted sources. An unresolved destination is
	 * device memory the client written through the engine: preserve the
	 * bytes in the VA shadow instead of dropping the write (the launch
	 * parameter bank and other UVM client buffers land here).
	 */
	if (svc_vas_has(dst_va)) {
		if (svc_vas_write(dst_va, data, bytes))
			return -ENOMEM;
		svc.memsets_done++;
		return 0;
	}
	/*
	 * m180 unification: a page with a known landing (previous H2D/fill or
	 * engine write-back) is authoritative - write the inline data there
	 * so the engine fill / D2H readers that follow the table see it.
	 */
	{
		u64 lpa = 0;
		u32 lap = 0;

		if (!svc_ledger_lookup(dst_va, &lpa, &lap)) {
			pa = lpa & ~0xfffULL;
			ap = (lap == SVC_APERTURE_FB) ?
				SVC_APERTURE_FB : SVC_APERTURE_SYS;
			svc_pin_store(dst_va & ~0xfffULL, pa, ap);
			goto write_landing;
		}
	}
	if (svc_lookup_trusted(vgpu, dst_va & ~0xfffULL, &pa, &ap)) {
		if (!svc_vas_write(dst_va, data, bytes)) {
			svc.vas_shadowed++;
			if (svc.grce_log < 16) {
				svc.grce_log++;
				pr_info("sema-grce: inline write dst=0x%llx bytes=%u shadowed (unresolved) h=0x%x\n",
					dst_va, bytes, ch_h);
			}
			svc.memsets_done++;
			return 0;
		}
		if (gsp_sema_dbg && svc.grce_log < 16) {
			svc.grce_log++;
			pr_info("sema-grce: inline write dst=0x%llx bytes=%u UNRESOLVED h=0x%x\n",
				dst_va, bytes, ch_h);
		}
		return -ENOENT;
	}
	svc_pin_store(dst_va & ~0xfffULL, pa, ap);
write_landing:
	pa += dst_va & 0xfff;
	if (gsp_sema_dbg &&
	    svc.grce_log < (gsp_sema_ops_log > 64 ? gsp_sema_ops_log : 64)) {
		u32 n = bytes >= 8 ? 8 : bytes;

		svc.grce_log++;
		pr_info("sema-grce: inline write dst=0x%llx -> pa=0x%llx ap=%s bytes=%u data8=%*phN h=0x%x\n",
			dst_va, pa, ap == SVC_APERTURE_FB ? "vidmem" : "ram",
			bytes, n, data, ch_h);
	}
	if (ap == SVC_APERTURE_FB) {
		u8 *base = vgpu->bars[1].vaddr;

		if (!base || pa + bytes > svc_fb_shadow_size(vgpu))
			return -EINVAL;
		memcpy(base + pa, data, bytes);
	} else {
		u32 o;

		for (o = 0; o < bytes; o += 4096) {
			u32 chunk = bytes - o > 4096 ? 4096 : bytes - o;

			if (svc_write(vgpu, pa + o, (void *)(data + o), chunk)) {
				if (bytes >= SVC_COPY_AUDIT_MIN)
					pr_err_ratelimited("vgsp: COPY-TRUNC va=0x%llx want=0x%llx done=0x%llx path=grce-inline rc=%d\n",
							   dst_va, (u64)bytes,
							   (u64)o, -EIO);
				return -EIO;
			}
		}
	}
	/*
	 * COPYAUDIT (see the svc_copy comment): log the big inline write and
	 * read the first 16 destination bytes back through the aperture it
	 * was written to, comparing against the source bytes.
	 */
	if (bytes >= SVC_COPY_AUDIT_MIN && svc_copy_audit_n < SVC_COPY_AUDIT_MAX) {
		u8 rb[16] = {0};
		bool ok = false;

		if (ap == SVC_APERTURE_FB) {
			u8 *base = vgpu->bars[1].vaddr;

			if (base && pa + sizeof(rb) <= svc_fb_shadow_size(vgpu)) {
				memcpy(rb, base + pa, sizeof(rb));
				ok = true;
			}
		} else if (!svc_read(vgpu, pa, rb, sizeof(rb))) {
			ok = true;
		}
		svc_copy_audit_n++;
		pr_info("vgsp: COPYAUDIT path=grce-inline va=0x%llx len=0x%llx done=0x%llx\n",
			dst_va, (u64)bytes, (u64)bytes);
		if (ok && memcmp(rb, data, sizeof(rb)))
			pr_info_ratelimited("vgsp: COPY-MISMATCH va=0x%llx off=0x0 path=grce-inline want=%*phN got=%*phN\n",
					    dst_va, 16, data, 16, rb);
	}
	/*
	 * m180: record the landing so the fill/D2H readers of this VA follow
	 * the bytes the engine's inline path wrote, not their own resolution.
	 */
	if (dst_va >= SVC_VAS_FLOOR)
		svc_ledger_store(dst_va, pa, (u32)ap);
	svc.memsets_done++;
	return 0;
}

/* defined below (svc_handle_map_add); the CE decode path drains the queued
 * scanner injections before resolving copy operands, exactly like the GR
 * path's m143 drain. */
static void svc_handle_map_add(void);

/* Execute a decoded operation list (fills and copies). `ops_done` (may be
 * NULL) is the per-entry bitmap of ops that already ran for the entry's
 * identity; `ops_base` is the sequence number of ops[0] within the entry. */

/*
 * r34x: evaluate a C56F SEM_EXECUTE acquire against the semaphore word.
 * The class defines the opcodes (clc56f.h NVC56F_SEM_EXECUTE_OPERATION:
 * 0 ACQUIRE, 1 RELEASE, 2 ACQ_STRICT_GEQ, 3 ACQ_CIRC_GEQ, 4 ACQ_AND,
 * 5 ACQ_NOR, 6 REDUCTION) and the CUDA driver documents the wait
 * conditions each op must implement (cuda_device.h CUIsemaphoreAquire-
 * Flags_enum: GEQ default = circular >=, EQUAL = ==, AND = (v & p) != 0,
 * NOR = ~(v | p) != 0, STRICT_GEQ = >= with no wrap; ampere_semaphore.c
 * maps those flags onto the opcodes: EQUAL->0, STRICT_GEQ->2, GEQ->3,
 * AND->4, NOR->5). Note op 0 is EQUALITY, not a >=: only op 2/3 are
 * ordering compares. 32-bit payloads: every observed CUDA acquire is
 * PAYLOAD_SIZE 32BIT (SEM_PAYLOAD_HI == 0); a 64-bit acquire is captured
 * and judged on the low word only (its high word is not modelled).
 */
static bool svc_wait_satisfied(u32 cur, u8 op, u32 need)
{
	switch (op) {
	case 0:	/* ACQUIRE: wait for v == p */
		return cur == need;
	case 2:	/* ACQ_STRICT_GEQ: v >= p, no wrap */
		return cur >= need;
	case 3:	/* ACQ_CIRC_GEQ: v in [p, p + 2^31 - 1] (wrap allowed) */
		return (s32)(cur - need) >= 0;
	case 4:	/* ACQ_AND: (v & p) != 0 */
		return (cur & need) != 0;
	case 5:	/* ACQ_NOR: ~(v | p) != 0 */
		return ~(cur | need) != 0;
	default:
		return true;
	}
}

/* r34x: the per-channel first-hold clock for the bounded wait. */
static struct svc_wait_hold *svc_wait_hold_get(u32 h, bool create)
{
	struct svc_wait_hold *free_slot = NULL;
	int i;

	for (i = 0; i < SVC_WAIT_HOLD_MAX; i++) {
		struct svc_wait_hold *e = &svc_wait_holds[i];

		if (e->active && e->h == h)
			return e;
		if (!e->active && !free_slot)
			free_slot = e;
	}
	if (!create || !free_slot)
		return NULL;
	memset(free_slot, 0, sizeof(*free_slot));
	free_slot->active = true;
	free_slot->h = h;
	free_slot->since = jiffies;
	return free_slot;
}

/*
 * r506w/r507a: bounded per-VA failure latch for virtual ops. A virtual op
 * that keeps failing -ENOENT (an unresolvable VA) re-runs on every decode
 * pass and sets svc.op_tr_pending each time, so its push holds for the full
 * SVC_OPDEF_HOLD_MS opdef bound - a client whose stream carries such an op
 * (r505/r506 witness: the RM's channel-progress zeroing at 0x2000c0xxx
 * after the first client, dst never translated) ground its whole stream
 * at ~10 s per push ("hang after DEVICE" for matmul/multikernel).
 *
 * The window must still cover the legitimate pin-late retry (observed
 * pin latency 0.5-2 s: the H2D copy's operands land a moment after the
 * push, r507 matmul's 1 MB UVA copy at 0x7136... needed >8 fast passes),
 * so the latch is TIME-based: the FIRST failure of a VA arms a
 * SVC_OPDEF_HOLD_MS window during which the op holds its entry exactly as
 * before; after a full bound with no success the op still attempts the
 * write but no longer forces the hold - the entry consumes promptly and
 * its withheld release applies, exactly the outcome the expired bound
 * already sanctioned (op stays skipped, release delivered), minus the
 * 10 s tax per subsequent pass. A success clears the record (a later
 * failure gets a fresh window). Service-thread only, like every other op
 * path.
 */
#define SVC_OPFAIL_MAX		32
/*
 * r507a: the op-failure window rides the opdef hold bound (SVC_OPDEF_HOLD_MS
 * defined further down). Keep the literal here so the latch (used by
 * svc_run_ops) precedes that define.
 *
 * r549: 10000 -> 3000. The window is the SECOND wait an unresolvable op
 * costs: fail #1 arms this record, the entry is held for the opdef bound,
 * the retry's fail #2 latches the op out of the hold. r548 evidence: a
 * client whose init sequence carries ~65 device-dst ops with destinations
 * no resolver covers walked one entry per 10 s (OPDEF-EXPIRED every
 * 10.5 s, idx 7 -> 18) - the client spun at 100 % CPU for 10+ minutes and
 * the battery timed out. Ops that DO resolve show 0.5-2 s pin latency, so
 * 3 s keeps the m163 protection and cuts the dead-op cost to ~3 s per
 * distinct destination.
 */
#define SVC_OPFAIL_WINDOW_MS	3000u
static struct {
	u64 va;
	unsigned long since;
} svc_opfail[SVC_OPFAIL_MAX];
static u32 svc_opfail_log;

static void svc_opfail_clear(u64 va)
{
	u32 i;

	for (i = 0; i < SVC_OPFAIL_MAX; i++)
		if (svc_opfail[i].va == va)
			svc_opfail[i].va = 0;
}

/*
 * r541: device-destination copies that decoded but have not executed yet.
 *
 * smiley live evidence (r539): passes 2 and 4 verified a + (previous b) -
 * the client's cudaMemcpy(b) completed (its release landed) while the H2D
 * op was still held, the client submitted the launch, the GR forward read
 * the shadow page BEFORE the H2D executed (b's copy ran at 294026.818,
 * launch 2's engine read at ~294026.3), and the engine computed with the
 * PREVIOUS pass's b (bad=65024). The same shape is the streams2 /
 * streams_events readback lottery: a device page whose writer has not run.
 *
 * The guard: when a device-dst copy (or fill) op fails to execute this
 * pass, its destination VA page is recorded here with a stamp. A GR launch
 * whose data pages overlap a fresh record is NOT forwarded (the pump's
 * bounded busy-defer retries it; the record clears when the op finally
 * executes or the SVC_DSTPEND_MS window expires, at which point the
 * historical forward stands). Keyed by VA page: the page identity is what
 * the launch operand and the copy share, and it works even when neither
 * side resolves.
 */
#define SVC_DSTPEND_MAX		64
#define SVC_DSTPEND_MS		10000u
static struct {
	u64 va_page;
	unsigned long since;
} svc_dstpend[SVC_DSTPEND_MAX];
static u32 svc_dstpend_n;
static u32 svc_dstpend_log;

static void svc_dstpend_note(u64 va)
{
	u64 page = va & ~(u64)(SEMA_PAGE_SIZE - 1);
	u32 i;

	if (!page)
		return;
	for (i = 0; i < svc_dstpend_n; i++) {
		if (svc_dstpend[i].va_page == page) {
			/*
			 * r553: the window is ABSOLUTE from the first failed
			 * attempt for this page, never re-freshened by the
			 * retries. The retried decode of a copy that cannot
			 * resolve re-notes its destination on every pass; with
			 * a sliding stamp the record never expired and the r541
			 * launch guard deferred the launch forever - r551 soak:
			 * victory_strided repeated "GR busy-defer timeout ->
			 * hold 8000 ms" every ~4 s for 427 s with the launch
			 * never forwarded (the copies' -ENOENT retries kept the
			 * note fresh). A record older than the window is
			 * refreshed only when a NEW failure episode starts.
			 */
			if (time_before(jiffies, svc_dstpend[i].since +
					msecs_to_jiffies(SVC_DSTPEND_MS)))
				return;
			svc_dstpend[i].since = jiffies;
			return;
		}
	}
	if (svc_dstpend_n < SVC_DSTPEND_MAX)
		i = svc_dstpend_n++;
	else
		i = (u32)(jiffies % SVC_DSTPEND_MAX);
	svc_dstpend[i].va_page = page;
	svc_dstpend[i].since = jiffies;
}

/*
 * r566: note the destinations of every COLLECTED device-dst copy that did
 * not execute this pass, whenever the entry is being held (op_tr_pending).
 * The r541 launch guard could only see copies that FAILED with -ENOENT
 * (svc_dstpend_note at the failure site); the r568 mail failure is the
 * missing case: the b H2D's COPY op was collected but never attempted while
 * its entry was held for another operand, the launch's copy-in ran 0.6 s
 * before the copy executed, and the engine computed c = a + 0 (the
 * readback page held a's values). With the destination noted, the launch
 * guard defers until the copy runs (its success path clears the record),
 * bounded by the same dstpend TTL + busy-defer machinery as every other
 * guard.
 */
static void svc_dstpend_note_ops(struct svc_memset_op *ops, u32 n, u32 base,
				 u64 *ops_done)
{
	u32 i;

	for (i = 0; i < n; i++) {
		struct svc_memset_op *m = &ops[i];
		u32 seq = base + i;

		if (m->type != 1 || m->phys || m->dst < SVC_VAS_FLOOR)
			continue;
		if (ops_done && seq < 64 && ((*ops_done >> seq) & 1))
			continue;	/* executed (this pass or earlier) */
		svc_dstpend_note(m->dst);
	}
}

static void svc_dstpend_clear(u64 va)
{
	u64 page = va & ~(u64)(SEMA_PAGE_SIZE - 1);
	u32 i;

	for (i = 0; i < svc_dstpend_n; i++)
		if (svc_dstpend[i].va_page == page)
			svc_dstpend[i].va_page = 0;
}

static bool svc_dstpend_hit(u64 va)
{
	u64 page = va & ~(u64)(SEMA_PAGE_SIZE - 1);
	u32 i;

	for (i = 0; i < svc_dstpend_n; i++) {
		if (svc_dstpend[i].va_page != page)
			continue;
		if (time_after_eq(jiffies, svc_dstpend[i].since +
				  msecs_to_jiffies(SVC_DSTPEND_MS))) {
			svc_dstpend[i].va_page = 0;
			return false;
		}
		return true;
	}
	return false;
}

static bool svc_opfail_latched(u64 va)
{
	u32 i;
	u32 free_i = SVC_OPFAIL_MAX;

	for (i = 0; i < SVC_OPFAIL_MAX; i++) {
		if (svc_opfail[i].va == va) {
			if (time_after_eq(jiffies,
					  svc_opfail[i].since +
					  msecs_to_jiffies(SVC_OPFAIL_WINDOW_MS))) {
				if (svc_opfail_log < 32) {
					svc_opfail_log++;
					pr_info("sema-svc: OPFAIL-LATCH va=0x%llx (>=%u ms of failures; op no longer holds its entry)\n",
						va, SVC_OPFAIL_WINDOW_MS);
				}
				return true;
			}
			return false;
		}
		if (!svc_opfail[i].va && free_i == SVC_OPFAIL_MAX)
			free_i = i;
	}
	if (free_i < SVC_OPFAIL_MAX) {
		svc_opfail[free_i].va = va;
		svc_opfail[free_i].since = jiffies;
	}
	return false;
}

static void svc_run_ops(struct nv_vgpu_device *vgpu, struct svc_memset_op *ops,
			u32 n_ops, u32 ch_h, u64 *ops_done, u32 ops_base,
			u32 entry_idx, u64 pass_hash)
{
	u32 i;
	static u64 bigop_log;

	svc.cur_ch = ch_h;
	/* r484: one-shot per call; set only by the hold->pass transition. */
	svc_wait_repass = false;
	/*
	 * m163: apply every queued scanner injection before resolving this
	 * pass's copy operands. Without this, a CE copy decoded in the window
	 * between the client's push and its pins being processed resolves
	 * through the previous client's stale translation (or fails), while
	 * its release is still applied - the client's cudaMemcpy "completes"
	 * with no data and the next GR launch computes from the stale vidmem
	 * page (streams2 r163: a1 held the previous client's h_a; the vadd
	 * output was a_stale + b_fresh).
	 */
	svc_handle_map_add();
	/*
	 * r336/r34x: honor every host-semaphore acquire (C56F SEM_EXECUTE
	 * op 0/2/3/4/5) captured for THIS ring entry before any of its work
	 * runs, so a copy cannot execute ahead of the dependency its push
	 * waits on (the streams2 readback-before-scale class). Decision
	 * ladder per wait:
	 *   1. saved value satisfies the op's condition -> pass;
	 *   2. the entry's own release, when its method offset precedes the
	 *      acquire's (release-then-acquire, channel.c crossEngineSync),
	 *      counts as the candidate value - the release method has
	 *      already executed by the time the acquire is evaluated;
	 *      an acquire that precedes its own trailing tracking release
	 *      does NOT count it (nothing has installed that value yet);
	 *   3. drain the pending-translation release queue (releases OUR
	 *      machinery is merely late about) and re-read once;
	 *   4. still unsatisfied -> hold the entry (release withheld through
	 *      the op-pending machinery) for at most gsp_sema_wait_hold_ms
	 *      per episode, then fail open loudly ('give-up': the value
	 *      cannot be installed by firmware alone - it sits behind an
	 *      upstream opdef/operand hold - so the old pass-through
	 *      behaviour is safer than parking the channel forever).
	 *      Unreadable semaphore: fail-open (the pre-r336 behaviour).
	 * The pass/hold/give-up decisions are logged as 'sema-wait' rows
	 * (op, payload, observed value, decision).
	 */
	if (svc_wait_n && gsp_sema_wait_gate) {
		struct svc_wait_hold *gh;
		bool hold = false;
		u32 wi;
		/*
		 * Kill switch: a wait that never satisfies (a counter our
		 * emulation does not advance the way the driver expects)
		 * would otherwise park entries until the sweep expires each
		 * one. After 2048 holds in a boot the gate fails open
		 * permanently (the pre-r336 behaviour) and says so once.
		 */
		if (svc_wait_held > 2048) {
			if (svc_wait_log < 4096) {
				svc_wait_log++;
				pr_info("sema-wait: gate disabled after %llu holds (fail-open)\n",
					svc_wait_held);
			}
			svc_wait_pass++;
			goto svc_wait_done;
		}
		gh = svc_wait_hold_get(ch_h, true);
		for (wi = 0; wi < svc_wait_n; wi++) {
			const struct svc_wait_op *w = &svc_waits[wi];
			u32 cur = 0, waited_ms = 0;
			bool ok = true, same_rel = false, pend = false;

			if (gh)
				waited_ms = jiffies_to_msecs(jiffies - gh->since);
			if (svc_sem_read(vgpu, w->va, &cur))
				continue;	/* unreadable: fail-open */
			ok = svc_wait_satisfied(cur, w->op, w->payload);
			if (!ok && svc_wait_rel_have &&
			    svc_wait_rel_va == w->va &&
			    svc_wait_rel_off < w->off) {
				same_rel = true;
				ok = svc_wait_satisfied(svc_wait_rel_payload,
							w->op, w->payload);
			}
			if (!ok) {
				svc_apply_pending(vgpu);
				if (!svc_sem_read(vgpu, w->va, &cur))
					ok = svc_wait_satisfied(cur, w->op,
								w->payload);
			}
			if (ok) {
				if (svc_wait_pass_log < 256) {
					svc_wait_pass_log++;
					pr_info("sema-wait: pass ch=0x%x va=0x%llx op=%u pay=%u cur=%u same_rel=%u waited_ms=%u -> ops run this pass\n",
						ch_h, w->va, w->op, w->payload,
						cur, same_rel, waited_ms);
				}
				continue;
			}
			pend = svc_wait_pend_release(w->va);
			if (waited_ms >= gsp_sema_wait_hold_ms) {
				/*
				 * r613: a deferred GR launch extends the
				 * episode. The release this acquire waits for
				 * may be authored by a launch we are holding
				 * through our own bounded deferral (the r612
				 * streams2 capture: the D2H readback's
				 * acquire on 0x20480ffe0 was given up at
				 * waited_ms=10333 while the vadd launches
				 * that release it sat deferred by the CE
				 * watermark for 15 s; the readback then ran
				 * before the kernels and the client read
				 * zeros). While a captured candidate is
				 * unoffered, "the value cannot be installed
				 * by firmware alone" is not yet true - keep
				 * holding, bounded by the defer cap plus
				 * margin. The client-side timeouts are all
				 * >= 60 s, so a <= 24 s episode cannot
				 * strand it.
				 */
				if (waited_ms < SVC_WAIT_EXT_CAP_MS &&
				    svc_gr_forward_pending()) {
					svc_wait_extended++;
					if (svc_wait_ext_log < 32) {
						svc_wait_ext_log++;
						pr_info("sema-wait: extend ch=0x%x va=0x%llx op=%u pay=%u cur=%u waited_ms=%u -> hold (a GR forward is owed; the release is behind our own defer)\n",
							ch_h, w->va, w->op,
							w->payload, cur,
							waited_ms);
					}
				} else {
					/*
					 * Bounded episode expired: fail open for the
					 * WHOLE entry (one row, then the ops run). A
					 * per-wait continue here would ping-pong
					 * with a second unsatisfied wait: the first
					 * gave up and reset the shared clock before
					 * the second was judged, and the pair would
					 * hold forever 100 ms at a time.
					 */
					svc_wait_giveup++;
					if (svc_wait_log < 2048) {
						svc_wait_log++;
						pr_info("sema-wait: give-up ch=0x%x va=0x%llx op=%u pay=%u cur=%u pend=%u waited_ms=%u -> fail-open (cannot be satisfied by firmware alone; ops run)\n",
							ch_h, w->va, w->op, w->payload,
							cur, pend, waited_ms);
					}
					if (gh)
						gh->active = false;
					hold = false;
					svc_wait_pass++;
					goto svc_wait_done;
				}
			}
			hold = true;
			if (svc_wait_log < 512) {
				svc_wait_log++;
				pr_info("sema-wait: hold ch=0x%x va=0x%llx op=%u pay=%u cur=%u same_rel=%u pend=%u waited_ms=%u -> entry held (acquire not satisfied)\n",
					ch_h, w->va, w->op, w->payload, cur,
					same_rel, pend, waited_ms);
			}
			break;	/* one unsatisfied wait holds the entry */
		}
		if (hold) {
			svc_wait_held++;
			svc_wait_hold_h = ch_h;
			svc_wait_hold_idx = entry_idx;
			svc.op_tr_pending = 1;
			return;
		}
		/*
		 * r484: the gate just PASSED for an entry it previously held -
		 * the dependency is installed now, so this pass's ops must
		 * re-run even if the once-only bitmap says they already did
		 * (they ran against the pre-dependency state).
		 */
		if (ch_h == svc_wait_hold_h &&
		    entry_idx == svc_wait_hold_idx) {
			svc_wait_repass = true;
			svc_wait_hold_idx = 0xffffffffu;
		}
		svc_wait_pass++;
		if (gh)
			gh->active = false;
	}
svc_wait_done:
	for (i = 0; i < n_ops; i++) {
		struct svc_memset_op *m = &ops[i];
		u32 seq = ops_base + i;
		int rc;

		/*
		 * Once-only work per entry identity: this entry was held
		 * (e.g. an operand's targeted scan was still in progress)
		 * and is being decoded again. An op whose bit is set already
		 * ran; re-running a CE copy would read a staging buffer the
		 * client has since refilled and overwrite finished data.
		 */
		if (!svc_wait_repass && ops_done && seq < 64 &&
		    ((*ops_done >> seq) & 1)) {
			svc.ops_once_skipped++;
			/*
			 * r456: this op already ran in an earlier pass. Any
			 * staging snapshot a later re-decode pass re-captured
			 * for it (the capture sites run on every decode) is
			 * a leak that the r444 APPLY-free used to sweep; with
			 * that free removed (r456 keeps the snapshot alive
			 * across retries) drop it here so it can never serve
			 * a re-push of the ring slot.
			 */
			if (m->type == 1 && m->bytes <= SVC_COPY_SNAP_MAX)
				svc_copy_snap_free(m->dst, m->src, m->bytes,
						   ch_h, entry_idx, pass_hash);
			continue;
		}

		{
			u64 ce_len = (m->type == 1) ? m->bytes :
				     (u64)m->elem * m->count;
			u64 ce_done = 0;

			if (m->type == 1)
				rc = svc_copy(vgpu, m->dst, m->src, m->bytes,
					      m->phys, m->aperture,
					      m->src_phys, m->src_aperture,
					      &ce_done, m->rows, m->dpitch,
					      m->spitch, ch_h, entry_idx,
					      pass_hash);
			else
				rc = svc_fill(vgpu, m->dst, m->value, m->elem,
					      m->count, m->phys, m->aperture,
					      &ce_done, m->rows, m->dpitch);
			/*
			 * CEAUDIT (2026-10-18 r220): per-op audit of the CE
			 * data path - the software executor of every guest
			 * cudaMemcpy - at/above SVC_COPY_AUDIT_MIN, including
			 * the rc != 0 attempts the copy-level COPYAUDIT cannot
			 * see (the pre-loop resolution misses return before
			 * any byte moves: done=0x0). src/dst are the guest
			 * VAs of the op; done is the byte count that landed.
			 * Bounded per boot.
			 */
			if (ce_len >= SVC_COPY_AUDIT_MIN &&
			    svc_ceaudit_n < SVC_CEAUDIT_MAX) {
				svc_ceaudit_n++;
				/*
				 * A failing op is retried by the hold and would
				 * spam: throttle the rc != 0 repeats; successful
				 * big ops log unconditionally (budget-bounded).
				 */
				if (rc)
					pr_info_ratelimited("vgsp: CEAUDIT op=%s src=0x%llx dst=0x%llx len=0x%llx done=0x%llx rc=%d\n",
						m->type == 1 ? "copy" : "fill",
						m->type == 1 ? m->src : 0ull,
						m->dst, ce_len, ce_done, rc);
				else
					pr_info("vgsp: CEAUDIT op=%s src=0x%llx dst=0x%llx len=0x%llx done=0x%llx rc=%d\n",
						m->type == 1 ? "copy" : "fill",
						m->type == 1 ? m->src : 0ull,
						m->dst, ce_len, ce_done, rc);
			}
		}
		if ((rc == 0 || rc == SVC_COPY_FORWARDED) &&
		    ops_done && seq < 64)
			*ops_done |= 1ULL << seq;

		/*
		 * Large-copy proof (unconditional, bounded): the multi-MB
		 * HtoD/DtoH transfers are the vadd data path; log each one's
		 * operands, aperture and result so a missing or partially
		 * applied copy is visible without relying on the bounded
		 * op-trace budget.
		 */
		if (m->bytes >= (256u << 10) && bigop_log < 48) {
			bigop_log++;
			pr_info("sema-bigop: type=%u dst=0x%llx src=0x%llx bytes=%llu phys=%u ap=%u srcphys=%u srcap=%u rc=%d h=0x%x\n",
				m->type, m->dst, m->src, m->bytes, m->phys,
				m->aperture, m->src_phys, m->src_aperture,
				rc, ch_h);
		}

		/*
		 * P6b wave 2: a withheld software copy (hardware-primary) is
		 * not software work: it is neither a success nor a failure, so
		 * no memsets counter moves and no op log fires for it.
		 */
		if (rc == SVC_COPY_FORWARDED)
			continue;
		if (rc == 0) {
			svc.memsets_done++;
			/* r507a: a success re-arms the failure window. */
			svc_opfail_clear(m->dst);
			/* r541: the device page's writer has run; lift the
			 * launch-ordering guard for it. */
			svc_dstpend_clear(m->dst);
		} else if (rc == -ENOENT) {
			/*
			 * r541: a copy/fill that cannot run yet leaves its
			 * target page stale; a GR launch must not read it
			 * (see svc_dstpend_note). Record every unexecuted
			 * target - the VA-page key keeps the guard narrow.
			 */
			svc_dstpend_note(m->dst);
			if (svc_dstpend_log < 64) {
				svc_dstpend_log++;
				pr_info("sema-svc: DSTPEND note va=0x%llx type=%u ap=%u (device write unexecuted; GR launches touching this page hold)\n",
					m->dst, m->type, m->aperture);
			}
			svc.memsets_nomap++;
		} else
			svc.memsets_fail++;
		/*
		 * ISSUE-0002 (r71/r72): a failed LARGE op leaves work owed on
		 * this entry. The pma scrub memsets (>= 256 KB) resolve a bogus
		 * out-of-bounds vidmem destination through a walk before the
		 * scanner pins the real sysmem pages; svc_copy fails them with
		 * -EINVAL, and the old code consumed the entry and applied the
		 * release anyway, leaving the client frozen in
		 * scrubCheckAndWaitForSize. Mark the pass as op-pending so the
		 * pump holds the entry and withholds its releases (bounded by
		 * SVC_OPDEF_HOLD_MS): the retried decode checks the injected
		 * pins first and runs the memset once the real translation
		 * lands. Deliberately limited to >= 256 KB: a small failing op
		 * (observed r72 c2) must not withhold a release that gates a GR
		 * launch with a 5 s poll deadline. On expiry the release is
		 * flushed and the op stays skipped (the pre-r62 fallback).
		 * m163 extends the hold to copy ops whose destination is a
		 * device buffer: a lost small H2D that silently "completes"
		 * corrupts the next launch's input (streams2 r163: the 128 KB
		 * a1 copy's release was applied with no copy op ever run; the
		 * vadd computed a_stale + b and the client read the wrong c).
		 * A small failing device copy now costs a bounded hold and the
		 * retried decode runs it once the pins land - never silent
		 * corruption. Small failing memsets keep the old trade.
		 */
		if (rc != 0 && rc != SVC_COPY_FORWARDED &&
		    (m->bytes >= (256u << 10) ||
		     (m->type == 1 && m->dst >= SVC_VAS_FLOOR) ||
		     (m->type == 0 && !m->phys && m->dst >= SVC_VAS_FLOOR)) &&
		    !svc_opfail_latched(m->dst))
			svc.op_tr_pending = 1;
		if (gsp_sema_dbg && m->bytes == 256 && svc.sem256_log < 64) {
			svc.sem256_log++;
			pr_info("sema-256: type=%u dst=0x%llx src=0x%llx bytes=%llu rc=%d h=0x%x done=%llu nomap=%llu fail=%llu\n",
				m->type, m->dst, m->src, m->bytes, rc, ch_h,
				svc.memsets_done, svc.memsets_nomap,
				svc.memsets_fail);
		}
		if (gsp_sema_dbg &&
		    ((rc == 0 && svc.memsets_done <= gsp_sema_ops_log) ||
		     (rc != 0 && svc.memsets_fail + svc.memsets_nomap <= 2048)))
			pr_info("sema-svc: %s dst=0x%llx value=0x%llx elem=%u count=%u bytes=%llu phys=%u ap=%u src=0x%llx srcphys=%u srcap=%u rc=%d h=0x%x\n",
				m->type == 1 ? "memcopy" : "memset",
				m->dst, m->value, m->elem, m->count,
				m->bytes, m->phys, m->aperture, m->src,
				m->src_phys, m->src_aperture, rc,
				svc.cur_ch);
		/*
		 * Diagnostic op trace: after a bridge completion (temporal
		 * window) or whenever an operand is a high device VA, log the
		 * full op so the guest's read-back encoding is on record.
		 * Bounded; no effect on execution.
		 */
		/*
		 * Bounded; no effect on execution. A 39-byte op is the mail
		 * read-back signature: always keep room for it past the
		 * general trace budget so the DtoH's src/dst/rc is on record.
		 */
		if ((svc.op_trace_log < (gsp_sema_dbg ? 32768 : 2048) &&
		     (time_before(jiffies, svc.op_trace_until) ||
		      m->dst >= SVC_VAS_FLOOR ||
		      (m->type == 1 && !m->src_phys && m->src >= SVC_VAS_FLOOR))) ||
		    (m->bytes == 39 && svc.op_trace_log < 4096)) {
			svc.op_trace_log++;
			pr_info("sema-optrace: type=%u dst=0x%llx phys=%u ap=%u bytes=%llu src=0x%llx srcphys=%u srcap=%u rc=%d h=0x%x\n",
				m->type, m->dst, m->phys, m->aperture,
				m->bytes, m->src, m->src_phys, m->src_aperture,
				rc, ch_h);
		}
	}
}

/*
 * Parse a buffer as a complete push method stream.
 *
 * The B06F/C5B5 method encoding carries four method shapes: SEC_OP 1
 * (INC_METHOD), 3 (NON_INC_METHOD), 4 (IMMD_DATA_METHOD, the immediate data
 * lives in the header's count field so it has no payload words), 5
 * (ONE_INC) and 7 (END_PB_SEGMENT, header only); a zero word is padding.
 * UVM emits INC for almost everything but a CE push can *start* with a
 * NON_INC method (observed: a runtime channel's second push begins
 * `0x60080002` = NON_INC count 8), so a parser that only accepts op 1
 * rejects real, readable pushes and no content rescue can validate their
 * page.
 *
 * Returns true when every word is covered by a method (trailing zero
 * padding allowed) and at least one method was seen. Arbitrary data
 * (firmware, page tables, allocator lists) practically never parses to an
 * exact method boundary, which is what keeps the content rescue safe.
 */
static bool svc_stream_parse(const u8 *buf, u32 len)
{
	u32 off = 0, methods = 0;

	for (;;) {
		u32 hdr, op, count;

		if (off + 4 > len)
			break;
		memcpy(&hdr, buf + off, 4);
		if (hdr == 0) {
			/*
			 * UVM's large page-table pushes begin with a
			 * zero-filled header region (observed 0x1004
			 * bytes) before the first method, so zeros before
			 * the first method are leading padding; zeros
			 * after one are trailing padding and end the
			 * stream.
			 */
			if (!methods) {
				off += 4;
				continue;
			}
			break;	/* trailing zero padding */
		}
		op = (hdr >> 29) & 0x7;
		count = (hdr >> 16) & 0xfff;
		switch (op) {
		case 1:		/* INC_METHOD */
		case 3:		/* NON_INC_METHOD */
		case 5:		/* ONE_INC */
			/*
			 * The count field is 12 bits, and UVM emits
			 * NON_INC runs of 1024 words (the page-table
			 * pushes); the old 64 cap rejected exactly those,
			 * which made the content rescue unable to ever
			 * validate a large push.
			 */
			if (!count || count > 0xfff ||
			    off + 4 + count * 4 > len)
				return false;
			off += 4 + count * 4;
			break;
		case 4:		/* IMMD_DATA_METHOD: header only */
			off += 4;
			break;
		case 7:		/* END_PB_SEGMENT: header only */
			off += 4;
			break;
		default:
			return false;
		}
		if (++methods > 1024)
			return false;
	}
	while (off < len && buf[off] == 0)
		off++;
	return methods > 0 && off == len;
}

/*
 * Does this buffer read as a push? The discovered VA->PA map is
 * content-scanned and can hand a push VA an unrelated page (observed: GSP
 * firmware and kernel data pages), so a readable page is only trusted when
 * the whole entry parses as a method stream.
 */
static bool svc_method_stream_plausible(const u8 *buf, u32 len)
{
	return svc_stream_parse(buf, len);
}

/*
 * Decode one page as a method stream and execute the pushes it contains.
 *
 * Push buffers are written back to back and pushes can span page
 * boundaries, so there is no reliable "push start" marker to anchor on:
 * decode the whole page as a method stream, carrying decoder state across
 * the methods. Work decoded from pages read through a trusted ring
 * translation is executed at the push's release method (see below); pages
 * decoded from raw sweeps never execute work at all.
 */
/*
 * Last tracking-semaphore VA decoded from a readable push. The pump copies
 * it into the channel so the unreadable-push fallback targets the semaphore
 * the client actually waits on (its pool index is allocated by UVM and does
 * not match the channel rank).
 */
static u64 svc_rel_va_seen;
/*
 * Monotonic count of releases decoded. svc_rel_va_seen alone cannot tell
 * whether a decode produced a release: consecutive pushes on a channel
 * release to the SAME tracking-semaphore VA (UVM's tracker pattern), so the
 * VA is unchanged and the pump read "no release" for every push after the
 * first - holding each one for the full CE grace window. The count changes
 * on every decoded release regardless of its target.
 */
static u32 svc_rel_count;
static u32 svc_fake_rel_log;	/* r576b DIAG: sema-fake witness budget */
static u32 svc_ce_foreign_log;	/* r577: foreign-release refusal witness */
static u32 svc_dbg_streams;
static u32 svc_chan_put_log;
/* ISSUE-0002 (r55): per-rank put-snapshot throttle (ch is a local copy). */
static unsigned long svc_put_log_at[32];
/*
 * ISSUE-0002 (r46 diag): bounded per-session log for the CE USERD discovery
 * decision (svc_chan_userd). Budgets reset in svc_session_flush; 3 attempts
 * per rank, 36 lines per session, so every CE channel of the second client
 * gets logged without a log storm.
 */
static u32 svc_userd_dbg;
static u32 svc_userd_dbg_ch[32];
/*
 * ISSUE-0002 (r47): deferred FB sweep for a CE channel whose layout USERD
 * probe fails at discovery. Session/reset-scoped, scheduled on the first
 * failure (+3 s) and re-run once more (+30 s, after the client's follow-up
 * pushes have landed) to name where the live put/get block actually is.
 */
static u64 svc_userd_sweep_at[32];
static u32 svc_userd_sweep_n[32];
static u32 svc_userd_sweep_log;

/*
 * Schedule the first deferred sweep for a CE rank whose layout USERD probe
 * did not accept. Only once: the pump re-arms the second sweep after the
 * first fires (svc_userd_sweep_n tracks the count).
 */
static void svc_userd_sweep_sched(struct svc_channel *ch)
{
	if (ch->ce_index >= 32)
		return;
	if (svc_userd_sweep_n[ch->ce_index] ||
	    svc_userd_sweep_at[ch->ce_index])
		return;
	svc_userd_sweep_at[ch->ce_index] = jiffies + 3 * HZ;
}

/*
 * Ring of recent GRCE inline-write destinations and their payload bytes
 * (newest at next-1), consumed by the CUDA bridge to locate a launch's
 * argument block inside the QMD parameter bank. The bytes are cached at
 * decode time because the destination VAs are UVM-managed and often cannot
 * be read back (no CPU pagemap, no published page directory, unreliable
 * targeted resolve). Written and read on the service thread only.
 */
struct svc_grce_rec {
	u64 dst_va;
	u32 len;
	u8 data[GSP_BRIDGE_INLINE_BYTES];
};

static struct svc_grce_rec svc_grce_dst_ring[SVC_GRCE_DST_MAX];
static u32 svc_grce_dst_ring_next;

static void svc_counter_learn(struct nv_vgpu_device *vgpu, u32 h, u64 sem_va);
static void svc_pending_add(u64 va, u32 payload, u32 op);
static int svc_rescue_push_page(struct nv_vgpu_device *vgpu,
				struct svc_channel *ch, u64 entry_va,
				u32 entry_len);

/* GR per-channel completion counters: one 16-byte-strided u32 slot per GR
 * channel in a client semaphore page. Releases to this range must be written
 * through the injected-pin-backed exact slot, never through the general
 * content-scanned VA map (which holds stale translations for it). */
#define SVC_COUNTER_VA_LO	0x204000000ULL
#define SVC_COUNTER_VA_HI	0x204100000ULL

static inline bool svc_counter_va(u64 va)
{
	return va >= SVC_COUNTER_VA_LO && va < SVC_COUNTER_VA_HI;
}

/*
 * Apply a decoded release directly to a channel's registered completion
 * counter slot.
 *
 * GR pushes release the client's per-channel completion counter and the client
 * tracks push completion by polling that u32. The release VA is known from the
 * push, but its VA->PA translation may be missing (the counter page is a
 * client UVM allocation that is not in any scanned window) or stale (recycled
 * client), while the slot's guest PA is known exactly: it is registered
 * through the sema_counter parameter from the client's own pagemap. Writing
 * the payload there is what lets the client's wait observe the release
 * regardless of the VA map. Forward-only, so a stale copy of an
 * already-completed push cannot rewind the counter. `inc` selects UVM's
 * increment-release semantics (write cur + payload) instead of the absolute
 * semantics (write payload); GR tracking-semaphore pushes release an
 * increment, and an absolute-only guard drops every increment after the
 * first one because payload == cur.
 */
static void svc_counter_release_apply(struct nv_vgpu_device *vgpu, u32 h,
				      u64 sem_va, u32 payload, bool inc)
{
	unsigned long flags;
	u64 pa = 0;
	u32 cur = 0;
	u32 nv;
	bool skip;
	int i;
	u32 dbg = 0;
	u64 rel_pa = 0;
	u64 cnt_pa = 0;

	if (!h || !payload) {
		/*
		 * A decoded release with a zero payload is dropped here; log
		 * it (bounded per session) so a client waiting on a value
		 * that never arrives is not invisible in the trace.
		 */
		if (gsp_sema_dbg && !payload &&
		    svc.counter_rel_dbg < 256 && sem_va >= SVC_VAS_FLOOR) {
			svc.counter_rel_dbg++;
			pr_info("sema-chan: rel-apply h=0x%x va=0x%llx pay=0 -> dropped\n",
				h, sem_va);
		}
		return;
	}

	/*
	 * The injected pin for the counter page can land a moment after the
	 * first push of a channel is decoded, so the slot may still be
	 * unknown here even though the release VA names it exactly. Resolve
	 * it from the pin table first.
	 */
	if (sem_va >= 0x204000000ULL && sem_va < 0x204100000ULL)
		svc_counter_learn(vgpu, h, sem_va);

	spin_lock_irqsave(&svc.chan_lock, flags);
	for (i = 0; i < SVC_MAX_CHANNELS; i++) {
		if (svc.chan[i].valid && svc.chan[i].vgpu == vgpu &&
		    svc.chan[i].h_object == h) {
			/*
			 * The release targets the slot the push itself named
			 * (release_pa learned from the release VA); the
			 * completion counter publish targets counter_pa, a
			 * different word of the same page (SA-COUNTER
			 * FORENSICS-grv7-counter F1). Fall back to counter_pa
			 * when the release slot could not be resolved.
			 */
			rel_pa = svc.chan[i].release_pa;
			cnt_pa = svc.chan[i].counter_pa;
			pa = rel_pa ? rel_pa : cnt_pa;
			break;
		}
	}
	spin_unlock_irqrestore(&svc.chan_lock, flags);
	/*
	 * C1 (GAP-1 H3/H4): was the apply entered, and with which slot?
	 * Budget 512/session (reset in svc_session_flush); the per-branch
	 * prints below stay on their own counter_rel_dbg budget.
	 */
	if (gsp_sema_dbg && svc.crel_entry_dbg < 512) {
		svc.crel_entry_dbg++;
		pr_info("sema-diag: crel-entry h=0x%x va=0x%llx pay=%u inc=%d rel_pa=0x%llx cnt_pa=0x%llx\n",
			h, sem_va, payload, inc ? 1 : 0, rel_pa, cnt_pa);
	}
	if (!pa) {
		/*
		 * Pool (UVM tracking) semaphores have no counter slot. The
		 * launch path normally writes them through the generic pool
		 * resolver, but it skips the write whenever it believes the
		 * release was already applied (or the word was unreadable at
		 * decode time). A decoded pool release must never be dropped
		 * here: apply it forward-only absolute through the pool
		 * writer - writing the payload when it is ahead of the word
		 * is idempotent for a monotonic tracker, so a duplicate can
		 * never double-count (ISSUE-0002: second-session releases
		 * were lost here and the guest waited forever).
		 */
		if (svc_pool_sem_va(sem_va)) {
			u32 pcur = 0;
			int wrc;

			if (svc_sem_read(vgpu, sem_va, &pcur))
				return;
			/*
			 * Zero = the guest's base write has not landed.
			 * An absolute payload write now is absorbed by
			 * it. Queue instead; the decode already queued
			 * this VA with op=1 for an increment and
			 * svc_pending_add() keeps that first entry.
			 */
			if (!pcur || svc_pool_hold_active()) {
				svc_pending_add(sem_va, payload,
						inc ? 1 : 0);
				return;
			}
			if (payload <= pcur)
				return;
			wrc = svc_sem_write(vgpu, h, sem_va, payload);
			if (!wrc) {
				svc.releases_applied++;
				svc.post_hint_until = jiffies + msecs_to_jiffies(SVC_POST_HINT_MS);
				if (gsp_sema_dbg && svc.counter_rel_dbg < 256) {
					svc.counter_rel_dbg++;
					pr_info("sema-chan: rel-apply h=0x%x va=0x%llx pay=%u cur=%u -> pool rescue\n",
						h, sem_va, payload, pcur);
				}
			}
			return;
		}
		/*
		 * Still no slot: remember the payload so the slot
		 * registration (learn/auto/publish) flushes it. Dropping it
		 * leaves the client's tracker polling a value that never
		 * arrives and its context-init wait expires. Only counter-page
		 * releases are queued here; pool releases (CE channels) have
		 * no counter slot and are delivered by the pool/fake paths.
		 */
		if (sem_va >= 0x204000000ULL && sem_va < 0x204100000ULL) {
			spin_lock_irqsave(&svc.chan_lock, flags);
			for (i = 0; i < SVC_MAX_CHANNELS; i++) {
				if (svc.chan[i].valid &&
				    svc.chan[i].vgpu == vgpu &&
				    svc.chan[i].h_object == h) {
					if (payload >
					    svc.chan[i].pending_rel_pay) {
						svc.chan[i].pending_rel_pay =
							payload;
						svc.chan[i].pending_rel_inc =
							inc ? 1 : 0;
					}
					break;
				}
			}
			spin_unlock_irqrestore(&svc.chan_lock, flags);
			if (gsp_sema_dbg && svc.counter_rel_dbg < 256) {
				svc.counter_rel_dbg++;
				pr_info("sema-chan: rel-apply h=0x%x va=0x%llx pay=%u -> slot pending\n",
					h, sem_va, payload);
			}
		} else if (gsp_sema_dbg && svc.counter_noslot_dbg < 64) {
			svc.counter_noslot_dbg++;
			pr_info("sema-chan: rel-apply h=0x%x va=0x%llx pay=%u -> no slot registered\n",
				h, sem_va, payload);
		}
		return;
	}

	if (svc_read_ap(vgpu, pa, SVC_APERTURE_SYS, &cur, sizeof(cur))) {
		if (gsp_sema_dbg && svc.counter_rel_dbg < 256) {
			svc.counter_rel_dbg++;
			pr_info("sema-chan: rel-apply h=0x%x pa=0x%llx pay=%u -> read failed\n",
				h, pa, payload);
		}
		return;
	}
	/*
	 * Absolute releases must be forward-only (a stale copy of a completed
	 * push must not rewind the counter); increment releases add the
	 * payload, like the generic LAUNCH path does. The jump guard keeps a
	 * bogus payload from teleporting the counter past the client's wait.
	 */
	if (inc)
		skip = payload > 0x100000;
	else
		skip = payload <= cur || payload - cur > 0x100000;
	if (skip) {
		if (gsp_sema_dbg && svc.counter_rel_dbg < 256) {
			svc.counter_rel_dbg++;
			pr_info("sema-chan: rel-apply h=0x%x pa=0x%llx pay=%u cur=%u -> skip\n",
				h, pa, payload, cur);
		}
		return;
	}
	nv = inc ? cur + payload : payload;
	/*
	 * r378: the slot PA was learned from the release VA (or registered
	 * from the client's pagemap) earlier; re-validate it against the
	 * current pin before the 4-byte release lands, so a slot the guest
	 * has since freed/re-homed is never written through the stale page.
	 */
	if (sem_va && !gsp_sema_write_guard(sem_va, pa, SVC_APERTURE_SYS,
					    "counter-rel"))
		return;
	if (svc_write_ap(vgpu, pa, SVC_APERTURE_SYS, &nv, sizeof(nv))) {
		if (gsp_sema_dbg && svc.counter_rel_dbg < 256) {
			svc.counter_rel_dbg++;
			pr_info("sema-chan: rel-apply h=0x%x pa=0x%llx pay=%u cur=%u -> write failed\n",
				h, pa, payload, cur);
		}
		return;
	}
	svc.releases_applied++;
	svc.counter_rel_applied++;
	svc.gr_rel_applied++;
	svc.post_hint_until = jiffies + msecs_to_jiffies(SVC_POST_HINT_MS);
	if (gsp_sema_dbg && svc.counter_rel_dbg < 256) {
		svc.counter_rel_dbg++;
		pr_info("sema-chan: rel-apply h=0x%x pa=0x%llx pay=%u cur=%u -> written\n",
			h, pa, payload, cur);
	}
	(void)dbg;
}

/*
 * Clear a channel's queued release in the authoritative array. The caller of
 * svc_counter_flush_pending() usually works on a pass snapshot, so clearing
 * only the snapshot would let the next pass flush the same payload again -
 * harmless for an absolute release (its guard drops it), but an increment
 * would advance the slot twice.
 */
static void svc_counter_pending_clear(struct nv_vgpu_device *vgpu, u32 h)
{
	unsigned long flags;
	int i;

	if (!h)
		return;
	spin_lock_irqsave(&svc.chan_lock, flags);
	for (i = 0; i < SVC_MAX_CHANNELS; i++) {
		if (svc.chan[i].valid && svc.chan[i].vgpu == vgpu &&
		    svc.chan[i].h_object == h) {
			svc.chan[i].pending_rel_pay = 0;
			svc.chan[i].pending_rel_inc = 0;
			break;
		}
	}
	spin_unlock_irqrestore(&svc.chan_lock, flags);
}

/*
 * Deliver a release that was decoded before the channel's counter slot was
 * registered (see pending_rel_pay). Called whenever a slot becomes known and
 * from the per-pass publish path, so a queued payload lands as soon as the
 * injected pin is visible to the service. An increment-queued payload adds to
 * the slot (UVM INC semantics), an absolute one writes its value.
 */
static void svc_counter_flush_pending(struct nv_vgpu_device *vgpu,
				      struct svc_channel *ch)
{
	u32 payload = ch->pending_rel_pay;
	bool inc = ch->pending_rel_inc;
	u32 cur = 0;
	u32 nv;
	u64 pa = ch->release_pa ? ch->release_pa : ch->counter_pa;

	if (!payload || !pa)
		return;
	if (svc_read_ap(vgpu, pa, SVC_APERTURE_SYS, &cur,
			sizeof(cur)))
		return;
	if (inc) {
		if (payload > 0x100000) {
			ch->pending_rel_pay = 0;
			ch->pending_rel_inc = 0;
			svc_counter_pending_clear(ch->vgpu, ch->h_object);
			return;
		}
	} else if (payload <= cur || payload - cur > 0x100000) {
		ch->pending_rel_pay = 0;
		ch->pending_rel_inc = 0;
		svc_counter_pending_clear(ch->vgpu, ch->h_object);
		if (cur > ch->counter_last)
			ch->counter_last = cur;
		return;
	}
	nv = inc ? cur + payload : payload;
	if (svc_write_ap(vgpu, pa, SVC_APERTURE_SYS, &nv,
			 sizeof(nv)))
		return;
	ch->pending_rel_pay = 0;
	ch->pending_rel_inc = 0;
	svc_counter_pending_clear(ch->vgpu, ch->h_object);
	if (nv > ch->counter_last)
		ch->counter_last = nv;
	svc.releases_applied++;
	svc.counter_rel_applied++;
	svc.gr_rel_applied++;
	svc.post_hint_until = jiffies + msecs_to_jiffies(SVC_POST_HINT_MS);
	if (gsp_sema_dbg && svc.counter_rel_dbg < 256) {
		svc.counter_rel_dbg++;
		pr_info("sema-chan: rel-flush h=0x%x pa=0x%llx pay=%u cur=%u -> written\n",
			ch->h_object, pa, payload, cur);
	}
}

/*
 * In-kernel counter-slot derivation.
 *
 * The authoritative counter translation is the external injected pin, but the
 * pin watcher can land tens of seconds after the first release of a channel
 * (observed: a GR release at 7586.5 s whose counter was only learned at
 * 7609.9 s), and every release queued in that window leaves the client's
 * tracker polling a value that never arrives. On an injected-pin miss,
 * resolve the slot from the module's own translations and register it - but
 * only translations this service already treats as structural truth:
 *
 *  - the page directories the driver itself published (svc_walk_vaspaces),
 *  - the self-discovered directory (svc_walk_discovered; accepted only after
 *    it reproduced several already-known VA->PA pairs), and
 *  - the targeted rm_mem resolve (svc_targeted_resolve; validates the rm_mem
 *    record header for this exact VA).
 *
 * The content-scanned VA map and the learned cache are deliberately NOT
 * consulted: both can hold a stale translation for a counter page, and a
 * write through one lands in a page the client never polls (see
 * svc_counter_autoreg). A successful derivation is proven readable before it
 * is returned, cached per page so the next release does not rescan, and never
 * overrides an injected pin: svc_counter_learn re-checks the pin table first
 * and re-registers when the injected PA differs.
 *
 * Service-thread only (like every other release/decode path); the cache is
 * plain per-page state, mirroring counter_pa's lifetime.
 */
#define SVC_CNT_DER_MAX	16
static struct {
	u64 va_page;
	u64 pa_page;
} svc_cnt_der[SVC_CNT_DER_MAX];
static u32 svc_cnt_der_n;
static u32 svc_cnt_der_log;

static int svc_counter_derive(struct nv_vgpu_device *vgpu, u64 va, u64 *pa_out)
{
	u64 page = va & ~(u64)(SEMA_PAGE_SIZE - 1);
	u64 off = va & (SEMA_PAGE_SIZE - 1);
	u64 pa = 0;
	u32 probe = 0;
	u32 i;
	bool fresh = true;

	for (i = 0; i < svc_cnt_der_n; i++) {
		if (svc_cnt_der[i].va_page == page) {
			pa = svc_cnt_der[i].pa_page | off;
			fresh = false;
			break;
		}
	}
	if (fresh) {
		u64 p = 0;
		int a = SVC_APERTURE_SYS;
		bool ok = false;
		const char *src = "none";

		/*
		 * m177b: first READABLE source wins. The previous chain kept
		 * the first source that merely PRODUCED a translation and then
		 * failed -EIO on an unreadable page without trying the rest:
		 * the published directory can yield a stale/incorrect chain
		 * for a counter VA while the rm_mem-content scan would resolve
		 * it (r194: the counter page 0x20400f000 never resolved; its
		 * walk hit probed unreadable and targeted was never reached).
		 */
		if (!svc_walk_vaspaces(vgpu, page, &p, &a) &&
		    a == SVC_APERTURE_SYS &&
		    !svc_read_ap(vgpu,
				 (p & ~(u64)(SEMA_PAGE_SIZE - 1)) | off,
				 SVC_APERTURE_SYS, &probe, sizeof(probe))) {
			ok = true;
			src = "vaspaces";
		}
		if (!ok && !svc_walk_discovered(vgpu, page, &p, &a) &&
		    a == SVC_APERTURE_SYS &&
		    !svc_read_ap(vgpu,
				 (p & ~(u64)(SEMA_PAGE_SIZE - 1)) | off,
				 SVC_APERTURE_SYS, &probe, sizeof(probe))) {
			ok = true;
			src = "discovered";
		}
		if (!ok && !svc_targeted_resolve(vgpu, page, &p) &&
		    !svc_read_ap(vgpu,
				 (p & ~(u64)(SEMA_PAGE_SIZE - 1)) | off,
				 SVC_APERTURE_SYS, &probe, sizeof(probe))) {
			ok = true;
			src = "targeted";
		}
		if (!ok) {
			if (svc_cnt_der_log < 16) {
				svc_cnt_der_log++;
				pr_info("sema-chan: counter page 0x%llx unreadable via vaspaces/discovered/targeted; slot stays pending\n",
					page);
			}
			return -ENOENT;
		}
		pa = (p & ~(u64)(SEMA_PAGE_SIZE - 1)) | off;
		if (svc_cnt_der_log < 16) {
			svc_cnt_der_log++;
			pr_info("sema-chan: counter page 0x%llx resolved via %s (pa=0x%llx)\n",
				page, src, pa);
		}
	}
	/* Read the slot before trusting the mapping: an unreadable page is
	 * not registered, so the caller keeps the "slot pending" fallback. */
	if (svc_read_ap(vgpu, pa, SVC_APERTURE_SYS, &probe, sizeof(probe)))
		return -EIO;
	if (fresh && svc_cnt_der_n < SVC_CNT_DER_MAX) {
		svc_cnt_der[svc_cnt_der_n].va_page = page;
		svc_cnt_der[svc_cnt_der_n].pa_page =
			pa & ~(u64)(SEMA_PAGE_SIZE - 1);
		svc_cnt_der_n++;
	}
	*pa_out = pa;
	return 0;
}

/*
 * Auto-register a GR channel's completion-counter slot from the observed
 * layout, without waiting for a readable push: the client zips its GR
 * channels in ascending handle order onto DESCENDING 16-byte slots, so the
 * rank-r channel's own completion word - the slot its pushes' REPORT_SEM
 * release names, verified for all 20 ranks - is
 * 0x20400fec0 + (SVC_GR_COUNTER_TOTAL-1-r)*0x10. The ascending formula
 * (F1/eea5ea93) registered the completion word of the PAIRED rank (19-r)
 * instead, so svc_counter_publish wrote each channel's ring PUT into
 * another channel's waited word: the busy ctx-init channel rank 16
 * (h=0x5c000059, PUT~94) overwrote rank 3's completion word 0x20400ffc0
 * from 1 to 94 (witness `pub-adv h=0x5c000059 pa=...fc0 val=94 cur=1`),
 * after which the rank-3 stream's own release (payload 1) was
 * forward-only-skipped and its sync never completed (evtest3
 * cudaStreamSynchronize(st[2]); victory_streams_events). The slot PA comes
 * from a host-verified pin or from the in-kernel structural derivation
 * (svc_counter_derive), so the write target is a page the client actually
 * polls.
 */
static void svc_counter_autoreg(struct nv_vgpu_device *vgpu,
				struct svc_channel *ch, int n_gr)
{
	u64 va, pa = 0;
	int ap = SVC_APERTURE_SYS;
	bool derived = false;

	if (ch->engine_type || n_gr <= 0)
		return;
	if (ch->gr_index >= n_gr)
		return;
	va = 0x20400fec0ULL +
	     (u64)(SVC_GR_COUNTER_TOTAL - 1 - ch->gr_index) * 0x10ULL;
	if (ch->counter_pa) {
		/*
		 * FORENSICS-v2 anomaly 6: a slot derived in an earlier pass
		 * can disagree with a later-arriving injected pin (r1:
		 * derived 0x123a43ff0 vs pin-backed 0x123a28ff0, off by
		 * 0x1b000). Injected pins are the authoritative guest truth -
		 * svc_counter_learn re-checks them when a release decodes -
		 * but nothing re-checked them while counter_pa was already
		 * registered and no push had been decoded yet, so a publish
		 * would have advanced a page the client never polls. Re-check
		 * the rank's slot on every pass and re-register on a mismatch
		 * so the publish is proof-gated through the pin.
		 */
		u64 ipa = 0;
		int iap = SVC_APERTURE_SYS;

		if (!svc_ipin_lookup(va, &ipa, &iap) &&
		    iap == SVC_APERTURE_SYS &&
		    (ipa & ~0x3ULL) != ch->counter_pa) {
			unsigned long flags;
			u64 old = ch->counter_pa;
			int j;

			spin_lock_irqsave(&svc.chan_lock, flags);
			ch->counter_pa = ipa & ~0x3ULL;
			for (j = 0; j < SVC_MAX_CHANNELS; j++) {
				if (svc.chan[j].valid &&
				    svc.chan[j].vgpu == vgpu &&
				    svc.chan[j].h_object == ch->h_object) {
					svc.chan[j].counter_pa =
						ch->counter_pa;
					break;
				}
			}
			spin_unlock_irqrestore(&svc.chan_lock, flags);
			pr_info("sema-chan: counter pin override h=0x%x rank=%u pa=0x%llx (was 0x%llx; injected pin is authoritative)\n",
				ch->h_object, ch->gr_index,
				ch->counter_pa, old);
		}
		svc_counter_flush_pending(vgpu, ch);
		return;
	}
	/*
	 * The injected-pin table is the authoritative source; only it may
	 * shadow a self-discovered map entry (which can hold a stale
	 * translation for this VA - a content-scanned page - and a write
	 * there never reaches the client). On a miss, derive the slot
	 * in-kernel from the structural translations and the read-back proof
	 * instead of waiting for the pin watcher; the layout formula only
	 * names which slot belongs to this rank. If no translation exists,
	 * leave counter_pa zero so a later pass registers it.
	 */
	if (svc_ipin_lookup(va, &pa, &ap) || ap != SVC_APERTURE_SYS) {
		if (!gsp_sema_counter_derive ||
		    svc_counter_derive(vgpu, va, &pa))
			return;
		derived = true;
	}
	pa &= ~0x3ULL;
	/*
	 * Never install a slot another live channel already owns: the
	 * rank-derived formula is evaluated while channels are still
	 * registering and can name a slot a lower rank already registered
	 * (observed: rank3 -> rank0's slot ...ec0). The collision makes every
	 * pass flip the slot (svc_counter_learn writes the exact slot, the
	 * pass write-back restores the guess) and the client's tracker never
	 * completes; leave counter_pa zero for a later pass instead.
	 */
	{
		unsigned long flags;
		int j;
		bool collision = false;

		spin_lock_irqsave(&svc.chan_lock, flags);
		for (j = 0; j < SVC_MAX_CHANNELS; j++) {
			if (svc.chan[j].valid &&
			    svc.chan[j].vgpu == vgpu &&
			    svc.chan[j].h_object != ch->h_object &&
			    svc.chan[j].counter_pa == pa) {
				collision = true;
				break;
			}
		}
		if (!collision) {
			/*
			 * Persist the registration into the authoritative
			 * channel array immediately, under the lock, instead
			 * of relying on the pump's end-of-pass write-back:
			 * the pump works on a snapshot and several early
			 * `continue`s (USERD not yet resolvable, ring not
			 * yet readable) skip that write-back. When that
			 * happened every pass re-registered the same slot
			 * (1.17M log lines, noclaim27) and, worse, the
			 * publish path never saw a registered counter
			 * (`pub_calls=0`), so the client's tracker
			 * semaphores were never advanced and cudaMalloc
			 * hung. The authoritative store makes the
			 * registration durable and the log one-shot.
			 */
			ch->counter_pa = pa;
			for (j = 0; j < SVC_MAX_CHANNELS; j++) {
				if (svc.chan[j].valid &&
				    svc.chan[j].vgpu == vgpu &&
				    svc.chan[j].h_object == ch->h_object) {
					svc.chan[j].counter_pa = pa;
					break;
				}
			}
		}
		spin_unlock_irqrestore(&svc.chan_lock, flags);
		if (collision) {
			pr_info_ratelimited("sema-chan: counter auto h=0x%x rank=%u pa=0x%llx rejected (slot owned by another channel; not installed)\n",
					    ch->h_object, ch->gr_index, pa);
			return;
		}
	}
	if (derived)
		pr_info("sema-chan: counter derived h=0x%x rank=%u pa=0x%llx (slot va=0x%llx)\n",
			ch->h_object, ch->gr_index, ch->counter_pa, va);
	else
		pr_info("sema-chan: counter auto h=0x%x rank=%u pa=0x%llx (slot va=0x%llx)\n",
			ch->h_object, ch->gr_index, ch->counter_pa, va);
	svc_counter_flush_pending(vgpu, ch);
}

/*
 * Learn a GR channel's REPORT_SEM release slot from a release VA the push
 * carried (0x20400fXX observed). This is the slot the release write
 * targets (release_pa) and - per the descending layout the autoreg above
 * documents - the channel's own polled completion word, the same slot the
 * autoreg registers as counter_pa; keeping it in its own field preserves
 * the push-named truth even when the registration derive fails, and
 * svc_counter_publish prefers it. An injected pin is the authoritative
 * source; on a miss the slot is derived in-kernel (svc_counter_derive) so
 * the release is authored immediately rather than waiting for the external
 * pin watcher.
 */
static void svc_counter_learn(struct nv_vgpu_device *vgpu, u32 h, u64 sem_va)
{
	unsigned long flags;
	u64 pa = 0;
	int ap = SVC_APERTURE_SYS;
	bool derived = false;
	int i;

	if (!h || sem_va < 0x204000000ULL || sem_va >= 0x204100000ULL)
		return;
	/*
	 * Injected pins first (see svc_counter_autoreg): they stay
	 * authoritative and re-learn when their PA differs, so a pin that
	 * lands after a derived/stale registration still wins. On a miss,
	 * derive from the structural translations only - never from the
	 * content-scanned map or the learned cache, which can hold a stale
	 * page for this VA.
	 */
	if (svc_ipin_lookup(sem_va, &pa, &ap) || ap != SVC_APERTURE_SYS) {
		if (!gsp_sema_counter_derive ||
		    svc_counter_derive(vgpu, sem_va, &pa))
			return;
		derived = true;
	}

	spin_lock_irqsave(&svc.chan_lock, flags);
	for (i = 0; i < SVC_MAX_CHANNELS; i++) {
		if (svc.chan[i].valid && svc.chan[i].vgpu == vgpu &&
		    svc.chan[i].h_object == h) {
			if (svc.chan[i].release_pa != (pa & ~0x3ULL)) {
				svc.chan[i].release_pa = pa & ~0x3ULL;
				svc.chan[i].relearn_n++;
				if (svc.chan[i].relearn_n == 64)
					pr_warn_ratelimited("sema-chan: release re-learn storm h=0x%x n=%u (slot clobbered; UVM will stall)\n",
							    h,
							    svc.chan[i].relearn_n);
				if (derived)
					pr_info("sema-chan: release derived h=0x%x pa=0x%llx (from release va=0x%llx)\n",
						h, pa & ~0x3ULL, sem_va);
				else
					pr_info("sema-chan: release learned h=0x%x pa=0x%llx (from release va=0x%llx)\n",
						h, pa & ~0x3ULL, sem_va);
			}
			/*
			 * r378: keep the VA the slot was learned from so a
			 * late write to release_pa (the stale-recover zero)
			 * can re-validate the target through
			 * gsp_sema_write_guard before it lands.
			 */
			svc.chan[i].release_va = sem_va;
			break;
		}
	}
	spin_unlock_irqrestore(&svc.chan_lock, flags);
}

/*
 * P6b wave-1.5 release-apply helpers: the exact bodies the three release
 * sites used inline, extracted so a deferred record can re-run the same apply
 * from the service thread once the forwarded hardware copy completed (or its
 * window expired). Semantics are identical to the inline code; each returns
 * true only when the generic VA write ran (the LAUNCH site keys its
 * svc_rel_va_seen/svc_rel_count bookkeeping on that, exactly as before).
 * Service-thread only, like every other release path.
 */
static bool svc_rel_apply_906f(struct nv_vgpu_device *vgpu,
			       const struct svc_channel *ch, u64 va,
			       u32 payload, u32 op)
{
	u32 cur = 0;

	if (ch->h_object && svc_counter_va(va)) {
		svc_counter_learn(vgpu, ch->h_object, va);
		svc_counter_release_apply(vgpu, ch->h_object, va, payload,
					  op == HOST_SEM_OP_REDUCTION);
		return false;
	}
	if (!svc_sem_read(vgpu, va, &cur) && payload > cur) {
		svc.pushes_pending++;
		cur = (op == HOST_SEM_OP_REDUCTION) ? cur + payload : payload;
		if (!svc_sem_write(vgpu, ch->h_object, va, cur)) {
			svc.releases_applied++;
			svc.post_hint_until = jiffies + msecs_to_jiffies(SVC_POST_HINT_MS);
			return true;
		}
	}
	return false;
}

static bool svc_rel_apply_reportsem(struct nv_vgpu_device *vgpu,
				    const struct svc_channel *ch, u64 va,
				    u32 payload)
{
	u32 cur = 0;

	if (ch->h_object && svc_counter_va(va)) {
		svc_counter_learn(vgpu, ch->h_object, va);
		svc_counter_release_apply(vgpu, ch->h_object, va, payload,
					  false);
		return false;
	}
	if (svc_sem_read(vgpu, va, &cur)) {
		svc_pending_add(va, payload, 0);
		return false;
	}
	if (payload <= cur)
		return false;
	svc.pushes_pending++;
	if (!svc_sem_write(vgpu, ch->h_object, va, payload)) {
		svc.releases_applied++;
		svc.post_hint_until = jiffies + msecs_to_jiffies(SVC_POST_HINT_MS);
		return true;
	}
	return false;
}

static bool svc_rel_apply_launch(struct nv_vgpu_device *vgpu,
				 const struct svc_channel *ch, u64 sem_va,
				 u32 payload, u32 cur, bool pending,
				 bool inc, bool inc_apply)
{
	/*
	 * P4 (GAP-1 H3): the exact-slot counter delivery runs before every
	 * path that can early-return, so a GR completion-counter release can
	 * never be skipped by the generic write's outcome. The generic
	 * write/learn tail below is skipped entirely for counter VAs: an
	 * increment release is not idempotent, so it must apply exactly once
	 * (the early return here is that exactly-once edge).
	 */
	if (ch->engine_type == 0 && svc_counter_va(sem_va)) {
		if (pending || inc_apply)
			svc.pushes_pending++;
		svc_counter_learn(vgpu, ch->h_object, sem_va);
		svc_counter_release_apply(vgpu, ch->h_object, sem_va, payload,
					  inc && inc_apply);
		return false;
	}
	/*
	 * r506w: generic absolute releases are forward-only by VALUE, whichever
	 * pass discovers the gap. The recorded pending bit came from the
	 * decode's read of the release word, and that read can be blinded by a
	 * stale/crossed landing (r506 witness: a withheld tracker release went
	 * to the flush with pending=0 while the fresh read still showed 0, and
	 * the release was then dropped by the counter fallback below - the
	 * client's tracker never advanced and its stream ground at the 10 s
	 * bound per push). Increments keep the one-shot claim gate (`inc_apply`).
	 */
	if (pending || inc_apply || (!inc && payload > cur)) {
		svc.pushes_pending++;
		if (inc)
			cur += payload;
		else
			cur = payload;
		/*
		 * GR completion counters live in a client semaphore page whose
		 * generic translation can be a stale content-scanned page;
		 * those releases go through the injected-pin-backed exact slot
		 * (svc_counter_learn / svc_counter_release_apply) below.
		 * Counter VAs are handled by the early block above; the check
		 * stays as belt-and-braces for the generic write.
		 */
		if (ch->engine_type == 0 && svc_counter_va(sem_va)) {
			/* handled by the exact-slot path */
		} else if (!svc_sem_write(vgpu, ch->h_object, sem_va, cur)) {
			svc.releases_applied++;
			svc.post_hint_until = jiffies + msecs_to_jiffies(SVC_POST_HINT_MS);
			return true;
		}
	}
	/*
	 * r506w: the exact-slot counter fallback is for COUNTER VAs only. Its
	 * `release_pa ?: counter_pa` fallback writes (and forward-only-skips
	 * against) the channel's REGISTERED slot, which belongs to a different
	 * word - the r506 witness: releases to the tracker VA 0x20480fef0 were
	 * skipped against the polluted PUT counter (cur=96) and lost. For a
	 * non-counter VA the generic write above is the delivery path.
	 */
	if (svc_counter_va(sem_va)) {
		if (ch->engine_type == 0)
			svc_counter_learn(vgpu, ch->h_object, sem_va);
		svc_counter_release_apply(vgpu, ch->h_object, sem_va, payload,
					  inc && inc_apply);
	}
	/*
	 * Stall-class fix (R2): when the decode said this absolute release is
	 * genuinely pending and every write attempt above failed without
	 * queueing, the release must not vanish - retry it through the pending
	 * pass. Increments stay excluded (their one-shot claim makes
	 * re-queueing unsafe until a diag run proves otherwise).
	 */
	if (pending && !inc && !(ch->engine_type == 0 &&
				 svc_counter_va(sem_va)))
		svc_pending_add(sem_va, payload, 0);
	return false;
}

/*
 * P6c completion relay: resolve one deferred release record's target once at
 * record time so the request can hand the engine a page/offset it may
 * program. Fail-open by construction: every miss (parameter off, non-CE
 * channel, GR counter VA, a non-one-word or reduction LAUNCH release, an
 * unresolvable VA, an unreadable word, or a word already at/ahead of the
 * payload) leaves tgt_ok false and the record is software-applied exactly as
 * in wave 1.5. The resolution uses the same svc_resolve_va() the software
 * apply path uses and pins the page via svc_pin_store(), so the work item's
 * later svc_fwd_operand_hpa() resolves the same page. Service-thread only.
 */
static void svc_fwd_relay_note(struct nv_vgpu_device *vgpu,
			       const struct svc_channel *ch,
			       struct svc_fwd_rel *r, u32 launch_dma,
			       bool is_launch)
{
	u64 addr = 0;
	u32 ap = 0;
	u32 cur = 0;

	r->tgt_ok = false;
	r->tgt_kind = 0;
	r->tgt_page = 0;
	r->tgt_off = 0;

	if (!gsp_phys_relay_enabled() || !ch || !ch->engine_type)
		return;
	if (svc_counter_va(r->va))
		return;
	/*
	 * The relay always authors an absolute one-word release (the CE block
	 * writes SET_SEMAPHORE_PAYLOAD and LAUNCH_DMA RELEASE_ONE_WORD), so a
	 * record whose software apply is additive must never be relayed: the
	 * engine would leave the guest word short of the value it waits on.
	 * The LAUNCH increment is excluded by the dma check below; the 906F
	 * REDUCTION op is excluded here.
	 */
	if (!is_launch && r->kind == SVC_FWD_REL_906F &&
	    r->op == HOST_SEM_OP_REDUCTION)
		return;
	if (is_launch) {
		if (DMA_SEMAPHORE_TYPE(launch_dma) !=
		    SEM_RELEASE_ONE_WORD)
			return;
		if (DMA_SEM_REDUCTION_EN(launch_dma) &&
		    DMA_SEM_REDUCTION(launch_dma) == SEM_REDUCTION_INC)
			return;
	}
	if (svc_pool_sem_va(r->va)) {
		if (svc_pool_pa_resolve(vgpu, ch->h_object, r->va, &addr,
					&ap, NULL))
			return;
	} else if (svc_resolve_va(vgpu, r->va, &addr, &ap)) {
		return;
	}
	if (svc_sem_read(vgpu, r->va, &cur))
		return;
	/* Forward-only pre-check: only a word behind the payload is relayed. */
	if (cur >= r->payload)
		return;
	r->tgt_ok = true;
	r->tgt_kind = svc_ap_of(ap);
	r->tgt_page = addr & ~(u64)(SEMA_PAGE_SIZE - 1);
	r->tgt_off = (u32)(addr & (SEMA_PAGE_SIZE - 1));
}

/* Whole-boot budget for the "no forwarded copy" proof line. */
static u32 svc_fwd_rel_direct_log;

/*
 * One rate-limited line per decoded release that was applied directly because
 * no forwarded hardware copy ever engaged (or the bounded hold window expired
 * without one). A decoded release is never left to a copy that will not run;
 * this line is the next-run proof of that path.
 */
static void svc_fwd_rel_direct_note(u32 h, u64 va, u32 payload)
{
	svc.rel_hold_direct++;
	if (svc_fwd_rel_direct_log >= 32)
		return;
	svc_fwd_rel_direct_log++;
	pr_info("vgsp-work: rel-hold direct h=0x%x va=0x%llx pay=%u (no work)\n",
		h, va, payload);
}

/*
 * Accumulate one method run's inline-QMD words; hand a complete 64-word QMD
 * to its consumer. With gsp_phys_gr_forward=0 the consumer is the host CUDA
 * bridge, exactly as before; with the parameter on a trusted decode captures
 * the QMD as the current GR forwarding candidate (svc_gr_cand_capture) and
 * an untrusted sweep still goes to the bridge, so the new path never acts on
 * a content-scanned page. The bridge is then only reached from a
 * request-path fallback, so a forwarded launch is never also handed to the
 * bridge and a refused/failed forward still falls back in order forward ->
 * bridge -> software release. The run may cover the
 * address registers and the data registers as a single INC/NON_INC/ONE_INC
 * method (observed: op=1 count=66 starting at 0x318), so every data word is
 * mapped to its register offset. Each completed QMD resets the accumulator,
 * so a push may carry more than one launch.
 */
/*
 * m164: per-decode QMD witness for the CLASS-2 no-capture hold. Set to the
 * max number of QMD words any accumulator saw during the current
 * svc_decode_stream() call; reset at its top and read by the entry loop's
 * no-capture check. Service-thread only.
 */
static u32 svc_gr_qmd_seen;
static u64 svc_gr_nocap_log;

/*
 * r383: has a launch with this push VA ever been captured? Scans the live
 * candidate ring, the recent-capture history and the r401 session-wide
 * (push_va, hash) seen table. Used by the replayed-QMD dispatch below: a
 * replay whose push was never captured is a launch that would otherwise be
 * silently dropped (the streams2 second-vadd class); a replay of a
 * captured/offered push is the exactly-once no-op. The hash is required
 * for the seen table so a later, DIFFERENT push at the same VA (a loop
 * iteration: same entry words, new content) is never misclassified as
 * seen - the caller only consults this on a true replay anyway.
 */
static bool svc_gr_cand_push_seen(u64 push_va, u64 hash)
{
	u32 i;

	if (!push_va)
		return false;
	for (i = 0; i < SVC_GR_CAND_RING; i++)
		if (svc_gr_cand_ring[i].valid &&
		    svc_gr_cand_ring[i].push_va == push_va)
			return true;
	for (i = 0; i < SVC_GR_CAP_HIST; i++)
		if (svc_gr_cap_hist[i] == push_va)
			return true;
	return svc_gr_seen_lookup(push_va, hash);
}

/*
 * r391f: once-only identity for GRCE inline writes. A push's
 * LOAD_INLINE_DATA runs author bytes into the vidmem shadow; a re-decode of
 * the same push (replay/rescue/rehold) must not re-run them - the target
 * page may have been superseded in between (victory_reduce: the client's
 * cudaMemset inline write re-zeroed the accumulator after the launch's
 * copy-out, the sum=0 class). Keyed by (push_va, push content hash, dst,
 * bytes): the release payload inside every push makes the hash unique per
 * push, so a new client's identical-looking write never collides. Session
 * scoped (cleared by svc_session_flush). Service-thread only.
 *
 * Sizing (r398): the ring must outlive the gap between a push's first
 * execution and its next re-decode. The observed failing case had 76
 * inline writes between the two, which evicted a 64-slot table and let
 * the memset re-run; 8192 slots (256 KB) gives a ~100x margin over the
 * busiest observed burst.
 */
#define SVC_INLINE_ONCE_SLOTS 8192
static struct {
	u64 push_va;
	u64 hash;
	u64 dst;
	u32 bytes;
} svc_inline_once[SVC_INLINE_ONCE_SLOTS];
static u32 svc_inline_once_next;

static bool svc_inline_once_seen(u64 push_va, u64 hash, u64 dst, u32 bytes)
{
	u32 i;

	if (!push_va)
		return false;
	for (i = 0; i < SVC_INLINE_ONCE_SLOTS; i++)
		if (svc_inline_once[i].push_va == push_va &&
		    svc_inline_once[i].hash == hash &&
		    svc_inline_once[i].dst == dst &&
		    svc_inline_once[i].bytes == bytes)
			return true;
	return false;
}

static void svc_inline_once_store(u64 push_va, u64 hash, u64 dst, u32 bytes)
{
	u32 i = svc_inline_once_next++ % SVC_INLINE_ONCE_SLOTS;

	svc_inline_once[i].push_va = push_va;
	svc_inline_once[i].hash = hash;
	svc_inline_once[i].dst = dst;
	svc_inline_once[i].bytes = bytes;
}

static void svc_qmd_accum(struct nv_vgpu_device *vgpu, struct svc_channel *ch,
			  struct svc_push_state *st, u32 addr, u32 count,
			  const u8 *data, const u8 *push, u32 push_len,
			  bool trusted, bool replay)
{
	u32 i;

	for (i = 0; i < count; i++) {
		u32 a = addr + 4 * i;
		u32 v;

		memcpy(&v, data + 4 * i, 4);
		if (a == SVC_QMD_ADDR_A) {
			st->qmd_hi = v;
			st->qmd_have |= 1;
		} else if (a == SVC_QMD_ADDR_B) {
			st->qmd_lo = v;
			st->qmd_have |= 2;
		} else if (a >= SVC_QMD_DATA &&
			   a < SVC_QMD_DATA + SVC_QMD_WORDS * 4) {
			u32 idx = (a - SVC_QMD_DATA) / 4;

			if (!(st->qmd_bits & (1ULL << idx))) {
				st->qmd_bits |= 1ULL << idx;
				st->qmd[idx] = v;
				st->qmd_n++;
			}
		}
	}
	if (st->qmd_n > svc_gr_qmd_seen)
		svc_gr_qmd_seen = st->qmd_n;
	if (st->qmd_have == 3)
		st->qmd_dev_va = (((u64)st->qmd_hi << 32) | st->qmd_lo) << 8;
	if (st->qmd_n == SVC_QMD_WORDS) {
		/*
		 * Static: a 16-entry record array is ~1.2 KB and this is
		 * called from the single service thread only (same reason as
		 * the ops array in svc_decode_stream).
		 */
		static struct gsp_bridge_inline recs[GSP_BRIDGE_INLINE_MAX];
		u32 have, i, n = 0;

		/*
		 * Hand the bridge the recent inline-write destinations and
		 * their cached payload bytes, newest first, so it can find
		 * the argument block CUDA placed inside the QMD parameter
		 * bank (never assume bank+0) without a VA read. The current
		 * push's writes are already in the ring because the QMD run
		 * follows them.
		 */
		have = svc_grce_dst_ring_next < SVC_GRCE_DST_MAX ?
		       svc_grce_dst_ring_next : SVC_GRCE_DST_MAX;
		if (have > GSP_BRIDGE_INLINE_MAX)
			have = GSP_BRIDGE_INLINE_MAX;
		for (i = 0; i < have; i++) {
			u32 idx = (svc_grce_dst_ring_next - 1 - i) %
				  SVC_GRCE_DST_MAX;
			const struct svc_grce_rec *rec = &svc_grce_dst_ring[idx];

			recs[n].dst_va = rec->dst_va;
			recs[n].len = rec->len;
			memcpy(recs[n].data, rec->data, rec->len);
			n++;
		}
		/*
		 * C10 (GAP-2 A5): duplicate destinations in the newest-first
		 * inline capture decide which record wins the backend's
		 * overlay; bounded and unconditional (gsp_sema_dbg is defined
		 * later in the file and this site may not reference it).
		 */
		if (svc_inline_recs_log < 64) {
			u32 dup = 0, a2, b2;

			for (a2 = 0; a2 < n; a2++)
				for (b2 = a2 + 1; b2 < n; b2++)
					if (recs[a2].dst_va ==
					    recs[b2].dst_va)
						dup++;
			svc_inline_recs_log++;
			pr_info("sema-gr: inline recs n=%u dup_dst=%u\n",
				n, dup);
		}
		if (gsp_phys_gr_forward_enabled()) {
			u64 push_hash = (push && push_len) ?
				svc_push_hash(push, push_len) : 0;

			if (trusted && !replay) {
				svc_gr_cand_capture(ch, st, recs, n, push,
						    push_len, st->push_va);
			} else if (trusted && replay &&
				   !svc_gr_cand_push_seen(st->push_va,
							  push_hash)) {
				/*
				 * r383 (streams2 second-vadd class): a
				 * complete QMD first seen on a replay pass
				 * fell through BOTH arms below - the
				 * forward path skips replays and the
				 * bridge arm needs !replay - so the
				 * launch was silently dropped (zero
				 * engine writes, client read stale/zero
				 * outputs). The push VA was never
				 * captured, so capture it now (trusted
				 * content only, as the first-sight path);
				 * a replay of an already captured/offered
				 * launch stays the exactly-once no-op.
				 */
				pr_info("sema-gr: REPLAY-CAPTURE h=0x%x push=0x%llx (complete QMD first seen on a replay pass; no capture on record)\n",
					ch->h_object, st->push_va);
				svc_gr_cand_capture(ch, st, recs, n, push,
						    push_len, st->push_va);
			} else if (replay && svc_gr_nocap_log < 64) {
				svc_gr_nocap_log++;
				pr_info("sema-gr: LAUNCH-SKIP h=0x%x push=0x%llx (replay; already captured=%d trusted=%d)\n",
					ch->h_object, st->push_va,
					svc_gr_cand_push_seen(st->push_va,
							      push_hash),
					trusted);
			} else if (!replay) {
				gsp_cuda_bridge_launch(vgpu, ch->h_object,
						       st->qmd,
						       st->qmd_dev_va,
						       st->push_va, recs, n);
			}
		} else if (!replay) {
			gsp_cuda_bridge_launch(vgpu, ch->h_object, st->qmd,
					       st->qmd_dev_va, st->push_va,
					       recs, n);
		}
		st->qmd_n = 0;
		st->qmd_bits = 0;
		st->qmd_have = 0;
		st->qmd_hdr = 0;
		st->qmd_end = 0;
	}
}

static u64 svc_pass_hash;	/* r391f: this decode pass's push content hash */

/*
 * r481 RISK-REDUCTION diagnostic (default 0): dump the full decoded method
 * stream of the first few large GR-class pushes (len >= 1024) so the launch
 * push's acquire/release method groups (or their absence) are visible
 * verbatim. The streams_events class evidence shows the st2 vadd's copy-in
 * running ~115 ms BEFORE its stream's H2D soft copies; the ordering the
 * driver relied on is only provable by reading the push's own methods.
 * Bounded: gsp_sema_push_raw dumps, at most once per push VA.
 */
unsigned gsp_sema_push_raw;
static u64 svc_pushraw_last_va;
static u32 svc_pushraw_n;

static void svc_push_raw_dump(const u8 *buf, u32 len, u64 push_va,
			      u32 h_object)
{
	u32 off = 0, gi = 0;

	if (!gsp_sema_push_raw || svc_pushraw_n >= gsp_sema_push_raw)
		return;
	if (len < 512 || len > 8192)
		return;
	if (push_va == svc_pushraw_last_va)
		return;
	svc_pushraw_last_va = push_va;
	svc_pushraw_n++;
	pr_info("sema-pushraw: BEGIN h=0x%x va=0x%llx len=%u n=%u\n",
		h_object, push_va, len, svc_pushraw_n);
	while (off + 4 <= len && gi < 160) {
		u32 hdr, op, cnt, subch, addr, v[4] = {0,0,0,0}, k, n;

		memcpy(&hdr, buf + off, 4);
		op = (hdr >> 29) & 0x7;
		cnt = (hdr >> 16) & 0xfff;
		subch = (hdr >> 13) & 0x7;
		addr = (hdr & 0x1fff) << 2;
		n = cnt > 4 ? 4 : cnt;
		for (k = 0; k < n && off + 8 + 4 * k <= len; k++)
			memcpy(&v[k], buf + off + 4 + 4 * k, 4);
		pr_info("sema-pushraw:  [%u] off=0x%x op=%u sub=%u addr=0x%x cnt=%u v0=%08x v1=%08x v2=%08x v3=%08x\n",
			gi, off, op, subch, addr, cnt,
			v[0], v[1], v[2], v[3]);
		if (op == 3 && cnt) {
			off += 4 + cnt * 4;
			gi++;
			continue;
		}
		if (!cnt) {
			gi++;
			off += 4;
			continue;
		}
		if (op == 1) {
			off += 4 + cnt * 4;
			gi++;
			continue;
		}
		{
			u32 p;
			bool found = false;

			for (p = off + 4; p + 4 <= len; p += 4) {
				u32 h2;

				memcpy(&h2, buf + p, 4);
				if (((h2 >> 29) & 0x7) == 1 &&
				    ((h2 >> 16) & 0xfff)) {
					off = p;
					found = true;
					break;
				}
			}
			if (!found)
				off = len;
			gi++;
		}
	}
	pr_info("sema-pushraw: END h=0x%x va=0x%llx consumed=0x%x/%u\n",
		h_object, push_va, off, len);
}

static void svc_decode_stream(struct nv_vgpu_device *vgpu, const u8 *buf,
			      u32 len, u64 page_pa, bool allow_ops,
			      struct svc_channel *ch, u32 entry_idx,
			      u64 push_va, bool trusted, bool replay,
			      u64 *ops_done)
{
	struct svc_push_state st;

	/* r391f: the inline-write once-only key needs the push's identity. */
	svc_pass_hash = svc_push_hash(buf, len);

	/*
	 * r316: pending releases record the channel they were decoded for;
	 * the verified pool resolver is channel-keyed (see svc_pending_add
	 * and the matmul r322 starved/hung note).
	 */
	svc.cur_ch = ch->h_object;
	/*
	 * r34x: the acquire-wait capture is PER RING ENTRY. It used to be
	 * reset only at SET_OBJECT, so a decode pass over a later entry (or
	 * a set of entries, since a held entry is re-decoded after the
	 * sweep walks ahead) leaked its acquire into an earlier entry's
	 * release-site gate: r340 held a D2H copy entry that carries no
	 * acquire at all on a later launch's 'wait for the next tracking
	 * value' (need=85 while the held entry releases 84) - a circular
	 * wait only our own withheld release could ever satisfy, so every
	 * hold expired via the 10 s fallback (wait=4542 etc.). Reset here,
	 * per entry; SET_OBJECT still resets at the push boundary, and the
	 * re-decode re-captures the same waits, so held entries re-evaluate
	 * identically.
	 */
	svc_wait_n = 0;
	svc_wait_rel_va = 0;
	svc_wait_rel_payload = 0;
	svc_wait_rel_off = 0;
	svc_wait_rel_have = false;
	/*
	 * Static for the same reason as svc_handle_chan_dump: a 32-entry ops
	 * array is a ~2 KB frame, and this is called from the single service
	 * thread only.
	 */
	static struct svc_memset_op ops[SVC_MAX_MEMSETS];
	u32 n_ops = 0;
	u32 ops_runs = 0;
	u32 ops_seq = 0;	/* ops appended this pass (sequence numbers) */
	u32 off = 0;

	/* m164: fresh CLASS-2 QMD witness for this decode pass. */
	svc_gr_qmd_seen = 0;

	/*
	 * A false VA->PA pair (the discovered map is content-scanned) can
	 * point a ring entry's push VA at an unrelated page - observed:
	 * GSP firmware pages decoded as a 12700-byte "method stream" whose
	 * fills would have been executed into vidmem. Work may only run
	 * when the buffer starts like a push (first method: op=INC_METHOD,
	 * addr 0, sane count). Releases from such a page still apply, so a
	 * genuinely shifted stream is not lost.
	 */
	if (allow_ops && !trusted && !svc_method_stream_plausible(buf, len)) {
		svc.ops_denied++;
		allow_ops = false;
	}

	/*
	 * r481: verbatim method-stream dump for large GR-class pushes
	 * (default 0 = off). See svc_push_raw_dump.
	 */
	if (gsp_sema_push_raw && ch && !ch->engine_type && len >= 512)
		svc_push_raw_dump(buf, len, push_va, ch->h_object);

	memset(&st, 0, sizeof(st));
	st.push_va = push_va;
	/*
	 * P6b wave 1: clear the guest-forwarding candidate at the start of
	 * every decode pass; the first eligible copy captured below is the one
	 * svc_fwd_request() sees when this pass ends. P6b wave 1.5: the
	 * deferred-release records are per-pass state too. P6b wave 2: the
	 * withheld-copy flag is per-capture state and is cleared with the
	 * candidate (the defer arming below only persists while releases are
	 * actually recorded).
	 */
	svc_fwd_cand.valid = false;
	svc_fwd_cand.skipped = false;
	/*
	 * A fresh (non-replay) trusted decode pass invalidates any previous GR
	 * capture: the pump consumes a capture immediately after the pass that
	 * built it, so anything still here is stale. Replay/rescue decodes
	 * must not wipe a capture the pump has not consumed yet.
	 *
	 * r548: a valid, never-offered candidate is NOT stale - it is a launch
	 * whose forward was DEFERRED (r541/r543 guards, backend busy): the
	 * pump deliberately left it for a bounded retry. Wiping it here let
	 * the retry passes re-decode the entry as a replay (candidate already
	 * captured) and then consume it without any forward or completion
	 * (the r547 saxpy stall: both launches deferred, ring wiped by an
	 * interleaved fresh decode, zero GR LAUNCH / GR-COMPLETE-SW for 16+
	 * minutes). Keep it; the capture path (svc_gr_cand_capture) rotates to
	 * a free ring slot when a different launch needs the current one.
	 */
	if (!replay && trusted && ch->engine_type == 0 &&
	    (!svc_gr_cand.valid || svc_gr_cand.offered))
		memset(&svc_gr_cand, 0, sizeof(svc_gr_cand));
	svc_fwd_rel_n = 0;
	svc_fwd_defer_armed = false;
	svc.pages_decoded++;
	/* Diagnostic: name every push decoded in the post-completion window. */
	if (svc.op_trace_log < (gsp_sema_dbg ? 32768 : 2048) &&
	    time_before(jiffies, svc.op_trace_until)) {
		svc.op_trace_log++;
		pr_info("sema-pushtrace: h=0x%x eng=%u va=0x%llx len=%u allow=%d trusted=%d\n",
			ch->h_object, ch->engine_type, push_va, len,
			allow_ops, trusted);
	}
	/*
	 * fail4: de-windowed decode trace - every push the service looks at,
	 * bounded per session. The windowed/identified-channel diagnostics
	 * above can miss a whole client's push stream (unidentified channel,
	 * no bridge completion to arm the window); this record cannot.
	 */
	/*
	 * fail4 r302: with sema_dbg on the boot-time driver init spends the
	 * 512-line budget long before the run under diagnosis, leaving the
	 * interesting push stream (a later client's copies) invisible. The
	 * debug flag raises the bound so one boot covers init + run.
	 */
	if (svc.pushtrace_all < (gsp_sema_dbg ? 32768 : 512)) {
		svc.pushtrace_all++;
		pr_info("sema-pushall: h=0x%x eng=%u va=0x%llx pa=0x%llx len=%u allow=%d trusted=%d first8=%08x %08x\n",
			ch->h_object, ch->engine_type, push_va, page_pa, len,
			allow_ops, trusted,
			len >= 4 ? *(const u32 *)(buf + 0) : 0,
			len >= 8 ? *(const u32 *)(buf + 4) : 0);
	}
	if (gsp_sema_dbg && svc_dbg_streams < 96) {
		svc_dbg_streams++;
		pr_info("sema-dbg: stream h=0x%x eng=%u va=0x%llx len=%u allow=%d w=%08x %08x %08x %08x %08x %08x %08x %08x\n",
			ch->h_object, ch->engine_type, push_va, len, allow_ops,
			len >= 4 ? *(const u32 *)(buf + 0) : 0,
			len >= 8 ? *(const u32 *)(buf + 4) : 0,
			len >= 12 ? *(const u32 *)(buf + 8) : 0,
			len >= 16 ? *(const u32 *)(buf + 12) : 0,
			len >= 20 ? *(const u32 *)(buf + 16) : 0,
			len >= 24 ? *(const u32 *)(buf + 20) : 0,
			len >= 28 ? *(const u32 *)(buf + 24) : 0,
			len >= 32 ? *(const u32 *)(buf + 28) : 0);
	}

	/*
	 * Payload watch: with sema_copy_pat set, scan the push bytes for the
	 * 8-byte value and name the push that contains it (channel, VA, offset
	 * in the push). This finds the submission carrying a known payload
	 * even when its method encoding is not (yet) decoded into an op.
	 */
	if (gsp_sema_dbg && gsp_sema_copy_pat && svc.push_pat_log < 32) {
		u32 o;

		for (o = 0; o + 8 <= len; o += 4) {
			u64 v;

			memcpy(&v, buf + o, 8);
			if (v == gsp_sema_copy_pat) {
				svc.push_pat_log++;
				pr_info("sema-push-pat: h=0x%x eng=%u va=0x%llx len=%u off=0x%x allow=%d trusted=%d\n",
					ch->h_object, ch->engine_type, push_va, len, o,
					allow_ops, trusted);
				break;
			}
		}
	}

	while (off + 4 <= len) {
		u32 hdr = 0, op, count, subch, addr;
		u32 v0 = 0, v1 = 0, v2 = 0, v3 = 0, v4 = 0;

		memcpy(&hdr, buf + off, 4);
		op = (hdr >> 29) & 0x7;
		count = (hdr >> 16) & 0xfff;
		subch = (hdr >> 13) & 0x7;
		addr = (hdr & 0x1fff) << 2;

		/*
		 * fail4: name every big method-data run and every run whose
		 * address is the LOAD_INLINE_DATA method (any op/subch - the
		 * encoding of the 64 KB H2D upload is what we are pinning).
		 */
		if (gsp_sema_dbg && len >= 8192 && count >= 1024 &&
		    svc.bigrun_log < 128) {
			svc.bigrun_log++;
			pr_info("sema-bigrun: h=0x%x push=0x%llx off=0x%x hdr=0x%08x op=%u cnt=%u subch=%u addr=0x%x have_out=%u out=0x%llx line=%u lcnt=%u w=%08x %08x\n",
				ch->h_object, push_va, off, hdr, op, count, subch,
				addr, st.have_out, st.offset_out, st.line_length,
				st.gr_line_count,
				off + 8 <= len ? *(const u32 *)(buf + off + 4) : 0,
				off + 12 <= len ? *(const u32 *)(buf + off + 8) : 0);
		}
		if (gsp_sema_dbg && len >= 8192 &&
		    (addr == GRCE_M_LOAD_INLINE_DATA || addr == 0x1b8) &&
		    svc.lid_hdr_log < 64) {
			svc.lid_hdr_log++;
			pr_info("sema-lid-hdr: h=0x%x push=0x%llx off=0x%x hdr=0x%08x op=%u cnt=%u subch=%u addr=0x%x trusted=%d allow=%d\n",
				ch->h_object, push_va, off, hdr, op, count, subch,
				addr, trusted, allow_ops);
		}

		/*
		 * GRCE LOAD_INLINE_DATA: a data run (opcode 3) that carries
		 * the DMA source bytes in the push itself. Run the write to
		 * the destination the preceding methods selected.
		 */
		if (op == 3 && subch == 1 && addr == GRCE_M_LOAD_INLINE_DATA &&
		    count && off + 4 + count * 4 <= len) {
			/*
			 * fail4 slot rule: in the UVM upload pushes each
			 * LOAD_INLINE_DATA run fills a whole 32 KB slot - its
			 * data runs from the header to the next run header
			 * (or to the next 0x8000 boundary when this is the
			 * last run), regardless of the count field. A compact
			 * push (no room for a following slot) keeps the
			 * count*4 reading (the small parameter banks). The
			 * old count*4 reading truncated the big runs to half
			 * their slot and left the tail to be misparsed as
			 * methods (the split-upload bug).
			 */
			bool slot_run = (off + 0x8000 < len);
			u32 slot_end = off + 0x8000;
			u32 slot_bytes = 0;
			/*
			 * fail4: the bridge's argument-block search needs the
			 * run's START as its destination; the cursor advance
			 * below must not leak into the rec (an end-of-run
			 * dst_va makes the QMD param patch miss and the
			 * engine never consumes the launch).
			 */
			u64 run_dst = st.offset_out;

			if (slot_run) {
				u32 p;

				for (p = off + 4 + count * 4;
				     p + 4 <= slot_end && p + 4 <= len; p += 4) {
					u32 h2;

					memcpy(&h2, buf + p, 4);
					if (((h2 >> 29) & 0x7) == 3 &&
					    ((h2 >> 13) & 0x7) == 1 &&
					    ((h2 & 0x1fff) << 2) ==
						GRCE_M_LOAD_INLINE_DATA &&
					    ((h2 >> 16) & 0xfff)) {
						slot_end = p;
						break;
					}
				}
				slot_bytes = slot_end - (off + 4);
				if (slot_bytes > 0x8000 - 4)
					slot_bytes = 0x8000 - 4;
			}
			/*
			 * r391f once-only (the sum=0 class): the same
			 * inline write must not run twice for one push
			 * identity. The ops are gated by allow_ops
			 * (entry_replay clears it), but the inline-write
			 * gate `trusted || allow_ops` re-ran the write on
			 * every re-decode (a replay is trusted by
			 * construction): victory_reduce's
			 * cudaMemset(d_sum,0,8) is exactly such an inline
			 * write (observed: `inline write
			 * dst=0x7845ef000000 -> pa=0x7c00000 bytes=8
			 * data8=0` firing 86 us before the D2H readback,
			 * zeroing the accumulator the launch had just
			 * written - the client then read zeros). A coarse
			 * !replay gate is wrong (a push whose first pass
			 * was untrusted must still author its bytes on the
			 * later trusted pass); key the write by
			 * (push_va, push content hash, dst, bytes) - a new
			 * push's release payload makes the hash unique -
			 * and skip only a genuine duplicate. The table is
			 * session-scoped (a new client starts clean).
			 */
			{
				u32 bytes = slot_run ? slot_bytes :
					st.line_length *
					(st.gr_line_count ?
					 st.gr_line_count : 1);
				u32 have = slot_run ? slot_bytes : count * 4;

				if (bytes > have)
					bytes = have;
				/*
				 * r391f once-only (the sum=0 class): the same
				 * inline write must not run twice for one push
				 * identity. The ops are gated by allow_ops
				 * (entry_replay clears it), but the
				 * inline-write gate `trusted || allow_ops`
				 * re-ran the write on every re-decode (a replay
				 * is trusted by construction): victory_reduce's
				 * cudaMemset(d_sum,0,8) is exactly such an
				 * inline write (observed: `inline write
				 * dst=0x7845ef000000 -> pa=0x7c00000 bytes=8
				 * data8=0` firing 86 us before the D2H
				 * readback, zeroing the accumulator the launch
				 * had just written - the client then read
				 * zeros). A coarse !replay gate is wrong (a push
				 * whose first pass was untrusted must still
				 * author its bytes on the later trusted pass);
				 * key the write by (push_va, push content hash,
				 * dst, bytes) - the release payload inside every
				 * push makes the hash unique per push - and skip
				 * only a genuine duplicate. Session-scoped: a new
				 * client starts clean.
				 */
				if ((trusted || allow_ops) && !gsp_sema_skip_ops &&
				    st.have_out && st.line_length && bytes &&
				    !svc_inline_once_seen(push_va, svc_pass_hash,
							  st.offset_out,
							  bytes)) {
					svc_inline_once_store(push_va,
							      svc_pass_hash,
							      st.offset_out,
							      bytes);
					svc_grce_inline_write(vgpu, st.offset_out,
							      buf + off + 4,
							      bytes,
							      ch->h_object);
					/*
					 * fail4: name the header that follows
					 * each big LID run - the split 64 KB
					 * upload's other payload carriers sit
					 * exactly there.
					 */
					if (gsp_sema_dbg && len >= 4096 &&
					    svc.next_hdr_log < 24) {
						u32 noff = off + 4 + count * 4;
						u32 nh = 0, nw = 0;

						if (noff + 4 <= len)
							memcpy(&nh, buf + noff, 4);
						if (noff + 8 <= len)
							memcpy(&nw, buf + noff + 4,
							       4);
						svc.next_hdr_log++;
						pr_info("sema-next-hdr: h=0x%x push=0x%llx after=0x%x cnt=%u nxt_hdr=0x%08x nxt_w0=%08x cursor=0x%llx\n",
							ch->h_object, push_va,
							off, count, nh, nw,
							st.offset_out);
					}
				} else if (gsp_sema_dbg && svc.grce_log < 64) {
					svc.grce_log++;
					pr_info("sema-grce: inline data not run (trusted=%d allow=%d have_out=%d line=%u) h=0x%x\n",
						trusted, allow_ops, st.have_out,
						st.line_length, ch->h_object);
				}
				/*
				 * fail4 (r526): hardware semantics - a
				 * LOAD_INLINE_DATA run advances the destination
				 * cursor by the bytes it carries whether or not
				 * the once-only gate let the write run. Without
				 * this, the consecutive runs of a split upload
				 * all land at the first destination (the old
				 * RAWA bug), and worse: on a re-decode pass where
				 * the gate suppresses the FIRST run, the cursor
				 * stays at the first run's destination and the
				 * SECOND run executes there - its data (the
				 * buffer's bytes 8..16) overwriting offset 0
				 * (the observed tgemm XDIFF: X[0..1] <-
				 * X[2..3], deterministic, every pass). The gate
				 * suppresses the write, not the method stream's
				 * positional semantics.
				 */
				if (bytes)
					st.offset_out += bytes;
			}
			/*
			 * Record the destination and the payload bytes for
			 * the CUDA bridge's argument-block search, whether or
			 * not the write was executed: the launch QMD later in
			 * this push needs them to find where CUDA placed the
			 * kernel arguments in the QMD parameter bank, and the
			 * destination VA may not be readable later.
			 */
			if (st.have_out && run_dst) {
				struct svc_grce_rec *rec =
					&svc_grce_dst_ring[svc_grce_dst_ring_next %
							  SVC_GRCE_DST_MAX];

				rec->dst_va = run_dst;
				rec->len = min_t(u32,
						 slot_run ? slot_bytes : count * 4,
						 GSP_BRIDGE_INLINE_BYTES);
				memcpy(rec->data, buf + off + 4, rec->len);
				svc_grce_dst_ring_next++;
			}
			/*
			 * fail4 slot rule: hop to the next slot's run header
			 * instead of walking the slot's raw tail as methods.
			 */
			off += slot_run ? (slot_end - off) : 4 + count * 4;
			continue;
		}

		/*
		 * fail4: name the moderate op=1 method runs on big pushes -
		 * the split 64 KB upload's payload carriers beyond the LID
		 * class land here (their addr selects the write port).
		 */
		if (gsp_sema_dbg && len >= 4096 && op == 1 &&
		    count >= 16 && count <= 1023 && svc.mystery_log < 48) {
			svc.mystery_log++;
			pr_info("sema-mystery: h=0x%x push=0x%llx off=0x%x hdr=0x%08x cnt=%u subch=%u addr=0x%x have_out=%u out=0x%llx line=%u lcnt=%u w=%08x %08x %08x\n",
				ch->h_object, push_va, off, hdr, count, subch,
				addr, st.have_out, st.offset_out,
				st.line_length, st.gr_line_count,
				off + 8 <= len ? *(const u32 *)(buf + off + 4) : 0,
				off + 12 <= len ? *(const u32 *)(buf + off + 8) : 0,
				off + 16 <= len ? *(const u32 *)(buf + off + 12) : 0);
		}

		if (op == 4 || op == 7) {
			/* Header-only methods (immediate data in the header
			 * for op 4; end-of-push segment for op 7). */
			off += 4;
			continue;
		}

		if ((op != 1 && op != 3 && op != 5) || !count || count > 0xfff ||
		    off + 4 + count * 4 > len) {
			off += 4;	/* resync */
			continue;
		}

		/*
		 * CUDA launch (C5C0 compute class, subchannel >= 1): capture
		 * the inline-QMD method run for the host CUDA bridge. The run
		 * is skipped whole exactly as before (release/decode behaviour
		 * is untouched); a completed 64-word QMD queues a daemon job.
		 *
		 * The QMD run's address window [0x318, 0x420) OVERLAPS the
		 * C5B5 copy-class operand methods OFFSET_OUT_UPPER/LOWER
		 * (0x408/0x40c), LINE_LENGTH_IN (0x418) and LINE_COUNT
		 * (0x41c): CUDA binds the copy class on subchannel 4 of the
		 * same compute channel for its small copies (observed:
		 * `c0810120` SET_REMAP_CONST_A, `02810220` OFFSET_OUT count 2,
		 * `06810120` LINE_LENGTH_IN 0x2000, `c0800120` LAUNCH_DMA
		 * 0x586, `c0800120` SET_SEMAPHORE_A on the counter slot). The
		 * old unconditional `subch >= 1` intercept swallowed those
		 * operands as QMD words: the LAUNCH_DMA created no copy op,
		 * the copy never ran, yet the SET_REPORT_SEMAPHORE release
		 * still applied, so the guest read stale/zero data while its
		 * wait cleared (the invisible DtoH read-back).
		 *
		 * Only accumulate once the run has declared itself a QMD
		 * submission by carrying the ADDRESS_A/B methods; otherwise a
		 * method in this window belongs to another class's space and
		 * must fall through to the CE decoder.
		 */
		if (ch->engine_type == 0 && subch >= 1 &&
		    (gsp_cuda_bridge_enabled() ||
		     gsp_phys_gr_forward_enabled()) &&
		    addr >= SVC_QMD_ADDR_A &&
		     addr <= SVC_QMD_DATA + (SVC_QMD_WORDS - 1) * 4 &&
		    (st.qmd_have ||
		     (addr <= SVC_QMD_ADDR_B && addr + count * 4 > SVC_QMD_ADDR_A))) {
			if (!st.qmd_end) {
				st.qmd_hdr = off;
				st.qmd_end = off + 4 + count * 4;
			}
			svc_qmd_accum(vgpu, ch, &st, addr, count,
				      buf + off + 4, buf, len, trusted, replay);
			off += 4 + count * 4;
			continue;
		}

		if (op == 3 || op == 5) {
			/*
			 * NON_INC / ONE_INC methods carry their own data
			 * words. Skip the method whole: resyncing word by
			 * word through the data misreads payload words as
			 * headers (observed: a NON_INC block whose data
			 * held INC-shaped words queued a bogus LAUNCH_DMA).
			 * No release is decoded from these encodings.
			 */
			if (gsp_sema_dbg && len >= 8192 && count >= 1024 &&
			    svc.skiprun_log < 64) {
				svc.skiprun_log++;
				pr_info("sema-skiprun: h=0x%x push=0x%llx off=0x%x hdr=0x%08x op=%u cnt=%u subch=%u addr=0x%x trusted=%d allow=%d\n",
					ch->h_object, push_va, off, hdr, op,
					count, subch, addr, trusted, allow_ops);
			}
			off += 4 + count * 4;
			continue;
		}

		if (count >= 1)
			memcpy(&v0, buf + off + 4, 4);
		if (count >= 2)
			memcpy(&v1, buf + off + 8, 4);
		if (count >= 3)
			memcpy(&v2, buf + off + 12, 4);
		if (count >= 4 && off + 20 <= len)
			memcpy(&v3, buf + off + 16, 4);
		if (count >= 5 && off + 24 <= len)
			memcpy(&v4, buf + off + 20, 4);

		/*
		 * OFFSET_IN_UPPER/LOWER and OFFSET_OUT_UPPER/LOWER are
		 * contiguous (0x400..0x40c) and the driver pushes them as a
		 * single INC_METHOD run (count 2 or 4). Apply every word of
		 * the run, otherwise the low halves stay zero.
		 */
		if (addr >= CE_M_OFFSET_IN_UPPER &&
		    addr <= CE_M_OFFSET_OUT_LOWER) {
			u32 vv[4] = { v0, v1, v2, 0 };
			u32 k, n = count > 4 ? 4 : count;

			if (n == 4)
				memcpy(&vv[3], buf + off + 16, 4);
			for (k = 0; k < n; k++) {
				switch (addr + 4 * k) {
				case CE_M_OFFSET_IN_UPPER:
					st.offset_in =
						(st.offset_in & 0xffffffffULL) |
						((u64)(vv[k] & 0x1ffff) << 32);
					st.have_in = 1;
					break;
				case CE_M_OFFSET_IN_LOWER:
					st.offset_in =
						(st.offset_in & ~0xffffffffULL) |
						vv[k];
					st.have_in = 1;
					break;
				case CE_M_OFFSET_OUT_UPPER:
					st.offset_out =
						(st.offset_out & 0xffffffffULL) |
						((u64)(vv[k] & 0x1ffff) << 32);
					st.have_out = 1;
					break;
				case CE_M_OFFSET_OUT_LOWER:
					st.offset_out =
						(st.offset_out & ~0xffffffffULL) |
						vv[k];
					st.have_out = 1;
					break;
				default:
					break;
				}
			}
			off += 4 + count * 4;
			continue;
		}

		if (subch == 0 && addr == 0) {
			/* SET_OBJECT on the channel subchannel: a push starts */
			n_ops = 0;
			memset(&st, 0, sizeof(st));
			/* r336/r34x: new push, new acquire set + release mirror */
			svc_wait_n = 0;
			svc_wait_rel_va = 0;
			svc_wait_rel_payload = 0;
			svc_wait_rel_off = 0;
			svc_wait_rel_have = false;
			off += 4 + count * 4;
			continue;
		}

		if (addr == HOST_M_SEM_ADDR_LO && count >= 5) {
			u64 va = ((u64)(v1 & 0xff) << 32) |
				 (u64)(v0 & 0xfffffffc);
			u32 payload = v2;
			u32 op = v4 & 0x7;

			if ((op == HOST_SEM_OP_RELEASE ||
			     op == HOST_SEM_OP_REDUCTION) && payload &&
			    va >= SEMA_VA_LO && va < SEMA_VA_HI) {
				if (page_pa)
					svc_mark_hot(page_pa);
				svc.pushes_seen++;
				st.rel_va = va;
				st.rel_payload = payload;
				svc_wait_rel_va = va;
				svc_wait_rel_payload = payload;
				svc_wait_rel_off = off;
				svc_wait_rel_have = true;
				st.have_rel = 1;
				svc_rel_va_seen = va;
				svc_rel_count++;
				/* The push's work always runs; see the
				 * REPORT_SEM comment below. */
				if (allow_ops && n_ops && !gsp_sema_skip_ops) {
					svc_run_ops(vgpu, ops, n_ops, ch->h_object,
						    ops_done, ops_seq - n_ops,
						    entry_idx, svc_pass_hash);
					svc.ring_ops++;
					ops_runs++;
				}
				/* r566: a held entry's unexecuted device-dst
				 * copies must be visible to the launch guard. */
				if (svc.op_tr_pending)
					svc_dstpend_note_ops(ops, n_ops,
							     ops_seq - n_ops,
							     ops_done);
				n_ops = 0;
				/*
				 * A release to a GR completion counter must go
				 * through the injected-pin-backed exact slot:
				 * the general map's translation for that VA is
				 * frequently stale or absent (the counter page
				 * is a client UVM allocation outside every
				 * scanned window), and a dropped release leaves
				 * the client's tracker polling forever.
				 *
				 * P6b wave 1.5: with a forwarding candidate
				 * captured and the deferral knob on, record the
				 * release instead of applying it; the pump
				 * applies it once the forwarded copy completes.
				 * The pre-apply bookkeeping above is unchanged;
				 * only the apply moves. Overflow applies inline.
				 */
				/*
				 * ISSUE-0002 (r62/r65): an unresolved operand
				 * of this pass holds the entry. Order matters:
				 * a captured forwarding candidate owns the
				 * release (the forwarded hardware copy's
				 * completion is the delivery edge - r65: a
				 * software apply here let the client pass the
				 * launch-completion wait while the physical
				 * launch was still in flight and later timed
				 * out, so the client read zeros); only when no
				 * candidate is captured does the operand hold
				 * own the release, and then it is recorded
				 * instead of applied so the client cannot pass
				 * it before the retried op runs.
				 */
				{
					struct svc_fwd_rel or;

					memset(&or, 0, sizeof(or));
					or.kind = SVC_FWD_REL_906F;
					or.op = (u8)op;
					or.va = va;
					or.payload = payload;
					or.entry_idx = entry_idx;
					if (svc_fwd_defer_arm() &&
					    !svc.op_tr_pending) {
						svc_opdef_drop(vgpu, ch,
							       entry_idx);
						if (svc_fwd_rel_n < SVC_FWD_REL_MAX) {
							struct svc_fwd_rel *r =
								&svc_fwd_rel[svc_fwd_rel_n++];

							r->kind = SVC_FWD_REL_906F;
							r->op = (u8)op;
							r->inc_claimed = 0;
							r->va = va;
							r->payload = payload;
							r->entry_idx = entry_idx;
							r->dma = 0;
							svc_fwd_relay_note(vgpu, ch, r,
									   0, false);
							svc_fwd_defer_armed = true;
							svc.fwd_rel_deferred++;
						} else {
							/*
							 * P6b wave 2: an
							 * overflowed release
							 * still applies inline;
							 * author a withheld
							 * candidate first.
							 */
							svc.fwd_rel_overflow++;
							svc_fwd_soft_copy_inline(vgpu);
							svc_rel_apply_906f(vgpu, ch,
									   va, payload,
									   op);
						}
					} else if (svc_opdef_release(vgpu, ch,
								     entry_idx,
								     replay, &or)) {
						/*
						 * Held with the entry (or an
						 * earlier set was applied
						 * here): no inline apply.
						 */
					} else {
						svc_rel_apply_906f(vgpu, ch,
								   va, payload, op);
					}
				}
			} else if (op != HOST_SEM_OP_RELEASE &&
				   va >= SEMA_VA_LO && va < SEMA_VA_HI) {
				/*
				 * r336/r34x: C56F SEM_EXECUTE acquire ops
				 * (0 = ACQUIRE/equal, 2 = strict GEQ,
				 * 3 = circular GEQ, 4 = AND, 5 = NOR).
				 * Core CUDA starts its compute-channel
				 * pushes with one of these to wait for a
				 * progress counter (observed:
				 * [LO=0x0400ffd0][HI=2][pay=4][0][0x1003] on
				 * the D2H readback push - ACQ_CIRC_GEQ on
				 * the channel counter 0x20400ffd0).
				 * svc_run_ops honors every captured acquire
				 * of this entry before running its work, so
				 * a copy cannot execute ahead of the
				 * dependency it waits on (the streams2
				 * readback-before-scale class). Capturing
				 * into the per-entry list (instead of a
				 * single last-wait global) is what stops a
				 * later entry's acquire from gating an
				 * earlier entry (the r340 over-hold).
				 * PAYLOAD_SIZE 64BIT (execute bit 24) is
				 * captured on the low word only; every
				 * observed CUDA acquire is 32-bit.
				 */
				if (svc_wait_n < SVC_WAIT_MAX) {
					struct svc_wait_op *w =
						&svc_waits[svc_wait_n++];

					w->va = va;
					w->payload = payload;
					w->op = (u8)op;
					w->off = off;
				} else {
					svc_wait_ovf++;
				}
			}
			off += 4 + count * 4;
			continue;
		}

		/*
		 * SET_REPORT_SEMAPHORE_A..D (all TURING+ classes): one run of
		 * four words {offset_upper, offset_lower, payload, operation}
		 * or the same words written one at a time. A RELEASE operation
		 * ends the push: run the collected work, then write the
		 * payload to the semaphore (forward progress only, so recycled
		 * buffers stay harmless).
		 */
		if (addr >= HOST_M_REPORT_SEM_A && addr <= HOST_M_REPORT_SEM_D) {
			u32 vv[4] = { v0, v1, v2, v3 };
			u32 k, n = count > 4 ? 4 : count;

			for (k = 0; k < n; k++) {
				switch (addr + 4 * k) {
				case HOST_M_REPORT_SEM_A:
					st.rs_upper = vv[k] & 0xff;
					st.have_rs_addr = 1;
					break;
				case HOST_M_REPORT_SEM_B:
					st.rs_lower = vv[k];
					st.have_rs_addr = 1;
					break;
				case HOST_M_REPORT_SEM_C:
					st.rs_payload = vv[k];
					st.have_rs_payload = 1;
					break;
				case HOST_M_REPORT_SEM_D: {
					u64 va;

					if ((vv[k] & HOST_RS_OP_MASK) !=
							HOST_RS_OP_RELEASE ||
					    !st.have_rs_addr ||
					    !st.have_rs_payload ||
					    !st.rs_payload)
						break;
					va = ((u64)st.rs_upper << 32) |
					     st.rs_lower;
					if (va < SEMA_VA_LO || va >= SEMA_VA_HI)
						break;
					if (page_pa)
						svc_mark_hot(page_pa);
					svc.pushes_seen++;
					st.rel_va = va;
					st.rel_payload = st.rs_payload;
					svc_wait_rel_va = va;
					svc_wait_rel_payload = st.rs_payload;
					svc_wait_rel_off = off;
					svc_wait_rel_have = true;
					st.have_rel = 1;
					svc_rel_va_seen = va;
					svc_rel_count++;
					/*
					 * The push's collected work always runs on
					 * real hardware; the semaphore release only
					 * orders observers of it. Execute it here,
					 * before (and independently of) the release
					 * bookkeeping below - gating the work on the
					 * release's translatability or on the semaphore
					 * value being behind drops the page-table
					 * writes that create those very translations
					 * (UVM CE memsets into vidmem) and marks
					 * already-advanced tracking semaphores stale.
					 * Ops are only ever collected from pushes read
					 * through a trusted ring translation, so this
					 * cannot run swept-RAM false positives.
					 */
				if (allow_ops && n_ops && !gsp_sema_skip_ops) {
					svc_run_ops(vgpu, ops, n_ops, ch->h_object,
						    ops_done, ops_seq - n_ops,
						    entry_idx, svc_pass_hash);
					svc.ring_ops++;
					ops_runs++;
				}
					if (svc.op_tr_pending)
						svc_dstpend_note_ops(ops, n_ops,
								     ops_seq - n_ops,
								     ops_done);
					n_ops = 0;
					/*
					 * ISSUE-0002 (r62/r65): a captured
					 * forwarding candidate owns the
					 * release (the hardware completion
					 * is the delivery edge); only
					 * without one does the operand hold
					 * own it, and then it is recorded
					 * instead of applied.
					 */
					if (svc_fwd_defer_arm()) {
						svc_opdef_drop(vgpu, ch,
							       entry_idx);
						if (svc_fwd_rel_n < SVC_FWD_REL_MAX) {
							struct svc_fwd_rel *r =
								&svc_fwd_rel[svc_fwd_rel_n++];

							r->kind = SVC_FWD_REL_REPORTSEM;
							r->op = 0;
							r->inc_claimed = 0;
							r->va = va;
							r->payload = st.rs_payload;
							r->entry_idx = entry_idx;
							r->dma = 0;
							svc_fwd_relay_note(vgpu, ch,
									   r, 0,
									   false);
							svc_fwd_defer_armed = true;
							svc.fwd_rel_deferred++;
							break;
						}
						/*
						 * P6b wave 2: an overflowed
						 * release still applies
						 * inline; author a withheld
						 * candidate first.
						 */
						svc.fwd_rel_overflow++;
						svc_fwd_soft_copy_inline(vgpu);
					} else {
						struct svc_fwd_rel or;

						memset(&or, 0, sizeof(or));
						or.kind = SVC_FWD_REL_REPORTSEM;
						or.va = va;
						or.payload = st.rs_payload;
						or.entry_idx = entry_idx;
						if (svc_opdef_release(vgpu, ch,
								      entry_idx,
								      replay, &or))
							break;
					}
					svc_rel_apply_reportsem(vgpu, ch, va,
								st.rs_payload);
					break;
				}
				default:
					break;
				}
			}
			off += 4 + count * 4;
			continue;
		}

		/*
		 * The CE semaphore/memset methods arrive on the copy subchannel
		 * (4) on a CE channel, but CUDA's push library also binds the
		 * copy class (0xc5b5) on subchannel 0 of a compute channel to
		 * carry the same method groups (the work-submission pushes that
		 * release the client tracker semaphores). Accept both.
		 */
		/*
		 * GRCE (compute class) operand methods on subchannel 1. State
		 * is collected here and consumed by the LOAD_INLINE_DATA run
		 * above; the channel's SET_REPORT_SEMAPHORE release is handled
		 * by the shared branch before this point.
		 */
		if (subch == 1) {
			switch (addr) {
			case GRCE_M_LINE_LENGTH_IN:
				st.line_length = v0;
				if (count >= 2)
					st.gr_line_count = v1;
				break;
			case GRCE_M_LINE_COUNT:
				st.gr_line_count = v0;
				break;
			case GRCE_M_OFFSET_OUT_UPPER:
				st.offset_out =
					(st.offset_out & 0xffffffffULL) |
					((u64)(v0 & 0x1ffff) << 32);
				st.have_out = 1;
				if (count >= 2) {
					st.offset_out =
						(st.offset_out &
						 ~0xffffffffULL) | v1;
				}
				break;
			case GRCE_M_OFFSET_OUT:
				st.offset_out =
					(st.offset_out & ~0xffffffffULL) | v0;
				st.have_out = 1;
				break;
			case GRCE_M_LAUNCH_DMA:
				/*
				 * Compute-class DMA launch: the other possible
				 * encoding for a copy issued on a GR channel.
				 * Dump it (bounded), with the accumulated
				 * operand state, so one run covers both the
				 * C5B5 and the GRCE copy shapes.
				 */
				if (gsp_sema_dbg &&
				    svc.xfer_raw_log < 48) {
					u32 dl = len < 192 ? len : 192;

					svc.xfer_raw_log++;
					pr_info("sema-xfer-raw: grce h=0x%x push=0x%llx len=%u off=0x%x v0=0x%x v1=0x%x out=0x%llx line=%u cnt=%u have_out=%u %*phN\n",
						ch->h_object, push_va, len,
						off, v0, v1, st.offset_out,
						st.line_length,
						st.gr_line_count,
						st.have_out, dl, buf);
				}
				break;
			default:
				break;
			}
			off += 4 + count * 4;
			continue;
		}

		if (subch != 0 && subch != 4) {
			off += 4 + count * 4;
			continue;
		}
		switch (addr) {
		case CE_M_SET_SEMAPHORE_A:
			st.sem_va_hi = v0;
			if (count >= 3) {
				st.sem_va_lo = v1;
				st.sem_payload = v2;
				st.have_sem = 1;
			}
			break;
		case CE_M_SET_SEMAPHORE_B:
			st.sem_va_lo = v0;
			st.have_sem = 1;
			break;
		case CE_M_SET_SEMAPHORE_PAY:
			st.sem_payload = v0;
			st.have_sem = 1;
			break;
		case CE_M_SET_REMAP_CONST_A:
			/*
			 * r343 FILL instrument: a fill-shaped LAUNCH_DMA
			 * (REMAP_ENABLE + destination PITCH, OFFSET_OUT and
			 * no OFFSET_IN) needs this constant to build its op.
			 * The 8MB-memset class (memcpy_roundtrip all-bad,
			 * victory_memset2d) shows fill-shaped launches with
			 * have_remap=0 that decode nothing and are consumed
			 * silently. Log every decode (bounded) so one run
			 * captures the real run shape even when the count
			 * guard below cannot use it.
			 */
			if (svc_remapconst_log < 256) {
				svc_remapconst_log++;
				pr_info("sema-remapconst: h=0x%x push=0x%llx off=0x%x count=%u v0=0x%x v1=0x%x v2=0x%x trusted=%d allow=%u\n",
					ch->h_object, push_va, off, count,
					v0, count >= 2 ? v1 : 0u,
					count >= 3 ? v2 : 0u, trusted, allow_ops);
			}
			if (count >= 3) {
				st.remap_a = v0;
				st.remap_b = v1;
				st.remap_comp = v2;
				st.have_remap = 1;
				st.have_remap_a = 1;
				st.have_remap_b = 1;
				st.have_remap_c = 1;
			} else if (count >= 1) {
				/*
				 * r365: the driver also pushes the fill constants
				 * as SEPARATE count=1 methods (the CE
				 * page-table fills carry only SET_REMAP_CONST_A
				 * with A=0). Capture the individual parts but do
				 * NOT set have_remap: r365b proved that letting
				 * these pass the fill guard executes below-floor
				 * window fills (0x2000c0xxx, 0x204020000) whose
				 * svc_fill resolution landed in GUEST RAM and
				 * zeroed slab pages (guest kernel GPF in
				 * kmem_cache_alloc -> panic at ~75 s). The
				 * window fills only run behind gsp_sema_winfill
				 * with the correct resolution proven first.
				 */
				st.remap_a = v0;
				st.have_remap_a = 1;
			}
			break;
		case CE_M_SET_REMAP_CONST_B:
			if (count >= 1) {
				st.remap_b = v0;
				st.have_remap_b = 1;
			}
			break;
		case CE_M_SET_REMAP_COMPONENTS:
			if (count >= 1) {
				st.remap_comp = v0;
				st.have_remap_c = 1;
			}
			break;
		case CE_M_SET_SRC_PHYS_MODE:
			st.src_phys_mode = v0 & 0x3;
			st.have_src_mode = 1;
			break;
		case CE_M_SET_DST_PHYS_MODE:
			st.dst_phys_mode = v0 & 0x3;
			st.have_dst_mode = 1;
			break;
		case CE_M_LINE_LENGTH_IN:
			st.line_length = v0;
			/*
			 * r458 THE memset2d root cause: the driver encodes
			 * LINE_LENGTH_IN (0x418) and the adjacent LINE_COUNT
			 * (0x41c) as ONE count=2 method group - observed raw
			 * push bytes `20028106 00001000 00000100` = header
			 * (subch 4, count 2, addr 0x418), line length 4096,
			 * line count 0x100 = 256. Reading only v0 left
			 * line_count = 0, so the 2D-copy builder below took
			 * the single-row path: one 4 KB op per push, and a
			 * 4 MB cudaMemcpy2D delivered exactly one page per
			 * 1 MB block (memset2d probe: per-MB ok=4096,
			 * bad=12.5M/12.58M). The GRCE variant below has
			 * always decoded the count=2 form; the CE path did
			 * not.
			 */
			if (count >= 2)
				st.line_count = v1;
			break;
		/* r402: 2D geometry (cudaMemset2D / cudaMemcpy2D). */
		case CE_M_LINE_COUNT:
			st.line_count = v0;
			break;
		case CE_M_PITCH_IN:
			st.pitch_in = v0 & 0xffffff;
			st.have_pitch_in = 1;
			break;
		case CE_M_PITCH_OUT:
			st.pitch_out = v0 & 0xffffff;
			st.have_pitch_out = 1;
			break;
		case CE_M_LAUNCH_DMA: {
			u32 dma = v0;
			u32 transfer = DMA_DATA_TRANSFER_TYPE(dma);
			u32 n_ops_before = n_ops;

			if (gsp_sema_dbg &&
			    svc.lda_log < (gsp_sema_ops_log > 48 ? gsp_sema_ops_log : 48)) {
				svc.lda_log++;
				pr_info("sema-lda: h=0x%x eng=%u push=0x%llx inj=%u allow=%u dma=0x%08x xfer=%u remap=%u dpitch=%u dstphys=%u srcphys=%u sem=%u out=0x%llx in=0x%llx line=%u have_out=%u have_in=%u have_remap=%u have_sem=%u ops=%u\n",
					ch->h_object, ch->engine_type, push_va,
					trusted, allow_ops, dma, transfer,
					DMA_REMAP_ENABLE(dma),
					DMA_DST_MEMORY_LAYOUT_PITCH(dma),
					DMA_DST_TYPE_PHYSICAL(dma),
					DMA_SRC_TYPE_PHYSICAL(dma),
					DMA_SEMAPHORE_TYPE(dma),
					st.offset_out, st.offset_in,
					st.line_length, st.have_out, st.have_in,
					st.have_remap, st.have_sem, n_ops);
			}
			/* Diagnostic: full operand state in the post-completion
			 * window (or for high device VAs), bounded. */
			if (svc.op_trace_log < (gsp_sema_dbg ? 32768 : 2048) && ch->h_object &&
			    (time_before(jiffies, svc.op_trace_until) ||
			     st.offset_out >= SVC_VAS_FLOOR ||
			     st.offset_in >= SVC_VAS_FLOOR)) {
				svc.op_trace_log++;
				pr_info("sema-ldatrace: h=0x%x eng=%u push=0x%llx inj=%u allow=%u dma=0x%08x xfer=%u dstphys=%u srcphys=%u smode=%u dmode=%u out=0x%llx in=0x%llx line=%u have_out=%u have_in=%u have_remap=%u have_sem=%u ops=%u\n",
					ch->h_object, ch->engine_type, push_va,
					trusted, allow_ops, dma, transfer,
					DMA_DST_TYPE_PHYSICAL(dma),
					DMA_SRC_TYPE_PHYSICAL(dma),
					st.have_src_mode, st.have_dst_mode,
					st.offset_out, st.offset_in,
					st.line_length, st.have_out, st.have_in,
					st.have_remap, st.have_sem, n_ops);
			}

			/*
			 * A transfer-shaped launch with no decoded operands is
			 * invisible today: the copy never runs, yet the push's
			 * release still applies, so the guest reads stale data
			 * while its wait clears. Dump the whole push once for a
			 * bounded number of such launches so the operand
			 * encoding (or its absence) is on record.
			 */
			if (transfer != 0 && gsp_sema_dbg &&
			    svc.xfer_raw_log < 48 &&
			    (!st.have_out || !st.line_length)) {
				u32 dl = len < 192 ? len : 192;

				svc.xfer_raw_log++;
				pr_info("sema-xfer-raw: h=0x%x eng=%u push=0x%llx len=%u off=0x%x dma=0x%08x line=%u out=0x%llx in=0x%llx have_out=%u have_in=%u %*phN\n",
					ch->h_object, ch->engine_type, push_va,
					len, off, dma, st.line_length,
					st.offset_out, st.offset_in,
					st.have_out, st.have_in, dl, buf);
			}

			if (allow_ops && transfer != 0 && st.line_length &&
			    st.have_out) {
				/*
				 * r361: a fill-shaped transfer whose
				 * destination is PHYSICAL guest RAM (the
				 * driver zeroes freshly-allocated PTE /
				 * page-directory pages with exactly this
				 * push shape) needs no translation: the
				 * destination already IS the GPA. The old
				 * `offset_out >= SVC_VAS_FLOOR` guard
				 * compared the GPA against the VA floor
				 * and blocked every one of these, so the
				 * PD0 pages the GMMU walk later reads
				 * stayed stale and the first CUDA client
				 * of a fresh boot dropped operand pages
				 * (GRFILL-DROP). SEMA_PA_MAX bounds the
				 * range so a ramfill can only touch guest
				 * RAM; virtual engine-window fills
				 * (0x2040xxxxx) stay excluded.
				 */
				bool ramfill = DMA_DST_TYPE_PHYSICAL(dma) &&
					st.have_dst_mode &&
					st.dst_phys_mode == CE_APERTURE_SYS &&
					st.offset_out + (u64)st.line_length <=
						SEMA_PA_MAX;
				/* r365: vidmem-window fill (see gsp_sema_winfill). */
				bool winfill = gsp_sema_winfill &&
					st.offset_out >= SVC_VIDMEM_VA_LO &&
					st.offset_out < SVC_VIDMEM_VA_BASE +
						svc_fb_shadow_size(vgpu);

				if (DMA_REMAP_ENABLE(dma) &&
				    (st.have_remap ||
				     (st.offset_out >= SVC_VAS_FLOOR) ||
				     ramfill || winfill) &&
				    DMA_DST_MEMORY_LAYOUT_PITCH(dma) &&
				    n_ops < SVC_MAX_MEMSETS) {
					u32 csz = st.have_remap ?
						((st.remap_comp >> 16) & 0x3) : 0;
					u32 ndst = st.have_remap ?
						((st.remap_comp >> 24) & 0x3) : 0;
					u32 dst_x = st.have_remap ?
						(st.remap_comp & 0x7) : 4;
					struct svc_memset_op *m = &ops[n_ops];

					m->type = 0;
					m->dst = st.offset_out;
					/*
					 * r367: the driver's own memset push
					 * (channel_utils.c) proves the
					 * encoding: LINE_LENGTH_IN is the
					 * fill SIZE IN BYTES, and
					 * SET_REMAP_COMPONENTS selects
					 * COMPONENT_SIZE ([17:16], 0..3 ->
					 * 1/2/3/4 bytes) and
					 * NUM_DST_COMPONENTS ([25:24], n+1
					 * components). elem =
					 * (csz+1)*(ndst+1) is the pattern
					 * width; count must therefore be
					 * line_length/elem - the old
					 * count=line_length wrote
					 * elem x too much (r365: a 383620-
					 * byte memset wrote 1534480 bytes,
					 * clobbering the bytes after it).
					 * The value comes from the mapped
					 * constants: X<-CONST_A (4) and
					 * Y<-CONST_B (5); with two
					 * components the pattern is
					 * B:A 64-bit.
					 */
					if (st.have_remap)
						m->value = ndst >= 1 ?
							(((u64)st.remap_b << 32) |
							 st.remap_a) :
							(dst_x == 5 ? st.remap_b :
								      st.remap_a);
					else
						/*
						 * r357: a fill-shaped transfer
						 * (REMAP_ENABLE + DST PITCH,
						 * no source) to a CLIENT DEVICE
						 * VA whose value constant did
						 * not decode is a ZERO fill:
						 * the driver's page-table
						 * clears and cudaMemset(0)
						 * issue exactly this shape with
						 * no SET_REMAP_CONST method.
						 * Building no op left the
						 * guest's GPU page tables
						 * stale (the GMMU walk then
						 * missed freshly-mapped
						 * operand pages and the first
						 * CUDA client of every fresh
						 * boot ran with dropped
						 * operands). The >= floor
						 * guard keeps engine-window
						 * fills (0x2040xxxxx init
						 * clears) OUT of the executor:
						 * executing those clobbered
						 * emulated engine state and
						 * hung client init (r356).
						 */
						m->value = 0;
					m->elem = st.have_remap ?
						(csz + 1) * (ndst + 1) : 1;
					if (m->elem > 1 &&
					    st.line_length % m->elem) {
						/* not pattern-divisible: exact
						 * byte count wins */
						m->elem = 1;
						m->count = st.line_length;
					} else {
						m->count = st.line_length /
							m->elem;
					}
					/*
					 * r402: a 2D fill (cudaMemset2D):
					 * LINE_COUNT rows of
					 * LINE_LENGTH_IN bytes at
					 * PITCH_OUT stride. A pitch WIDER
					 * than the row selects row mode; a
					 * flat fill carries pitch == row
					 * length (or no pitch method) and
					 * keeps the historical single-run
					 * path.
					 *
					 * r420c: LINE_COUNT is
					 * authoritative for the flat case
					 * too - cudaMemset2D with pitch ==
					 * width (victory_memset2d,
					 * pitch=4096/w=4096) is CONTIGUOUS
					 * rows, so the single run must
					 * cover rows*line bytes. The
					 * historical path filled one row
					 * and the readback lost the rest
					 * (bad ~= 12.5M of 12.58M).
					 */
					if (st.line_count > 1) {
						u32 fpitch = st.have_pitch_out ?
							st.pitch_out :
							st.line_length;

						if (fpitch > st.line_length) {
							m->rows =
								st.line_count;
							m->dpitch = fpitch;
						} else if (st.line_length %
							   m->elem) {
							m->elem = 1;
							m->count =
								st.line_length *
								st.line_count;
						} else {
							m->count =
								(st.line_length /
								 m->elem) *
								st.line_count;
						}
					}
					if (m->rows > 1 && svc_pitch_log < 32) {
						svc_pitch_log++;
						pr_info("sema-2d: fill rows=%u dpitch=%u line=%u dst=0x%llx h=0x%x push=0x%llx\n",
							m->rows, m->dpitch,
							st.line_length, m->dst,
							ch->h_object, push_va);
					}
					m->phys = DMA_DST_TYPE_PHYSICAL(dma);
					m->aperture = st.have_dst_mode ?
						st.dst_phys_mode : CE_APERTURE_VID;
					n_ops++;
					ops_seq++;
					if (ramfill && svc.fill_ram_log < 24) {
						svc.fill_ram_log++;
						pr_info("vgsp-sema: RAMFILL-EXEC push=0x%llx dst=0x%llx line=%u ap=%u value=0x%llx (physical guest-RAM fill built)\n",
							push_va, st.offset_out,
							st.line_length,
							m->aperture, m->value);
					}
				} else if (!DMA_REMAP_ENABLE(dma) &&
					   st.have_in &&
					   n_ops < SVC_MAX_MEMSETS) {
					struct svc_memset_op *m = &ops[n_ops];

					m->type = 1;
					m->dst = st.offset_out;
					m->bytes = st.line_length;
					m->phys = DMA_DST_TYPE_PHYSICAL(dma);
					m->aperture = st.have_dst_mode ?
						st.dst_phys_mode : CE_APERTURE_VID;
					m->src = st.offset_in;
					m->src_phys =
						DMA_SRC_TYPE_PHYSICAL(dma);
					m->src_aperture = st.have_src_mode ?
						st.src_phys_mode : CE_APERTURE_VID;
					/*
					 * r402: a 2D copy (cudaMemcpy2D):
					 * LINE_COUNT rows of
					 * LINE_LENGTH_IN bytes with
					 * PITCH_IN/PITCH_OUT strides.
					 * Row mode when a pitch is
					 * wider than the row.
					 *
					 * r420c: pitch == row length
					 * (or no pitch method) makes the
					 * rows CONTIGUOUS, so the single
					 * flat run must cover
					 * rows*line bytes - the
					 * historical path copied one row
					 * (victory_memset2d's pitched
					 * D2H/H2D at pitch 4096 = width
					 * 4096 lost all but the first
					 * row).
					 */
					if (st.line_count > 1) {
						u32 dpitch = st.have_pitch_out ?
							st.pitch_out :
							st.line_length;
						u32 spitch = st.have_pitch_in ?
							(st.pitch_in ?
							 st.pitch_in :
							 dpitch) :
							dpitch;

						if (dpitch == st.line_length &&
						    spitch == st.line_length) {
							m->bytes =
								st.line_length *
								st.line_count;
						} else {
							m->rows =
								st.line_count;
							m->dpitch = dpitch;
							m->spitch = spitch;
						}
					}
					/*
					 * r458 memset2d forensics: the
					 * driver's cudaMemcpy2D pushes decode
					 * LINE_LENGTH=4096 with PITCH_IN/OUT
					 * present but LINE_COUNT absent
					 * (lc=0), so only one 4 KB row per
					 * push executes and a 4 MB copy
					 * delivers 4 pages. Dump the raw push
					 * (bounded) for every pitch-shaped
					 * copy so the method stream that
					 * carries the row count is on record.
					 */
					if (gsp_sema_dbg &&
					    (st.have_pitch_out ||
					     st.have_pitch_in) &&
					    svc.op2d_raw_log < 12) {
						u32 dl = len < 220 ? len : 220;

						svc.op2d_raw_log++;
						pr_info("sema-op2d-raw: h=0x%x push=0x%llx len=%u off=0x%x line=%u lc=%u po=%u/%u pi=%u/%u out=0x%llx in=0x%llx bytes=%u dma=0x%08x\n",
							ch->h_object, push_va,
							len, off,
							st.line_length,
							st.line_count,
							st.have_pitch_out,
							st.pitch_out,
							st.have_pitch_in,
							st.pitch_in,
							m->dst, m->src,
							(u32)m->bytes, dma);
						pr_info("sema-op2d-raw: raw %*phN\n",
							dl, buf);
					}
					n_ops++;
					ops_seq++;
				} else if (gsp_sema_dbg && svc.dma_skip_log < 32) {
					/*
					 * A launch that looks like a transfer but
					 * carries no branch we execute: no source
					 * offset and no remap constant. Log the
					 * operand state once to expose an
					 * encoding we do not decode yet (a
					 * missing OFFSET_IN run, or a phys-mode
					 * value that never arrived).
					 */
					u32 dl = len < 192 ? len : 192;

					svc.dma_skip_log++;
					pr_info("sema-dma-skip: h=0x%x push=0x%llx off=0x%x dma=0x%08x line=%u in=0x%llx out=0x%llx have_in=%u have_out=%u have_remap=%u have_sem=%u\n",
						ch->h_object, push_va, off, dma,
						st.line_length,
						st.offset_in, st.offset_out,
						st.have_in, st.have_out,
						st.have_remap, st.have_sem);
					if (svc.dma_skip_log <= 8)
						pr_info("sema-dma-skip: raw len=%u %*phN\n",
							len, dl, buf);
				}
			}

			/*
			 * r567: a trusted, transfer-shaped push that decoded
			 * NO op this pass (its operands are not resolved yet:
			 * the r569 mail b-copy needed have_in, which the
			 * staging upload had not produced) must (a) keep its
			 * slot incomplete so a later pass runs the copy
			 * instead of replay-suppressing it forever (op_owed,
			 * the r540 rule), and (b) make its stale destination
			 * visible to the r541 launch guard, which defers any
			 * launch reading that page until the copy runs or the
			 * dstpend window expires. The release still applies
			 * (no hold is armed: a push whose trust never arrives
			 * must not wedge the pump) - the guard, not the
			 * release, provides the ordering.
			 */
			if (allow_ops && transfer != 0 && trusted && ch &&
			    n_ops == n_ops_before && st.have_out &&
			    st.offset_out >= SVC_VAS_FLOOR) {
				svc_dstpend_note(st.offset_out);
				svc.op_owed = 1;
				if (svc.op_owed_log < 64) {
					svc.op_owed_log++;
					pr_info("sema-pend: OWED-PUSH h=0x%x push=0x%llx out=0x%llx line=%u (transfer-shaped, no op; dst noted for the launch guard)\n",
						ch->h_object, push_va,
						st.offset_out,
						st.line_length);
				}
			}

			/*
			 * r365 FILL-RAW: the fill class that still decodes no
			 * op (window VA, no remap const decoded) - dump the
			 * raw push and decode its method stream so the true
			 * value/component encoding is on record. Bounded.
			 */
			if (allow_ops && transfer != 0 &&
			    DMA_REMAP_ENABLE(dma) &&
			    DMA_DST_MEMORY_LAYOUT_PITCH(dma) &&
			    st.have_out && !st.have_in && !st.have_remap &&
			    svc_fill_raw_log < 48) {
				u32 dl = len < 160 ? len : 160;
				u32 mo = 0, mn = 0;

				svc_fill_raw_log++;
				pr_info("sema-fill-raw: h=0x%x push=0x%llx out=0x%llx line=%u dma=0x%08x dmode=%u have_dstmode=%u trusted=%d allow=%d\n",
					ch->h_object, push_va, st.offset_out,
					st.line_length, dma, st.dst_phys_mode,
					st.have_dst_mode, trusted, allow_ops);
				pr_info("sema-fill-raw: raw len=%u %*phN\n",
					len, dl, buf);
				/* decode the first method pairs */
				while (mo + 8 <= len && mn < 14) {
					u32 h2, c2, a2;

					memcpy(&h2, buf + mo, 4);
					c2 = (h2 >> 16) & 0xfff;
					a2 = (h2 & 0x1fff) << 2;
					if ((h2 >> 29) != 1 || !c2 ||
					    mo + 4 + c2 * 4 > len)
						break;
					if (c2 >= 2)
						pr_info("sema-fill-raw:  m[%u] addr=0x%x cnt=%u v0=0x%08x v1=0x%08x\n",
							mn, a2, c2,
							*(const u32 *)(buf + mo + 4),
							*(const u32 *)(buf + mo + 8));
					else
						pr_info("sema-fill-raw:  m[%u] addr=0x%x cnt=%u v0=0x%08x\n",
							mn, a2, c2,
							*(const u32 *)(buf + mo + 4));
					mo += 4 + c2 * 4;
					mn++;
				}
			}

			/*
			 * r343 FILL diagnostic (LOG-ONLY, no hold): a
			 * fill-shaped transfer (REMAP_ENABLE + destination
			 * PITCH, OFFSET_OUT and no OFFSET_IN) whose value
			 * constant did not decode currently decodes no op
			 * and is consumed silently - the guest's cudaMemset
			 * then reports success with zero bytes written
			 * (r341 memcpy_roundtrip: 8MB memset readback
			 * all-bad; victory_memset2d). An op_tr_pending hold
			 * here WEDGED client init (r343: first cudaMalloc
			 * retried forever - driver init issues fill-shaped
			 * CE pushes, the hold re-armed every decode pass
			 * and never expired). So: log loudly only; the
			 * sema-remapconst rows above capture the real
			 * decode shape to build the proper fill decoder.
			 */
			if (allow_ops && transfer != 0 &&
			    st.line_length >= 1024 && st.have_out &&
			    !st.have_in && DMA_REMAP_ENABLE(dma) &&
			    DMA_DST_MEMORY_LAYOUT_PITCH(dma) &&
			    !st.have_remap && n_ops == n_ops_before &&
			    svc_fill_noremap < 8) {
				svc_fill_noremap++;
				pr_err("vgsp: FILL-NOREMAP h=0x%x push=0x%llx dma=0x%08x line=%u out=0x%llx phys=%u dstmode=%u: fill-shaped launch, value source not decoded (log-only diagnostic)\n",
				       ch->h_object, push_va, dma,
				       st.line_length, st.offset_out,
				       DMA_DST_TYPE_PHYSICAL(dma),
				       st.have_dst_mode ? st.dst_phys_mode : 99);
			}

			/*
			 * fail4: name a transfer-shaped launch that decoded NO
			 * op because the pass was denied (allow_ops=0) - the
			 * op-chain above (and its dma-skip dump) is skipped
			 * wholesale in that case, so this class was invisible.
			 */
			if (gsp_sema_dbg && transfer != 0 && !allow_ops &&
			    svc.dmatrace_log < (gsp_sema_dbg ? 4096 : 64)) {
				svc.dmatrace_log++;
				pr_info("sema-dmatrace: denied h=0x%x push=0x%llx dma=0x%08x line=%u in=0x%llx out=0x%llx have_in=%u have_out=%u have_remap=%u trusted=%d replay=%d eng=%u pend_would=%d\n",
					ch->h_object, push_va, dma,
					st.line_length, st.offset_in,
					st.offset_out, st.have_in, st.have_out,
					st.have_remap, trusted, replay,
					ch->engine_type,
					(!allow_ops && trusted &&
					 !ch->engine_type && transfer != 0 &&
					 st.line_length && st.have_out &&
					 st.have_in &&
					 !DMA_REMAP_ENABLE(dma) &&
					 st.offset_out >= SVC_VAS_FLOOR &&
					 entry_idx != SVC_ENTRY_NONE &&
					 entry_idx < SVC_GPFIFO_MAX_BITS &&
					 ch->slot_pend_tries[entry_idx] < 4) ? 1 : 0);
			}
			/*
			 * fail4 r302: a denied device-destination copy that
			 * WOULD have built a type=1 op (the exact branch shape
			 * above: no remap, both offsets, device dst) must not
			 * be consumed silently. This is the sw-copy client
			 * mode: the GR-classified GRCE channel's ops run only
			 * once the pin/trust stream (injected) reaches the
			 * entry, and the first pass over a chunk push lands
			 * before that - the copy then never ran and the guest
			 * computed on stale VRAM (vector_add r302: chunk
			 * copies cc..d1 skipped; only the tail entries were
			 * re-decoded by a rewind and ran). Mark the pass
			 * op-pending so the pump holds the entry through the
			 * m163/opdef machinery and the retry runs the copy as
			 * soon as the trust (or the operand translation)
			 * arrives; the bounded SVC_OPDEF_HOLD_MS expiry keeps
			 * the pre-existing skip as the last resort.
			 *
			 * r610: a REPLAY pass must be exempt. A replay is the
			 * pump re-walking an entry whose ops were already
			 * recorded complete for this identity (entry_replay =
			 * same && slot_ops_complete): re-marking it as pending
			 * re-arms a 3 s opdef hold for a copy that HAS run,
			 * and the fresh pass that follows re-executes the op -
			 * a replay/fresh/replay cycle (r609 boot, idx=94: the
			 * d_b H2D re-marked and re-run every ~0.3 s from
			 * 368841 while the vadd launch waited; the r606
			 * captured held chain is the same shape). Measured
			 * r604-r609: 100% of op_tr_pending marks (27/27,
			 * 71/71, 72/72) came from replay passes of already-
			 * executed copies - each one stalled the whole copy
			 * channel behind it, which is the held-chain class.
			 * The r308 rationale (pre-r595 the eng==0 copy
			 * channel's fresh passes never admitted ops, so the
			 * replay re-mark WAS the retry hatch) no longer
			 * applies: r595's cap_trust admission runs a plausible
			 * copy on its fresh pass, and a genuinely failed copy
			 * keeps its slot incomplete through op_owed / the
			 * rc!=0 pending rule. The whole accounting block is
			 * skipped on replay: no dstpend note (the write ran),
			 * no staging re-snapshot, no hold. A fresh
			 * (non-replay) denied pass marks pending exactly as
			 * before.
			 */
			if (!allow_ops && trusted && !replay &&
			    !ch->engine_type && transfer != 0 &&
			    st.line_length && st.have_out && st.have_in &&
			    !DMA_REMAP_ENABLE(dma) &&
			    st.offset_out >= SVC_VAS_FLOOR) {
				/*
				 * r541: the denied device-dst copy has NOT
				 * run; whatever release edge later consumes
				 * this entry, a GR launch must not read the
				 * target page until the copy executes (see
				 * svc_dstpend_note).
				 */
				svc_dstpend_note(st.offset_out);
				/*
				 * r314 (CONT.57 lead 2): capture the staging
				 * source on the DENIED pass too. This is the
				 * pipeline-order moment: the push was just
				 * decoded, the driver has not seen this
				 * push's fence (it applies later in this same
				 * pass at the earliest), so the staging still
				 * holds this chunk's bytes. The old capture
				 * gate lived in the op-build block, which
				 * only runs on ALLOWED passes - by then the
				 * fence had long fired and the staging was
				 * refilled (r302-r313: captures 0-3/8, the
				 * late executions read refilled staging, the
				 * deterministic 786335-bad output). Same
				 * translation-probe guard as the build-time
				 * gate: only an SYS-resolving source is
				 * host staging.
				 */
				if (st.line_length <= SVC_COPY_SNAP_MAX) {
					u64 spa = 0;
					u32 sap = 0;

					if (!svc_op_translate(vgpu,
							      st.offset_in,
							      &spa, &sap) &&
					    sap == CE_APERTURE_SYS)
						svc_copy_snap_capture(vgpu,
								      st.offset_out,
								      st.offset_in,
								      st.line_length,
								      ch->h_object,
								      entry_idx,
								      svc_pass_hash);
				}
				/*
				 * r308: the `!replay` gate above kept this
				 * dead on the sw-copy channel: after the first
				 * consumed pass every later pass classifies as
				 * a replay, so the denied chunk copies were
				 * never retried (vector_add: 6 of 8 chunks
				 * skipped). A replay pass that marks the slot
				 * pending un-completes it (slot_ops_complete
				 * is written from svc.op_tr_pending below), so
				 * the next pass is treated fresh and the copy
				 * runs once trust/translation arrives. The
				 * per-slot counter caps the re-holds so a slot
				 * whose trust never arrives cannot wedge the
				 * channel in 10 s hold cycles.
				 */
				if (entry_idx != SVC_ENTRY_NONE &&
				    entry_idx < SVC_GPFIFO_MAX_BITS) {
					if (ch->slot_pend_tries[entry_idx] < 4) {
						ch->slot_pend_tries[entry_idx]++;
						svc.op_tr_pending = 1;
						if (gsp_sema_dbg &&
						    svc.pend_dbg_log < 512) {
							svc.pend_dbg_log++;
							pr_info("sema-pend: h=0x%x push=0x%llx idx=%u out=0x%llx in=0x%llx line=%u replay=%d trusted=%d tries=%u -> op_tr_pending\n",
								ch->h_object, push_va,
								entry_idx, st.offset_out,
								st.offset_in,
								st.line_length,
								replay, trusted,
								ch->slot_pend_tries[entry_idx]);
						}
					} else {
						/*
						 * r540: the cap stopped the
						 * re-hold, but the op is still
						 * owed. Leaving the slot
						 * complete would classify every
						 * later pass as a replay and
						 * suppress the copy forever -
						 * the client waits on a copy
						 * that never ran (the r539
						 * ~5-minute device-init stall:
						 * a GRCE H2D denied while
						 * untrusted, capped at 4 tries,
						 * then replay-suppressed after
						 * the pin arrived). Mark the
						 * pass owed so the slot stays
						 * INCOMPLETE and the next
						 * fresh pass (injected or
						 * translated) executes the
						 * copy. No hold is armed, so a
						 * slot whose trust never arrives
						 * still cannot wedge the pump.
						 */
						svc.op_owed = 1;
						if (svc.op_owed_log < 64) {
							svc.op_owed_log++;
							pr_info("sema-pend: OWED h=0x%x push=0x%llx idx=%u out=0x%llx in=0x%llx line=%u trusted=%d (cap hit; slot stays incomplete for a fresh retry)\n",
								ch->h_object, push_va,
								entry_idx, st.offset_out,
								st.offset_in,
								st.line_length,
								trusted);
						}
					}
				}
			}
			/*
			 * fail4: name every op appended to this pass (copy or
			 * fill) with its resolved operand fields, so the
			 * executor's population is on record even when the
			 * 64 KB copy witness below never fires for it.
			 */
			if (n_ops != n_ops_before) {
				struct svc_memset_op *lm = &ops[n_ops - 1];

				/* r611: this channel carries transfer work
				 * (see ever_ops) - the stream-order
				 * watermark's scope. */
				ch->ever_ops = true;

				/*
				 * fail4 CONT.53: H2D-shaped copies (virtual
				 * device destination, virtual host source)
				 * read the driver's ping-pong staging. The
				 * driver paces restaging on the copy's
				 * completion fence; our execution may run
				 * later than the push's processing position,
				 * so capture the source NOW (bounded pool)
				 * and let svc_copy execute from the capture -
				 * the hardware's in-order staging read.
				 */
				/*
				 * H2D shape ONLY: device destination (VID
				 * aperture), host source (SYS). A D2H readback
				 * (host dst) captured here would freeze
				 * pre-kernel zeros (observed in the r300
				 * captures) and break readbacks.
				 */
				if (lm->type == 1 && !lm->phys &&
				    lm->dst >= SVC_VAS_FLOOR &&
				    lm->aperture == CE_APERTURE_VID &&
				    !lm->src_phys &&
				    lm->src >= SVC_VAS_FLOOR &&
				    lm->bytes <= SVC_COPY_SNAP_MAX) {
					/*
					 * r311: the src_aperture equality
					 * gate never matched the sw-copy
					 * client (the driver sends no
					 * SET_SRC_PHYS_MODE, so src_ap
					 * defaults to VID=0 while the
					 * source is host staging; r302-r310
					 * logged zero captures and the
					 * late executions read refilled
					 * staging). The translation is the
					 * truth: capture only when the
					 * first source page resolves
					 * through the SYS aperture.
					 */
					u64 spa = 0;
					u32 sap = 0;

					if (!svc_op_translate(vgpu, lm->src,
							      &spa, &sap) &&
					    sap == CE_APERTURE_SYS)
						svc_copy_snap_capture(vgpu,
								      lm->dst,
								      lm->src,
								      lm->bytes,
								      ch->h_object,
								      entry_idx,
								      svc_pass_hash);
					if (gsp_sema_dbg &&
					    svc.snap_gate_log < 256) {
						svc.snap_gate_log++;
						pr_info("sema-snapgate: dst=0x%llx src=0x%llx trc=%d sap=%u\n",
							lm->dst, lm->src,
							svc_op_translate(vgpu, lm->src, &spa, &sap),
							sap);
					}
				}

				/*
				 * fail4 CE linear auto-advance, BOTH sides: the
				 * driver re-sets only ONE offset per op and the
				 * copy engine advances the other by the transfer
				 * size. H2D ops show an explicit advancing DST
				 * with a FIXED SRC base (every 1 MB chunk read
				 * the source base again: vector_add's device a
				 * held h_a[0..1MB) x4 -> 75% mismatch; the
				 * readbacks are the mirror image). Advance both
				 * registers; an explicit re-set simply overrides.
				 */
				{
					u64 adv = (lm->type == 1) ? lm->bytes :
						  (u64)lm->elem * lm->count;

					st.offset_out += adv;
					if (lm->type == 1)
						st.offset_in += adv;
				}
				if (svc.opadd_log < 2048) {
					svc.opadd_log++;
					pr_info("sema-opadd: h=0x%x type=%u dst=0x%llx src=0x%llx bytes=%llu elem=%u count=%u ap=%u src_ap=%u phys=%u src_phys=%u\n",
						ch->h_object, lm->type,
						lm->dst, lm->src, lm->bytes,
						lm->elem, lm->count,
						lm->aperture, lm->src_aperture,
						lm->phys, lm->src_phys);
					/*
					 * r420d: 2D geometry of every copy op
					 * (the memset2d readback forensics -
					 * the driver decomposes cudaMemcpy2D
					 * into per-push ops whose LINE_COUNT/
					 * PITCH decode must be visible to
					 * tell "one row per op" from "N rows
					 * in one op"). Bounded.
					 */
					if (lm->type == 1)
						pr_info("sema-op2d: h=0x%x dst=0x%llx src=0x%llx bytes=%u rows=%u dpitch=%u spitch=%u line=%u lc=%u have_po=%u po=%u have_pi=%u pi=%u\n",
							ch->h_object, lm->dst,
							lm->src, lm->bytes,
							lm->rows, lm->dpitch,
							lm->spitch,
							st.line_length,
							st.line_count,
							st.have_pitch_out,
							st.pitch_out,
							st.have_pitch_in,
							st.pitch_in);
				}
			}

			/*
			 * Both release encodings write the payload word first
			 * (NvGpuSemaphore.data[0] for the four-word format, the
			 * single word for the one-word format), and the client's
			 * trackers poll exactly that u32: apply the payload for
			 * either. The four-word format's timestamp/status words
			 * that follow are not observed by the waiters.
			 */
			if (DMA_SEMAPHORE_TYPE(dma) ==
			    SEM_RELEASE_ONE_WORD ||
			    DMA_SEMAPHORE_TYPE(dma) ==
			    SEM_RELEASE_FOUR_WORD) {
				u64 sem_va;
				u32 cur = 0;
				int pending = 0;
				bool have_cur = false;
				bool pool_stale_drop = false;
				bool inc, inc_apply = false;

				if (page_pa)
					svc_mark_hot(page_pa);
				svc.pushes_seen++;
				sem_va = ((u64)st.sem_va_hi << 32) |
					 st.sem_va_lo;
				st.rel_va = sem_va;
				st.rel_payload = st.sem_payload;
				svc_wait_rel_va = sem_va;
				svc_wait_rel_payload = st.sem_payload;
				svc_wait_rel_off = off;
				svc_wait_rel_have = true;
				st.have_rel = 1;

				if (st.have_sem && st.sem_payload &&
				    sem_va >= SEMA_VA_LO && sem_va < SEMA_VA_HI) {
					int rrc2;

					if (svc_pool_sem_va(sem_va)) {
						u64 ppa = 0;
						int pap = SVC_APERTURE_SYS;

						if (svc_pool_pa_resolve(vgpu,
									ch->h_object,
									sem_va, &ppa,
									&pap, NULL))
							rrc2 = -ENOENT;
						else
							rrc2 = svc_read_ap(vgpu, ppa,
									   svc_ap_of(pap),
									   &cur,
									   sizeof(cur));
					} else {
						rrc2 = svc_sem_read(vgpu, sem_va,
								    &cur);
					}
					if (svc_pool_sem_va(sem_va) && gsp_sema_dbg &&
					    svc.counter_rel_dbg < 256) {
						svc.counter_rel_dbg++;
						pr_info("sema-chan: pool-rel cand ch=0x%x va=0x%llx pay=%u inc=%d rrc=%d cur=%u idx=%d\n",
							ch ? ch->h_object : 0, sem_va,
							st.sem_payload,
							(DMA_SEM_REDUCTION_EN(dma) &&
							 DMA_SEM_REDUCTION(dma) == SEM_REDUCTION_INC) ? 1 : 0,
							rrc2, cur, (int)entry_idx);
					}
					if (rrc2) {
						svc.pushes_nomap++;
						/*
						 * The semaphore page has no
						 * translation yet (UVM's pool
						 * page can land a moment after
						 * its first push): defer the
						 * release so it is applied when
						 * the translation arrives
						 * instead of silently dropping
						 * the wait the client polls
						 * forever.
						 */
						svc_pending_add(sem_va,
								st.sem_payload,
								(DMA_SEM_REDUCTION_EN(dma) &&
								 DMA_SEM_REDUCTION(dma) ==
								 SEM_REDUCTION_INC) ? 1 : 0);
					} else if (svc_pool_sem_va(sem_va) &&
						   ch && ch->engine_type &&
						   !ch->pool_rel_seen &&
						   cur > st.sem_payload) {
						/*
						 * ISSUE-0002 (r63/r64): the
						 * first GPFIFO entry of a
						 * fresh CE channel carries
						 * the release that starts
						 * the channel's tracker.
						 * When the pool word
						 * already reads far ahead
						 * of the decoded payload
						 * through the injected pin,
						 * the word cannot be this
						 * session's live tracker
						 * (no entry of this channel
						 * has executed yet): it is
						 * the previous session's
						 * value in a reused pool
						 * page. svc_init_expected_
						 * payload seeded the
						 * expectation from that
						 * residue, so the release
						 * was skipped as stale
						 * (payload <= cur) and the
						 * client's first tracker
						 * wait never completed
						 * (r64: cur=134, pay=1;
						 * r63: cur=114696).
						 * Re-seed the expectation
						 * from the payload and
						 * apply it absolute: for a
						 * monotonic tracker that is
						 * the exact value the
						 * client polls, and the
						 * fan-out/pending paths
						 * still own any displaced
						 * pin.
						 */
						ch->expected_sem_payload =
							st.sem_payload;
						ch->entry_want = st.sem_payload;
						have_cur = true;
						pending = 1;
						/*
						 * fail4: apply this seed ABSOLUTE.
						 * The generic applier still sees the
						 * increment flag (inc), so leaving
						 * the residue in cur makes it write
						 * cur+payload (observed 134+1=135)
						 * - a completed value far past the
						 * guest's queued count, which
						 * trips the guest UVM assert
						 * (uvm_channel.c:204 completed <=
						 * queued) and kills the device.
						 * cur=0 makes inc-apply land the
						 * payload itself, exactly the
						 * re-seed the client polls.
						 */
						cur = 0;
						svc.pool_residue++;
						if (svc.pool_residue_log < 32) {
							svc.pool_residue_log++;
							pr_info("sema-chan: pool residue h=0x%x rank=%u va=0x%llx pay=%u cur=%u -> re-seed + apply (fresh channel)\n",
								ch->h_object,
								ch->ce_index,
								sem_va,
								st.sem_payload,
								cur);
						}
					} else if (svc_pool_sem_va(sem_va) &&
						   (svc_pool_hold_active() || !cur)) {
						/*
						 * A readable pool word of 0
						 * means the guest has not
						 * written the tracking
						 * semaphore's base value (1)
						 * yet; an apply now is
						 * absorbed by that write (the
						 * observed second-session
						 * cur=0 -> val=1 line).
						 * Defer with the increment
						 * flag preserved; the retry
						 * pass lands it after the
						 * base. Count it as handled so
						 * the pump consumes the entry
						 * instead of fake-authoring a
						 * pre-base write.
						 */
						svc.pushes_nomap++;
						svc_pending_add(sem_va,
								st.sem_payload,
								(DMA_SEM_REDUCTION_EN(dma) &&
								 DMA_SEM_REDUCTION(dma) ==
								 SEM_REDUCTION_INC) ? 1 : 0);
						svc_rel_va_seen = sem_va;
						svc_rel_count++;
					} else {
						have_cur = true;
						if (st.sem_payload > cur)
							pending = 1;
						else
							pool_stale_drop = true;
					}
					/*
					 * ISSUE-0002 r70: the residue rule
					 * applies to the first translated
					 * pool read of the session only.
					 * The rescue path can consume entry 0
					 * before the pool pin lands and the
					 * pin batch then rewinds last_get,
					 * so a submissions-based freshness
					 * test misses the re-decode; this
					 * flag does not.
					 *
					 * r101: a read the stale-drop path
					 * discarded (payload <= cur, nothing
					 * applied or deferred) must NOT set
					 * the flag. The reused pool page of
					 * a fresh session reads the previous
					 * session's residue (cur > payload)
					 * BEFORE the first genuine release is
					 * translated; that read used to set
					 * the flag and every later residue
					 * release was then silently dropped
					 * (r99/r100: pay=1 cur=2 dropped, the
					 * client spins at DEVICE).
					 */
					if (!rrc2 && svc_pool_sem_va(sem_va) && ch &&
					    !pool_stale_drop)
						ch->pool_rel_seen = true;
				}

				/*
				 * UVM channel tracking semaphores use an
				 * increment release: the pool word starts at a
				 * base value and every completed push adds the
				 * payload (observed: base 1, push payload 1,
				 * the client waits for 2). The absolute
				 * payload comparison cannot see the second
				 * push (1 is not > 1), so apply an increment
				 * for the entry once per GPFIFO slot; a
				 * pin-batch rewind replays entries and must
				 * not advance the word twice.
				 */
				inc = DMA_SEM_REDUCTION_EN(dma) &&
				      DMA_SEM_REDUCTION(dma) == SEM_REDUCTION_INC;
				if (inc && have_cur && ch && entry_idx != SVC_ENTRY_NONE &&
				    entry_idx < ch->gpfifo_entries &&
				    entry_idx < SVC_GPFIFO_MAX_BITS &&
				    !test_and_set_bit(entry_idx, ch->rel_done))
					inc_apply = true;

				/*
				 * The push's collected work runs BEFORE the
				 * release is applied: the client reads the
				 * copied data as soon as it observes the
				 * release, so a release-first order lets it
				 * observe completion of a copy that has not
				 * executed yet (observed: cuMemcpyDtoH
				 * returning zeros). The work is small (the
				 * payload copies, <= 4 KB each) and runs on
				 * this thread before the release write, so
				 * the visible completion latency grows by
				 * only the copy itself.
				 */
				if (allow_ops && n_ops && !gsp_sema_skip_ops) {
					if (gsp_sema_dbg && ch->engine_type == 0 &&
					    svc.sem256_log < 64) {
						svc.sem256_log++;
						pr_info("sema-sem0: h=0x%x va=0x%llx allow=%u n_ops=%u skip=%u\n",
							ch->h_object, sem_va,
							allow_ops, n_ops,
							gsp_sema_skip_ops);
					}
					svc_run_ops(vgpu, ops, n_ops, ch->h_object,
						    ops_done, ops_seq - n_ops,
						    entry_idx, svc_pass_hash);
					svc.ring_ops++;
					ops_runs++;
				}

				/*
				 * Exact-slot fallback: the releasing channel's
				 * completion counter was enumerated from the
				 * client's pagemap, so the release can be
				 * applied to the very slot the client polls
				 * even when the release VA has no (or a stale)
				 * translation. Same forward-only guard as the
				 * VA path.
				 */
				/*
				 * GR pushes release the per-channel completion
				 * counter; learn its guest PA from the (pinned)
				 * release VA so the publish path can advance the
				 * exact slot the client polls.
				 *
				 * P6b wave 1.5: with a forwarding candidate
				 * captured and the deferral knob on, record the
				 * release - including the one-shot increment
				 * claim made above and the raw launch word -
				 * instead of applying it; the pump applies it
				 * once the forwarded copy completes. The
				 * svc_rel_va_seen/svc_rel_count pair moves to
				 * the record path so the pump still sees the
				 * release as decoded. Overflow applies inline.
				 */
				/*
				 * ISSUE-0002 (r62/r65): a captured forwarding
				 * candidate owns the release - the forwarded
				 * hardware copy's completion is the delivery
				 * edge. r65: applying it here (operand-hold
				 * path) let the client pass the launch-
				 * completion wait while the physical launch
				 * was still in flight and later timed out, so
				 * the client read zeros. Only without a
				 * candidate does the operand hold own the
				 * release, and then it is recorded (with its
				 * one-shot increment claim and raw launch word)
				 * instead of applied.
				 */
				{
					struct svc_fwd_rel or;

					memset(&or, 0, sizeof(or));
					or.kind = SVC_FWD_REL_LAUNCH;
					or.op = pending ? 1 : 0;
					or.inc_claimed = inc_apply ? 1 : 0;
					or.va = sem_va;
					or.payload = st.sem_payload;
					or.entry_idx = entry_idx;
					or.dma = dma;
					if (svc_fwd_defer_arm()) {
						svc_opdef_drop(vgpu, ch,
							       entry_idx);
						if (svc_fwd_rel_n < SVC_FWD_REL_MAX) {
							struct svc_fwd_rel *r =
								&svc_fwd_rel[svc_fwd_rel_n++];

							r->kind = SVC_FWD_REL_LAUNCH;
							r->op = pending ? 1 : 0;
							r->inc_claimed = inc_apply ? 1 : 0;
							r->va = sem_va;
							r->payload = st.sem_payload;
							r->entry_idx = entry_idx;
							r->dma = dma;
							svc_fwd_relay_note(vgpu, ch, r,
									   dma, true);
							/*
							 * P6b wave 1.5: do
							 * NOT bump
							 * svc.pushes_pending
							 * here -
							 * svc_rel_apply_launch()
							 * counts it once when
							 * the deferred record
							 * is applied (or drops
							 * it unapplied).
							 */
							svc_rel_va_seen = sem_va;
							svc_rel_count++;
							svc_fwd_defer_armed = true;
							svc.fwd_rel_deferred++;
						} else {
							/*
							 * P6b wave 2: an
							 * overflowed release
							 * still applies inline;
							 * author a withheld
							 * candidate first.
							 */
							svc.fwd_rel_overflow++;
							svc_fwd_soft_copy_inline(vgpu);
							/*
							 * fail4 CONT.53: never clear a
							 * push's fence before its ops
							 * read their source. The pass's
							 * ops run at the pass end; the
							 * driver's ping-pong staging
							 * restages as soon as the fence
							 * clears, and a later op read
							 * then returns chunk+N bytes
							 * (vector_add +2 MB). Queue the
							 * release through the pending
							 * pass instead.
							 */
							if (n_ops > 0 ||
							    svc.op_tr_pending) {
								/*
								 * r316 (CONT.60):
								 * op_tr_pending covers
								 * the denied pass - the
								 * pass built no op
								 * (allow=0) but a copy is
								 * still owed; applying
								 * the fence here (the old
								 * n_ops==0 path) let the
								 * driver refill the
								 * ping-pong staging before
								 * the copy ever ran - the
								 * cold-run capture gap
								 * (vector_add run 1
								 * bad=157696/193536 vs
								 * bad=0 warm).
								 */
								svc_pending_add(sem_va,
										st.sem_payload,
										inc ? 1u : 0u);
								svc_rel_va_seen = sem_va;
								svc_rel_count++;
							} else if (svc_rel_apply_launch(vgpu, ch,
										 sem_va,
										 st.sem_payload,
										 cur, pending,
										 inc, inc_apply)) {
								svc_rel_va_seen = sem_va;
								svc_rel_count++;
							}
						}
					} else if (svc_opdef_release(vgpu, ch,
								     entry_idx,
								     replay, &or)) {
						/* release ends the push */
						n_ops = 0;
						break;
					} else {
						/*
						 * Deferral is enabled but no
						 * forwarded hardware copy can
						 * run for this push
						 * (guest-memory copy path
						 * off, or no candidate):
						 * apply the decoded release
						 * directly, exactly once.
						 * The note is the proof line
						 * that a decoded release is
						 * never left to a copy that
						 * will not engage.
						 */
						if (gsp_phys_work_defer_release_enabled() &&
						    svc_fwd_cand.valid)
							svc_fwd_rel_direct_note(ch->h_object,
										sem_va,
										st.sem_payload);
						/*
						 * fail4 CONT.53: same ops-order
						 * guard as above - a pass with
						 * pending copy ops must run
						 * them before its fence clears.
						 */
						if (n_ops > 0) {
							svc_pending_add(sem_va,
									st.sem_payload,
									inc ? 1u : 0u);
							svc_rel_va_seen = sem_va;
							svc_rel_count++;
						} else if (svc_rel_apply_launch(vgpu, ch,
									 sem_va,
									 st.sem_payload,
									 cur, pending, inc,
									 inc_apply)) {
							svc_rel_va_seen = sem_va;
							svc_rel_count++;
						}
					}
				}
				/* release ends the push */
				n_ops = 0;
			}
			break;
		}
		default:
			break;
		}
		off += 4 + count * 4;
	}

	if (gsp_sema_dbg && ch->h_object &&
	    svc.entry_log < 16384) {
		svc.entry_log++;
		{
			u8 tail[24];
			u32 tlen = len >= sizeof(tail) ? sizeof(tail) : len;

			if (tlen)
				memcpy(tail, buf + len - tlen, tlen);
			pr_info("sema-push: h=0x%x eng=%u va=0x%llx len=%u ops_runs=%u rel=0x%llx pay=%u have_rel=%u tail=%*phN\n",
				ch->h_object, ch->engine_type, push_va, len, ops_runs,
				st.rel_va, st.rel_payload, st.have_rel, tlen,
				tlen ? tail : NULL);
		}
	}

	/*
	 * m151 Class-2 diagnostic: a CE push with real content that decoded no
	 * release is the one that pays the 8 s grace. Log its decode state
	 * (bounded, content-gated so all-zero reads do not wash it out).
	 */
	if (gsp_sema_dbg && ch->engine_type && ch->h_object && !st.have_rel) {
		u8 head[64];
		u32 hlen = len < sizeof(head) ? len : (u32)sizeof(head);
		bool nz = false;
		u32 i;

		for (i = 0; i + 4 <= hlen; i += 4) {
			u32 w;

			memcpy(&w, buf + i, 4);
			if (w) {
				nz = true;
				break;
			}
		}
		if (nz && svc.entry_norel_log < 2048) {
			svc.entry_norel_log++;
			memcpy(head, buf, hlen);
			pr_info("sema-norel: h=0x%x eng=%u va=0x%llx len=%u ops=%u have_sem=%u rel=0x%llx pay=%u head=%*phN\n",
				ch->h_object, ch->engine_type, push_va, len,
				ops_runs, st.have_sem, st.rel_va,
				st.rel_payload, hlen, head);
		}
	}
}

/* ------------------------------------------------------------------ */
/* push application                                                   */
/* ------------------------------------------------------------------ */

/*
 * Deferred releases.
 *
 * A release group can be visible in guest RAM long before its target VA has a
 * trusted translation: the page may be scanned before the client mapping is
 * pinned, or before the pair scan learns the VA. Dropping such a release and
 * waiting for the next full sweep costs minutes; instead remember the
 * (VA, payload) and retry it on every service pass. As soon as a pin or a
 * learned pair makes the VA translatable the release lands, which is exactly
 * what a client waiting on that semaphore needs.
 */
#define SVC_PENDING_MAX		512
struct svc_pending_release {
	u64 va;
	u32 payload;
	u32 op;		/* 0 = RELEASE, 1 = REDUCTION (add payload) */
	u32 h;		/* r316: channel the release was decoded for; the
			 * verified pool resolver is channel-keyed and h=0
			 * never matches its per-channel entries (matmul
			 * r322: pool-rel cand resolved at decode (rrc=0,
			 * h=channel) while svc_apply_pending with h=0
			 * starved forever and hung the client). */
	/*
	 * Resolution attempts that found no translation for this VA.
	 * Telemetry for ISSUE-0001: a pending release that keeps failing to
	 * translate starves the guest's tracker wait forever (the client
	 * never reaches GR setup). Historically that state was invisible in
	 * the logs - svc_apply_pending() just retried quietly. The counter
	 * makes the starvation nameable (VA + payload + age) whenever it
	 * happens again.
	 */
	u32 tries;
};

static struct svc_pending_release svc_pending[SVC_PENDING_MAX];
static u32 svc_pending_n;
static u32 svc_pending_next;

static u64 svc_pending_rescued;	/* stall-class: entries the old >= dedup would have dropped */
static u32 svc_pending_rescued_log;
/*
 * STALLFREE: the pending ring silently overwrote its oldest entry when full
 * (an evicted release is a client wait that never clears). The counters are
 * hoisted next to the ledger counters so the periodic diag (above) can print
 * them; the ring is a bounded queue, so under churn this is the back-pressure
 * signal, not an error path.
 */

static void svc_pending_add(u64 va, u32 payload, u32 op)
{
	u32 i;

	if (!payload)
		return;
	for (i = 0; i < svc_pending_n; i++) {
		if (svc_pending[i].va != va)
			continue;
		/*
		 * Stall-class fix (R1): only an EXACT duplicate may be
		 * dropped. The old rule dropped every release behind an
		 * already-queued higher payload; in a burst the queue could
		 * end up holding only the last value (observed: payloads 7..34
		 * decoded, queue held {7,34}, the guest word stopped short of
		 * the waiter's value and the client spun forever with
		 * starved=0). Distinct releases must always queue - the apply
		 * pass already stale-drops values the word has passed.
		 */
		if (svc_pending[i].payload == payload &&
		    svc_pending[i].op == op)
			return;
		if (svc_pending[i].payload >= payload) {
			svc_pending_rescued++;
			if (svc_pending_rescued_log < 32) {
				svc_pending_rescued_log++;
				pr_info("sema-svc: pending rescue va=0x%llx pay=%u op=%u (queued; ahead entry pay=%u op=%u)\n",
					va, payload, op,
					svc_pending[i].payload,
					svc_pending[i].op);
			}
		}
	}
	if (svc_pending_n < SVC_PENDING_MAX) {
		i = svc_pending_n++;
	} else {
		i = svc_pending_next++ % SVC_PENDING_MAX;
		svc_pending_ovf++;
		if (svc_pending_ovf_log < 8) {
			svc_pending_ovf_log++;
			pr_warn("sema-svc: PENDING-OVF ring full (%u); overwriting oldest entry va=0x%llx pay=%u op=%u (n=%llu)\n",
				SVC_PENDING_MAX, svc_pending[i].va,
				svc_pending[i].payload, svc_pending[i].op,
				svc_pending_ovf);
		}
	}
	svc_pending[i].va = va;
	svc_pending[i].payload = payload;
	svc_pending[i].op = op;
	svc_pending[i].tries = 0;
	svc_pending[i].h = svc.cur_ch;
}

/*
 * ISSUE-0002: reset every discovery artifact that was learned from the
 * client that just closed (see svc_sess_flush). Runs at the top of
 * svc_rebuild, after the last channel of the previous session unregistered,
 * so the next client re-discovers its own map/pins/page directory from its
 * own content exactly like a fresh boot - which is the configuration that
 * is reproducibly green. Held releases belong to waiters that no longer
 * exist; drop them instead of resolving them against the next session.
 */
static void svc_gr_diag_reset(void);	/* m150: defined with the fill diag */
/* r604: defined next to the per-VA defer tables; clears both on session end
 * (they are keyed by push VA alone and the UVM pool reuses those VAs). */
static void svc_gr_defer_reset(void);

static void svc_session_flush(void)
{
	unsigned long flags;
	u32 i;

	/*
	 * m167: never wipe a LIVE session. The flush is requested when a
	 * channel close leaves the table empty, but that transition fires
	 * during ordinary UVM channel cycling and the deferred execution can
	 * land after the same client (or the next client, when its chan_add
	 * raced the requested flush) has registered channels again - r169:
	 * the flush executed 2.5 s after smiley's launch with its channels
	 * live (registered 7 s earlier), wiped the queued completion releases,
	 * and the client spun forever in uvm_channel_is_value_completed
	 * (release never applied; pool word frozen). A live channel's session
	 * owns the tables - skipping is always safe because a genuine session
	 * end re-arms the flush when its own channels close.
	 */
	{
		bool live = false;

		spin_lock_irqsave(&svc.chan_lock, flags);
		for (i = 0; i < SVC_MAX_CHANNELS; i++)
			if (svc.chan[i].valid) {
				live = true;
				break;
			}
		spin_unlock_irqrestore(&svc.chan_lock, flags);
		if (live) {
			pr_info("sema-svc: session flush skipped: live channel(s) present (deferred flush raced a new session registration)\n");
			return;
		}
	}

	svc_gr_diag_reset();		/* m150: per-session diagnostic budgets */
	svc_gr_defer_reset();		/* r604: per-session defer latches */
	svc_grpark_reset();		/* r633: per-session parked GR releases */
	svc_gr_synth_ep_reset();	/* r633: per-session synthetic budgets */
	svc_dst_guard_reset();		/* r609: per-session device-dst windows */
	svc.map_n = 0;
	svc_pb_n = 0;
	svc_pd_found = 0;
	svc_pd_attempts = 0;
	svc_pd_best = 0;
	svc_pd_cands = 0;
	svc_pd_ev_hash = 0;
	/*
	 * m177c: the UVM ring-space directory is per-client guest memory
	 * (and its samples come from this session's rings): reset with the
	 * session like the primary slot.
	 */
	svc_pd_r_found = 0;
	svc_pd_r_attempts = 0;
	svc_pd_r_base = 0;
	svc_pd_r_ev_hash = 0;
	svc_pd_r_n = 0;
	/*
	 * m177: svc.direct_base is NOT cleared here. It is the guest kernel's
	 * direct-map base - a per-BOOT constant, identical for every client
	 * session of the same guest boot - and it is the gate and input of
	 * the pin-free resolution paths (svc_targeted_resolve). Clearing it
	 * per session forced every client to wait for a rebuild scan while
	 * its first cudaMalloc polled, and made the module depend on the
	 * host pin tools entirely. It is wiped on a guest reboot by
	 * svc_guest_reset_wipe() (gsp_sema_service_guest_reset()).
	 */
	svc_pending_n = 0;
	svc_pending_next = 0;
	/*
	 * ISSUE-0002 (r62): the previous client's held releases belong to
	 * waiters that no longer exist; drop the slots instead of resolving
	 * them against the next session.
	 */
	svc_opdef_reset_all();
	svc_pool_pa_n = 0;
	svc_pool_pa_next = 0;
	/*
	 * m168 addendum (r171): the UVM semaphore pool is per-CLIENT, not
	 * per-boot. The boot cache's conflict line proved it: the same VA
	 * resolved to a different PA for the next client
	 * (cached=0x1247b5000 new=0x1321fa000). A cache surviving the flush
	 * therefore served the previous client's dead page: the release was
	 * applied (read-back passes on a dead-but-readable page), dropped
	 * from pending, and the live client spun forever. Session-scope the
	 * cache; the scanner's per-client resolution is the source of truth.
	 */
	svc_pool_boot_n = 0;
	svc_pool_boot_next = 0;
	svc_retry_next = 0;
	svc_fwd_rel_n = 0;
	svc_grce_dst_ring_next = 0;
	svc_ring_done = 0;
	/*
	 * Push-buffer and GR-ring discovery are boot-scoped bitmaps (and pass
	 * budgets): a rank marked done stays marked even though this flush
	 * just wiped the pins the mark stood for. The next client reuses the
	 * same ranks, so discovery would skip every one of them and its push
	 * pages could never be paired - the observed second-client hang where
	 * its releases are dropped ("no slot registered") and the guest waits
	 * forever. Re-arm the discovery state with the session (ISSUE-0002).
	 */
	svc_pb_done = 0;
	svc_pb_passes = 0;
	svc_pb_idle = 0;
	svc_pb_last = 0;
	svc_pb_last_n = 0;
	svc_gr_ring_done = 0;
	svc_ring_n = 0;
	/*
	 * The learned tables are session state too: the primary VA->PA pin
	 * table (consulted before every other source), the counter-derived
	 * cache (serves a cached PA without re-proving it) and the hot-page
	 * scan bitmap. Leaving them made the second client resolve through
	 * the first client's pages.
	 */
	memset(svc.pin, 0, sizeof(svc.pin));
	svc.pin_n = 0;
	/*
	 * Host-injected pins are session-scoped too: the streaming tool
	 * follows the live client's pid, so at session end its entries are
	 * stale. Leaving them let the next client resolve through the
	 * previous client's pages (same VAs, new PAs) - the second-client
	 * exit hang. The injection queue itself is drained on this thread
	 * (svc_handle_map_add), so this clear cannot race it.
	 */
	memset(svc.ipin, 0, sizeof(svc.ipin));
	svc.ipin_n = 0;
	/*
	 * Displaced conflicting injections are session state too: the pairs
	 * name the previous client's pages (ISSUE-0002 fan-out).
	 */
	memset(svc_ipin_alt, 0, sizeof(svc_ipin_alt));
	memset(svc_cnt_der, 0, sizeof(svc_cnt_der));
	svc_cnt_der_n = 0;
	/* r551: delivered-release marks are per-session (same handles reused). */
	memset(svc_opdef_done, 0, sizeof(svc_opdef_done));
	svc_opdef_done_next = 0;
	/*
	 * r565: the GR exactly-once memories are boot-scoped caches keyed
	 * (partly) by push VA, and the UVM pool reuses the same launch push
	 * VAs for every client of the boot. svc_gr_cap_hist matches on the VA
	 * ALONE (8 entries, no hash), so a previous client's capture could
	 * classify a later client's fresh launch as "already captured" and
	 * skip it (`LAUNCH-SKIP (replay; already captured=1)`); the hash-keyed
	 * svc_gr_seen and the content-keyed svc_inline_once are lower risk but
	 * share the same lifetime. Reset all three per session - they refill
	 * within the session from the live client's own pushes.
	 */
	memset(svc_gr_cap_hist, 0, sizeof(svc_gr_cap_hist));
	svc_gr_cap_hist_pos = 0;
	memset(svc_gr_seen, 0, sizeof(svc_gr_seen));
	memset(svc_inline_once, 0, sizeof(svc_inline_once));
	svc_inline_once_next = 0;
	/*
	 * Re-arm the diagnostic log budgets per session. The first client of
	 * a boot would otherwise spend every budget and the next session's
	 * release path is invisible in exactly the runs that need diagnosis
	 * (ISSUE-0002: the second client hung with zero rel-apply lines
	 * because the counters were already exhausted by the first client).
	 */
	svc.counter_rel_dbg = 0;
	svc.crel_entry_dbg = 0;
	svc.walk_dbg = 0;
	svc.gr_rel_auth_log = 0;
	svc.counter_noslot_dbg = 0;
	svc.sem256_log = 0;
	svc.xfer_raw_log = 0;
	svc.pushtrace_all = 0;
	svc.opadd_log = 0;
	svc.dmatrace_log = 0;
	svc.copyent_log = 0;
	svc_wait_log = 0;
	svc_wait_pass_log = 0;
	svc_remapconst_log = 0;
	svc_pitch_log = 0;
	svc_fill_raw_log = 0;
	svc_lowfill_log = 0;
	svc_tabcopy_log = 0;
	svc_fill_noremap = 0;
	svc_wait_n = 0;
	svc_wait_rel_have = false;
	memset(svc_wait_holds, 0, sizeof(svc_wait_holds));
	svc.bigrun_log = 0;
	svc.lid_hdr_log = 0;
	svc.skiprun_log = 0;
	svc.mystery_log = 0;
	svc.next_hdr_log = 0;
	/*
	 * The push decode budget (`sema-push` lines) is per-session too: the
	 * first client of a boot otherwise spends it and the next session's
	 * release decode is invisible in exactly the runs that need diagnosis
	 * (the second client's missing release was undecodable in r25 because
	 * entry_log was already exhausted by the first client).
	 */
	svc.entry_log = 0;
	svc_pushalt_log = 0;
	/*
	 * m169: the op-trace budget is session state too. Left un-reset, the
	 * first client of a boot spends it and the failing client's copy ops
	 * are invisible in exactly the runs that need them (r172: streams2's
	 * H2D evidence was blacked out because the shared budget was spent at
	 * 29704, before the client ran).
	 */
	svc.op_trace_log = 0;
	/*
	 * Per-entry/stream decode diagnostics are per-session: the first
	 * client otherwise spends them and the second client's CE->GR
	 * transition is invisible (r24-r30: c2's follow-up pushes never
	 * surfaced).
	 */
	svc.gpfifo_entry_log = 0;
	svc_dbg_streams = 0;
	svc_chan_put_log = 0;
	memset(svc_put_log_at, 0, sizeof(svc_put_log_at));
	svc_userd_dbg = 0;
	memset(svc_userd_dbg_ch, 0, sizeof(svc_userd_dbg_ch));
	svc_userd_sweep_log = 0;
	memset(svc_userd_sweep_at, 0, sizeof(svc_userd_sweep_at));
	memset(svc_userd_sweep_n, 0, sizeof(svc_userd_sweep_n));
	memset(svc_hot, 0, sizeof(svc_hot));
	memset(svc_retry_q, 0, sizeof(svc_retry_q));
	memset(svc_pool_pa, 0, sizeof(svc_pool_pa));
	memset(svc_fwd_rel, 0, sizeof(svc_fwd_rel));
	memset(svc_inline_once, 0, sizeof(svc_inline_once));
	svc_inline_once_next = 0;
	memset(svc_grce_dst_ring, 0, sizeof(svc_grce_dst_ring));
	for (i = 0; i < SVC_VAS_SLOTS; i++) {
		if (svc_vas[i].data)
			kfree(svc_vas[i].data);
		svc_vas[i].data = NULL;
		svc_vas[i].va_page = 0;
	}
	svc_vas_n = 0;
	memset(svc.lat, 0, sizeof(svc.lat));
	/* m171 (AGENT-F R2): the write/read ledger is per-session. */
	svc_ledger_clear();
	spin_lock_irqsave(&svc.vas_lock, flags);
	for (i = 0; i < SVC_MAX_VASPACES; i++)
		svc.vas[i].valid = false;
	spin_unlock_irqrestore(&svc.vas_lock, flags);
	/*
	 * m176: carryover state that previously survived the flush and could
	 * poison the next client:
	 *  - user-verified scan failures (tr_failed) held the pool VA page for
	 *    60 s even after the new client's page was reachable by targeted
	 *    scan - clear them so the next session starts unblocked;
	 *  - a forwarding hold whose channel is gone is resolved against a
	 *    recycled handle with stale entry indices - drop it (no channels
	 *    are live by definition of this flush);
	 *  - the captured GR candidate belongs to the dead session's QMD/push;
	 *    offering it to a recycled channel would replay a dead launch.
	 */
	memset(tr_failed, 0, sizeof(tr_failed));
	tr_fail_next = 0;
	svc_fwd_hold_clear();
	memset(&svc_gr_cand, 0, sizeof(svc_gr_cand));
	/* m176: re-arm the opdef diagnostic budget (it was never per-session,
	 * so a late client's strand could be silent). */
	svc_opdef_log = 0;
	/* One-cycle diag budgets (C2/C3/C7/C8/C9/C10) are per-session too. */
	svc_relx_log = 0;
	svc_opdef_clr_log = 0;
	svc_busy_defer_log = 0;
	svc_hold_fb_log = 0;
	svc_cand_ovw_log = 0;
	svc_inline_recs_log = 0;
	/*
	 * r401: the exactly-once capture memory is session-scoped. A new
	 * client's pushes restart their release counters, so their content
	 * (and hence hash) can collide with the previous client's - keeping
	 * the table would wrongly classify a fresh launch of the new
	 * session as already captured (LAUNCH-SKIP, silent drop).
	 */
	memset(svc_gr_seen, 0, sizeof(svc_gr_seen));
	svc_gr_seen_stale = 0;
	/* m176: new session generation - channels and scrubbers re-stamp on
	 * registration and never inherit per-session learned state. */
	svc_sess_gen++;
	pr_info("sema-svc: session flush (all channels closed): discovery state reset for the next client (gen %u)\n",
		svc_sess_gen);
}

/*
 * m177: boot-scoped wipe for a GUEST boot (RM reload). Unlike the
 * per-client session flush this clears the state that is valid for one
 * guest boot only: the direct-map base and every content-scanned table.
 * Runs on the svc thread (svc_guest_reset_wipe is invoked from the thread
 * loop below), the only writer of this state.
 */
static void svc_guest_reset_wipe(void)
{
	svc.direct_base = 0;
	svc.map_n = 0;
	svc_pd_found = 0;
	svc_pd_attempts = 0;
	svc_pd_best = 0;
	svc_pd_cands = 0;
	svc_pd_ev_hash = 0;
	svc_pd_r_found = 0;
	svc_pd_r_attempts = 0;
	svc_pd_r_base = 0;
	svc_pd_r_ev_hash = 0;
	svc_pd_r_n = 0;
	svc_pb_n = 0;
	svc_pool_boot_n = 0;
	svc_pool_boot_next = 0;
	svc_pool_pa_n = 0;
	svc_pool_pa_next = 0;
	memset(svc_pool_pa, 0, sizeof(svc_pool_pa));
	memset(tr_failed, 0, sizeof(tr_failed));
	tr_fail_next = 0;
	memset(svc.lat, 0, sizeof(svc.lat));
	pr_info("sema-svc: guest reset: boot-scoped discovery state wiped (direct_base, map, caches)\n");
}

/*
 * m177: called by gsp_rm_emu_reset() when the guest's GSP-RM is (re)loaded
 * - a new guest boot, where every VA->PA relation can have changed. The
 * request is latched and executed on the svc thread, which owns the
 * discovery state (a cross-thread wipe here would race svc_rebuild).
 */
void gsp_sema_service_guest_reset(void)
{
	WRITE_ONCE(svc_guest_reset_req, 1);
	if (svc.task)
		wake_up_process(svc.task);
}

/*
 * r317: queue a pass's recorded forward releases through the pending
 * machinery instead of applying them at a hold break / fallback while an
 * op of that pass is still owed. Applying the fence early let the driver
 * refill the ping-pong staging before the copy read it (the cold-run
 * capture gap: vector_add run 1 of every cold boot, last ~2 chunks). The
 * pending store applies each release once the word resolves (the copy has
 * run by then, since the op execution is what clears the pending state on
 * the retry).
 */
static void svc_fwd_rel_queue_pending(struct svc_fwd_rel *rel, u8 n)
{
	u8 i;

	for (i = 0; i < n; i++)
		svc_pending_add(rel[i].va, rel[i].payload,
				rel[i].inc_claimed ? 1u : 0u);
}

/*
 * Loud, bounded telemetry for a starved deferred release (ISSUE-0001).
 * Called from the two "no translation yet, keep" paths of
 * svc_apply_pending() with an incremented try count; logs at 4/64/1024
 * attempts so a live stall names the exact VA that is starving the guest
 * tracker without flooding a healthy run.
 */
static void svc_pending_note_starved(struct svc_pending_release *p)
{
	if (p->tries == 4 || p->tries == 64 || p->tries == 1024)
		pr_info("sema-svc: pending release starved va=0x%llx payload=%u tries=%u (no VA->PA for the pool/waiter page; the guest tracker cannot complete until this applies)\n",
			p->va, p->payload, p->tries);
}

static void svc_apply_pending(struct nv_vgpu_device *vgpu)
{
	u32 i = 0;

	while (i < svc_pending_n) {
		struct svc_pending_release *p = &svc_pending[i];
		u32 cur = 0;

		if (svc_pool_sem_va(p->va)) {
			u64 ppa = 0;
			int pap = SVC_APERTURE_SYS;

			/*
			 * Judge a pool semaphore only through the verified
			 * resolver: the learned map can answer with a stale
			 * page whose value makes this release look already
			 * delivered and drops it (see svc_sem_write).
			 * r316: resolve with the channel the release was
			 * decoded for (h=0 never matches the per-channel
			 * pool entries - matmul r322 starved/hung).
			 */
			if (svc_pool_pa_resolve(vgpu, p->h, p->va, &ppa, &pap,
						NULL)) {
				/* not translatable yet: keep (ISSUE-0001) */
				p->tries++;
				svc_pending_note_starved(p);
				i++;
				continue;
			}
			if (svc_read_ap(vgpu, ppa, svc_ap_of(pap), &cur,
					sizeof(cur))) {
				p->tries++;
				svc_pending_note_starved(p);
				i++;
				continue;
			}
		} else if (svc_sem_read(vgpu, p->va, &cur)) {
			/* translation still missing: keep waiting */
			p->tries++;
			svc_pending_note_starved(p);
			i++;
			continue;
		}
		/*
		 * An increment entry adds to the word, so payload <= cur
		 * is not stale (the base write can equal the payload). For
		 * a pool VA the base may not have landed: applying while
		 * the word is still 0 is absorbed, so hold and retry.
		 */
		if (svc_pool_sem_va(p->va) && svc_pool_hold_active_va(p->va)) {
			p->tries++;
			svc_pending_note_starved(p);
			i++;
			continue;
		}
		if (p->op) {
			if (svc_pool_sem_va(p->va) && !cur) {
				p->tries++;
				svc_pending_note_starved(p);
				i++;
				continue;
			}
			if (p->payload > 0x100000) {
				svc_pending[i] =
					svc_pending[--svc_pending_n];
				continue;
			}
		} else if (p->payload <= cur ||
			   p->payload - cur > 0x100000) {
			svc_pending[i] = svc_pending[--svc_pending_n];
			continue;
		}
		if (!svc_sem_write(vgpu, 0, p->va,
				   p->op ? cur + p->payload : p->payload)) {
			svc.releases_applied++;
			svc.post_hint_until = jiffies + msecs_to_jiffies(SVC_POST_HINT_MS);
			if (gsp_sema_dbg)
				pr_info("sema-svc: deferred release va=0x%llx payload=%u (was cur=%u)\n",
					p->va, p->payload, cur);
			svc_pending[i] = svc_pending[--svc_pending_n];
			continue;
		}
		i++;	/* unresolved: try again next pass */
	}
}

/*
 * Look for CE semaphore-release method groups inside mapped pages:
 *
 *   [INC_METHOD header (addr>>2 == 0x240, count == 3)]
 *   [upper 32 bits of semaphore VA]
 *   [lower 32 bits of semaphore VA]
 *   [payload]
 *   [method stream continues]
 *
 * Apply by writing payload to the semaphore slot, but only in order
 * (current == payload - 1) so that UVM's tracker never sees a jump.
 */
static u32 svc_apply_page_data(struct nv_vgpu_device *vgpu, const u8 *buf,
			       u64 pa_page)
{
	/*
	 * DISABLED: releases decoded from swept pages are false positives that
	 * write through whatever translation the VA happens to have and corrupt
	 * live guest memory. Two confirmed incidents: during guest boot (a
	 * task's CPU field, guest scheduler panic) and while channels were
	 * valid (PAGE_FLAGS_CHECK_AT_FREE / bad rss-counter, counter-page
	 * slots polluted with payloads like 0x10000). Real releases are
	 * applied only from pushes the pump reads through a channel's GPFIFO
	 * translation, with svc_fake_release / svc_counter_release_apply as
	 * the channel-anchored fallbacks. This function stays as the single
	 * place that would re-enable page-content heuristics.
	 */
	(void)vgpu;
	(void)buf;
	(void)pa_page;
	return 0;
}

static u32 __maybe_unused __svc_apply_page_data_disabled(struct nv_vgpu_device *vgpu,
					  const u8 *buf, u64 pa_page)
{
	u32 off, applied = 0;

	for (off = 0; off + 16 <= SEMA_PAGE_SIZE; off += 4) {
		u32 hdr, hi, lo, payload;
		u64 va, pa, cur;
		u32 cur32;

		memcpy(&hdr, buf + off, 4);
		/* observed: 0x20038090 -> count 3, addr>>2 low bits 0x90, subch 0x8000 */
		if (((hdr >> 16) & 0xff) != CE_SEMA_HDR_COUNT)
			continue;
		if ((hdr & 0xff) != CE_SEMA_HDR_ADDR)
			continue;

		memcpy(&hi, buf + off + 4, 4);
		memcpy(&lo, buf + off + 8, 4);
		memcpy(&payload, buf + off + 12, 4);

		/*
		 * The word after the release must look like the continuation of
		 * a method stream: the CE LAUNCH_DMA this group normally
		 * precedes, or another INC_METHOD header. Compute/GR pushes put
		 * arbitrary methods after a release (channel setup, GPFIFO
		 * updates), so requiring LAUNCH_DMA alone silently drops their
		 * releases - the client tracker semaphores those pushes release
		 * are exactly the ones clients wait on. Random
		 * {0x20038090, hi, lo, payload} runs in unrelated data almost
		 * never satisfy either shape.
		 */
		if (off + 20 <= SEMA_PAGE_SIZE) {
			u32 dma;

			memcpy(&dma, buf + off + 16, 4);
			if (((dma >> 16) & 0xff) != CE_DMA_HDR_COUNT ||
			    (dma & 0xff) != CE_DMA_HDR_ADDR) {
				u32 type = (dma >> 29) & 0x7;
				u32 cnt = (dma >> 16) & 0xfff;

				if (type < 1 || type > 4 || !cnt || cnt > 16)
					continue;
			}
		} else {
			continue;
		}

		if (hi > 0xffff || payload == 0 || payload > 0x10000000)
			continue;

		va = ((u64)hi << 32) | lo;
		if (va < SEMA_VA_LO || va >= SEMA_VA_HI)
			continue;

		svc.releases_seen++;

		cur32 = 0;
		if (svc_sem_read(vgpu, va, &cur32)) {
			svc.releases_missed++;
			svc_pending_add(va, payload, 0);
			if (svc.releases_missed_log < 16 &&
			    va != svc.last_miss_va) {
				svc.last_miss_va = va;
				svc.releases_missed_log++;
				pr_info("sema-svc: release miss va=0x%llx payload=%u (no translation)\n",
					va, payload);
			}
			continue;
		}
		cur = cur32;

		/*
		 * Forward progress only. A payload at or below the slot's
		 * current value is a stale copy of an already-completed push.
		 * Any payload ahead of the slot is applied even across a gap:
		 * UVM tolerates forward jumps up to
		 * 2 * UVM_CHANNEL_NUM_GPFIFO_ENTRIES_MAX (2M) when polling, and
		 * a gap only means we missed seeing an intermediate push (push
		 * buffers are recycled). Bound the jump to keep false
		 * positives harmless.
		 */
		if (payload <= cur || payload - cur > 0x100000) {
			svc.releases_stale++;
			continue;
		}

		/*
		 * F1-b: while the forwarded GR launch this release belongs to
		 * is still in flight, the sweep must not author its QMD
		 * completion word - the backend poll would break on a
		 * host-authored ack (r198: qmd_rel satisfied ~6 ms after the
		 * doorbell, zero engine writes). Defer: nothing is written or
		 * consumed here; the release stays in the guest page and later
		 * sweep passes re-see it, while the hold/fallback path owns a
		 * failed hardware copy.
		 */
		if (gsp_sema_gr_swrel_gate && svc_gr_rel_inflight(va, NULL)) {
			if (svc.gr_rel_auth_log < 256) {
				svc.gr_rel_auth_log++;
				pr_info("sema-diag: GR-REL-AUTHOR src=sweep va=0x%llx pay=%u h=0x%x DEFER\n",
					va, payload, 0u);
			}
			continue;
		}

		/*
		 * A release at page offset 0x10 with payload 1 in front of a
		 * channel's first push identifies the page as that channel's
		 * push-buffer base (see svc_pb_add).
		 */
		if (off == 0x10 && hi == 1 && payload == 1 &&
		    (lo & 0xfff) < 0x20 && svc_pb_first_push(buf))
			svc_pb_add(pa_page, lo & 0xfff);

		/*
		 * F1-a: tag software authorship of the forwarded launch's
		 * release word (gate off, or the request already resolved and
		 * the forward progress rule still allows the write).
		 */
		if (svc_gr_rel_match(va, NULL) &&
		    svc.gr_rel_auth_log < 256) {
			svc.gr_rel_auth_log++;
			pr_info("sema-diag: GR-REL-AUTHOR src=sweep va=0x%llx pay=%u h=0x%x\n",
				va, payload, 0u);
		}

		if (svc_sem_write(vgpu, 0, va, payload) == 0) {
			svc.releases_applied++;
			svc.post_hint_until = jiffies + msecs_to_jiffies(SVC_POST_HINT_MS);
			applied++;
			if (payload != cur + 1) {
				svc.releases_jumped++;
				pr_info("sema-svc: applied va=0x%llx pa=0x%llx payload=%u (gap: cur=%u)\n",
					va, pa, payload, cur32);
			} else if (gsp_sema_dbg &&
				   (svc.releases_applied <= 64 ||
				    (svc.releases_applied % 100) == 0)) {
				pr_info("sema-svc: applied va=0x%llx pa=0x%llx payload=%u\n",
					va, pa, payload);
			}
		}
	}
	return applied;
}

static u32 svc_apply_page(struct nv_vgpu_device *vgpu, u8 *buf, u64 pa_page)
{
	if (svc_read(vgpu, pa_page, buf, SEMA_PAGE_SIZE))
		return 0;
	return svc_apply_page_data(vgpu, buf, pa_page);
}

/*
 * Rolling scan: walk guest RAM in bounded windows (round-robin) looking for
 * semaphore-release groups. Push buffers can live anywhere in the guest's
 * system memory, including pages we have no VA mapping for; only the
 * *semaphore* address inside a release needs to resolve through the map.
 */
#define SVC_SCAN_WINDOW	(32ULL << 20)	/* 32 MB per pass */
#define SVC_MBUF_MAX	6		/* rescue pin candidates */

/*
 * Rescan the pages that have carried release groups before. Pushbuffer pools
 * are recycled, so a page that once held a release is very likely to hold the
 * next one; catching it here applies the release within a pass instead of
 * waiting for the rolling sweep to come around again.
 */
#define SVC_HOT_BUDGET	512
static u64 svc_hot_cursor;

static void svc_apply_hot(struct nv_vgpu_device *vgpu)
{
	static u8 *buf;
	u64 i, scanned = 0;

	if (!buf) {
		buf = kmalloc(SEMA_PAGE_SIZE, GFP_KERNEL);
		if (!buf)
			return;
	}

	for (i = 0; i < SEMA_HOT_PAGES && scanned < SVC_HOT_BUDGET; i++) {
		u64 page = (svc_hot_cursor + i) % SEMA_HOT_PAGES;
		u64 gpa = page * SEMA_PAGE_SIZE;

		if (!test_bit(page, svc_hot))
			continue;
		if (svc_read(vgpu, gpa, buf, SEMA_PAGE_SIZE))
			continue;
		svc_apply_page_data(vgpu, buf, gpa);
		scanned++;
	}
	svc_hot_cursor = (svc_hot_cursor + i) % SEMA_HOT_PAGES;
}

static void svc_apply_pushes(struct nv_vgpu_device *vgpu)
{
	static u8 *buf;
	u64 start = svc_scan_cursor;
	u64 end = start + SVC_SCAN_WINDOW;
	u64 gpa;

	if (!buf) {
		buf = kmalloc(SVC_SCAN_CHUNK, GFP_KERNEL);
		if (!buf)
			return;
	}
	if (end > SEMA_PA_MAX)
		end = SEMA_PA_MAX;

	svc_apply_hot(vgpu);

	for (gpa = start; gpa < end; gpa += SVC_SCAN_CHUNK) {
		u32 o;

		if (svc_read(vgpu, gpa, buf, SVC_SCAN_CHUNK))
			continue;
		for (o = 0; o < SVC_SCAN_CHUNK; o += SEMA_PAGE_SIZE) {
			u64 seen = svc.releases_seen;

			svc_apply_page_data(vgpu, buf + o, gpa + o);
			if (svc.releases_seen != seen)
				svc_mark_hot(gpa + o);
		}
	}

	svc_scan_cursor = (end >= SEMA_PA_MAX) ? 0 : end;
}

/*
 * Fast full-RAM apply pass, sliced.
 *
 * The rolling sweep visits only 32 MB per service pass, so a push page that
 * appears just after the cursor passed it waits a full cycle (minutes at the
 * current rebuild cost) before its release is applied. When a channel has
 * pending GPFIFO entries the pump cannot execute (missing or wrong VA
 * translation), sweep guest RAM quickly instead: each service pass decodes
 * one slice, so the client wait clears within a couple of seconds while the
 * thread stays responsive to the sysfs control path. No separate rate limit:
 * the slice cursor is the pacing, and a clean pass re-runs only while some
 * channel is still stalled.
 */
#define SVC_FAST_SLICE	(256ULL << 20)

static void svc_apply_sweep_slice(struct nv_vgpu_device *vgpu)
{
	static u8 *buf;
	u64 start = svc.fast_cursor;
	u64 end = start + SVC_FAST_SLICE;
	u64 gpa;
	u32 pages = 0;
	bool complete;

	if (end > SEMA_PA_MAX)
		end = SEMA_PA_MAX;
	complete = (end >= SEMA_PA_MAX);

	/*
	 * Back off after a full pass that applied nothing: a stalled channel
	 * with no applicable release in RAM would otherwise keep a 6 GB pass
	 * running forever. A recent VA->PA injection clears the hold: the
	 * translation landscape changed, so the sweep can apply something now.
	 */
	if (start == 0) {
		if (time_before(jiffies, (unsigned long)svc.fast_hold_until) &&
		    time_after(jiffies, (unsigned long)svc.fast_force_until))
			return;
		svc.fast_pass_applied = svc.releases_applied;
	}

	if (!buf) {
		buf = kmalloc(SVC_SCAN_CHUNK, GFP_KERNEL);
		if (!buf)
			return;
	}

	for (gpa = start; gpa < end; gpa += SVC_SCAN_CHUNK) {
		u32 o;

		if (svc_read(vgpu, gpa, buf, SVC_SCAN_CHUNK))
			continue;
		for (o = 0; o < SVC_SCAN_CHUNK; o += SEMA_PAGE_SIZE) {
			u64 seen = svc.releases_seen;

			svc_apply_page_data(vgpu, buf + o, gpa + o);
			if (svc.releases_seen != seen) {
				svc_mark_hot(gpa + o);
				pages++;
			}
		}
	}

	svc.fast_cursor = complete ? 0 : end;
	if (complete) {
		svc.fast_passes++;
		if (svc.releases_applied == svc.fast_pass_applied)
			svc.fast_hold_until = jiffies + 3 * HZ;
		if (svc.releases_applied != svc.fast_pass_applied ||
		    svc.fast_passes <= 8)
			pr_info("sema-svc: fast sweep #%llu done: applied=%llu (+%llu), pages=%u\n",
				svc.fast_passes, svc.releases_applied,
				svc.releases_applied - svc.fast_pass_applied,
				pages);
	}
}

static void svc_pb_note(struct nv_vgpu_device *vgpu, const u8 *buf, u64 pa_page)
{
	u32 hdr, hi, lo, payload;

	(void)vgpu;
	memcpy(&hdr, buf + 0x10, 4);
	if (((hdr >> 16) & 0xff) != CE_SEMA_HDR_COUNT ||
	    (hdr & 0xff) != CE_SEMA_HDR_ADDR)
		return;
	memcpy(&hi, buf + 0x14, 4);
	memcpy(&lo, buf + 0x18, 4);
	memcpy(&payload, buf + 0x1c, 4);
	if (hi != 1 || payload != 1 || (lo & 0xfff) >= 0x20)
		return;
	if (!svc_pb_first_push(buf))
		return;
	svc_pb_add(pa_page, lo & 0xfff);
	svc_mark_hot(pa_page);
}

/*
 * Dedicated pass for the push-buffer base pages: a chunked walk of guest RAM
 * completes in a couple of seconds, where the rolling sweep visits only 32 MB
 * per pass. It runs while CE channels exist and stops once enough bases are
 * known, so a page that appears while a client waits on it is pinned and
 * pumped immediately.
 */
static void svc_pb_discover(struct nv_vgpu_device *vgpu)
{
	unsigned long flags;
	u8 *buf;
	u64 gpa;
	bool ce = false, need = false;
	int i;

	spin_lock_irqsave(&svc.chan_lock, flags);
	for (i = 0; i < SVC_MAX_CHANNELS; i++) {
		u32 slot, k;
		bool have = false;

		if (!svc.chan[i].valid || svc.chan[i].vgpu != vgpu ||
		    !svc.chan[i].engine_type)
			continue;
		ce = true;
		if (svc.chan[i].ce_index >= 32)
			continue;
		if (test_bit(svc.chan[i].ce_index, &svc_pb_done))
			continue;
		/*
		 * "Need" means no content-discovered base exists for this
		 * channel's release slot yet. Once the base is recorded the
		 * pass can idle out even if the pump has not paired the
		 * window; pairing is a pump concern, not a discovery one.
		 */
		slot = 4 * svc.chan[i].ce_index;
		for (k = 0; k < svc_pb_n; k++)
			if (svc_pb[k].slot == slot) {
				have = true;
				break;
			}
		if (!have)
			need = true;
	}
	spin_unlock_irqrestore(&svc.chan_lock, flags);
	if (!ce)
		return;

	/*
	 * Discovery stays alive while it is still finding bases or while a
	 * registered CE channel has no paired base (ISSUE-0001 durable
	 * direction). The old flat 12-pass budget stopped the pass even when
	 * a channel had appeared (or reappeared with a new client session)
	 * after the budget was spent, so its push-buffer base was never
	 * paired and every push depended on the slower per-page rescue and
	 * watcher pins. Stop only after SVC_PB_IDLE_PASSES consecutive
	 * passes with no new base AND no unpaired channel, with a hard cap
	 * so a channel that genuinely has no base page cannot scan forever.
	 * The 3 s rate limit and the chunked walk keep the service thread
	 * responsive.
	 */
	if (svc_pb_n >= SVC_PB_MAX || svc_pb_passes >= SVC_PB_PASS_MAX)
		return;
	if (svc_pb_idle >= SVC_PB_IDLE_PASSES && !need)
		return;
	if (time_before(jiffies, (unsigned long)svc_pb_last + 3 * HZ))
		return;

	buf = kmalloc(SVC_SCAN_CHUNK, GFP_KERNEL);
	if (!buf)
		return;

	svc_pb_passes++;
	svc_pb_last = jiffies;
	svc_pb_last_n = svc_pb_n;
	for (gpa = 0; gpa < SEMA_PA_MAX; gpa += SVC_SCAN_CHUNK) {
		u32 o;

		if (READ_ONCE(svc_sess_flush))
			break;	/* ISSUE-0002: a flush is waiting on this scan */
		if (svc_read(vgpu, gpa, buf, SVC_SCAN_CHUNK))
			continue;
		for (o = 0; o < SVC_SCAN_CHUNK; o += SEMA_PAGE_SIZE)
			svc_pb_note(vgpu, buf + o, gpa + o);
	}
	kfree(buf);
	if (svc_pb_n > svc_pb_last_n)
		svc_pb_idle = 0;
	else
		svc_pb_idle++;
	pr_info("sema-svc: push-buffer discovery pass %u done (%u bases, ring %u, idle %u)\n",
		svc_pb_passes, svc_pb_n, svc_ring_n, svc_pb_idle);
}

/*
 * Targeted pass: run the work in the pages we have mapped. The map covers the
 * allocations the guest has described to us - the pushbuffer pools among them
 * - so new pushes are picked up in milliseconds instead of waiting for the
 * rolling full-RAM scan to reach their page.
 */
#define SVC_SCAN_BUDGET	1024	/* pages per pass: bounds the read traffic */

static void svc_apply_mapped(struct nv_vgpu_device *vgpu)
{
	static u8 *buf;
	static u32 cursor;
	u32 i, scanned = 0;

	if (!buf) {
		buf = kmalloc(SEMA_PAGE_SIZE, GFP_KERNEL);
		if (!buf)
			return;
	}
	if (!svc.map_n)
		return;

	/* Known push pages first: recycled pushbuffers live there. */
	for (i = 0; i < svc.map_n && scanned < SVC_SCAN_BUDGET; i++) {
		u32 k = (cursor + i) % svc.map_n;
		u64 pa = svc.map[k].pa_page;

		if (test_bit(pa >> SEMA_PAGE_SHIFT, svc_hot)) {
			svc_apply_page(vgpu, buf, pa);
			scanned++;
		}
	}
	if (scanned)
		return;

	/* Bootstrap: walk the map in bounded windows until push pages are
	 * learned. */
	for (i = 0; i < svc.map_n && i < SVC_SCAN_BUDGET; i++) {
		u32 k = (cursor + i) % svc.map_n;

		svc_apply_page(vgpu, buf, svc.map[k].pa_page);
	}
	cursor = (cursor + i) % svc.map_n;
}

/* ------------------------------------------------------------------ */
/* GPFIFO-driven push execution                                        */
/* ------------------------------------------------------------------ */
/* Read `len` bytes at a GPU VA through the discovered VA->PA map. */
static int svc_read_va(struct nv_vgpu_device *vgpu, u64 va, void *buf,
		       size_t len)
{
	u8 *p = buf;

	while (len) {
		u64 pa = 0;
		size_t chunk = min_t(size_t, len,
				     SEMA_PAGE_SIZE - (va & (SEMA_PAGE_SIZE - 1)));
		int ap = SVC_APERTURE_SYS;

		if (svc_lookup(vgpu, va, &pa, &ap))
			return -ENOENT;
		if (svc_read_ap(vgpu, pa,
				ap == SVC_APERTURE_FB ? SVC_APERTURE_FB
						      : SVC_APERTURE_SYS,
				p, chunk))
			return -EIO;
		p += chunk;
		va += chunk;
		len -= chunk;
	}
	return 0;
}

/*
 * Read `len` bytes at a GPU VA through a trusted translation only. Push text
 * must never be fetched through the vidmem window convention: a sysmem-backed
 * pushbuffer VA above the window base answers with a vidmem offset and the
 * caller would decode zeros and mark work done that never ran.
 */
static int svc_read_va_trusted(struct nv_vgpu_device *vgpu, u64 va, void *buf,
			       size_t len)
{
	u8 *p = buf;

	while (len) {
		u64 pa = 0;
		size_t chunk = min_t(size_t, len,
				     SEMA_PAGE_SIZE - (va & (SEMA_PAGE_SIZE - 1)));
		int ap = SVC_APERTURE_SYS;

		if (svc_lookup_trusted(vgpu, va, &pa, &ap))
			return -ENOENT;
		if (svc_read_ap(vgpu, pa,
				ap == SVC_APERTURE_FB ? SVC_APERTURE_FB
						      : SVC_APERTURE_SYS,
				p, chunk))
			return -EIO;
		p += chunk;
		va += chunk;
		len -= chunk;
	}
	return 0;
}

/*
 * Probe the deferred-retry queue: re-attempt a trusted read of each queued
 * push VA about every 100 ms and log, once per entry, whether the content
 * became resolvable (with age and first word) or never did within the giveup
 * window. Observation only - no pins, no releases, no execution.
 */
static void svc_retry_poll(struct nv_vgpu_device *vgpu)
{
	u8 tmp[64];
	u32 i;

	for (i = 0; i < SVC_RETRY_Q; i++) {
		struct svc_retry *r = &svc_retry_q[i];
		unsigned long age;
		int rc;
		u32 w0 = 0;

		if (!r->at)
			continue;
		age = jiffies_to_msecs(jiffies - r->at);
		if (age > SVC_RETRY_GIVEUP_MS) {
			if (!r->logged) {
				r->logged = 1;
				pr_info("sema-retry: va=0x%llx len=%u want=%u gave up after %lu ms (never resolvable)\n",
					r->va, r->len, r->want, age);
			}
			r->at = 0;
			continue;
		}
		if (time_before(jiffies, r->last_try + msecs_to_jiffies(500)))
			continue;
		r->last_try = jiffies;
		svc_retry_probes++;
		rc = svc_read_va_trusted(vgpu, r->va, tmp,
					 min_t(size_t, r->len, sizeof(tmp)));
		if (rc && !r->logged) {
			r->logged = 1;
			pr_info("sema-retry: va=0x%llx len=%u want=%u GAVE UP after %lu ms (never resolvable)\n",
				r->va, r->len, r->want, age);
			r->at = 0;
			continue;
		}
		if (rc)
			continue;
		if (!r->logged) {
			u32 relpay = 0;
			bool have_rel = false;

			memcpy(&w0, tmp, 4);
			/*
			 * Extract the release payload from the page's tail so
			 * the expectation (`want`) and the content's own
			 * payload can be compared directly: an exact-match
			 * rescue rejects the correct page when the two differ
			 * (expectation drift), while a matching payload points
			 * at the stream/parse or a different-page problem.
			 */
			if (r->len >= 32) {
				u8 tail[64];
				size_t tlen = min_t(size_t, r->len,
						    sizeof(tail));
				u32 j;

				if (!svc_read_va_trusted(vgpu,
							 r->va + r->len - tlen,
							 tail, tlen)) {
					for (j = 0; j + 16 <= tlen; j += 4) {
						u32 hdr, hi;

						memcpy(&hdr, tail + j, 4);
						if (hdr != 0x20038090u)
							continue;
						memcpy(&hi, tail + j + 4, 4);
						if (hi != 1)
							continue;
						memcpy(&relpay, tail + j + 12,
						       4);
						have_rel = true;
					}
				}
			}
			r->logged = 1;
			pr_info("sema-retry: va=0x%llx len=%u want=%u resolvable after %lu ms w0=0x%08x rel=%d relpay=%u\n",
				r->va, r->len, r->want, age, w0,
				have_rel ? 1 : 0, relpay);
			r->at = 0;
		}
	}
}

/*
 * Linear fallback for a push-buffer window page.
 *
 * svc_pb_pair() pairs the window base VA with the base PA it found by content
 * and pins page N at base_pa + N*0x1000. That holds only while the guest's
 * push-buffer allocation is physically contiguous, which is not guaranteed
 * and was observed to change run-to-run. This returns the guess for a page in
 * the channel's window; callers consult it only after every validated
 * per-page source missed. Returns 0 with the page-aligned PA, -ENOENT when
 * the page is outside every window known for the channel's rank.
 */
static int svc_pb_win_lookup(const struct svc_channel *ch, u64 va_page,
			     u64 *pa_page)
{
	u32 slot, i;

	if (!ch || !ch->engine_type || ch->ce_index >= 32)
		return -ENOENT;
	slot = 4 * ch->ce_index;
	for (i = 0; i < svc_pb_n; i++) {
		u64 pa;

		if (svc_pb[i].slot != slot || !svc_pb[i].va ||
		    !svc_pb[i].pa_page)
			continue;
		if (va_page < svc_pb[i].va ||
		    va_page >= svc_pb[i].va + 0x100000ULL)
			continue;
		pa = svc_pb[i].pa_page + (va_page - svc_pb[i].va);
		if (pa >= SEMA_PA_MAX)
			return -ENOENT;
		*pa_page = pa;
		return 0;
	}
	return -ENOENT;
}

#define SVC_PUSH_PG_LOG_MAX	4

/*
 * One line when a push page resolved from a validated pin while the channel's
 * linear window guess would have answered differently - the non-contiguous
 * case the window convention gets wrong. Capped per channel and one line per
 * page so a boot log shows whether pins carried the read without per-push
 * spam. Behind sema_dbg like the other decode diagnostics.
 */
static void svc_pushpg_note(struct svc_channel *ch, u64 page_va, u64 pin_pa,
			    u64 win_pa)
{
	if (!gsp_sema_dbg || ch->pushpg_n >= SVC_PUSH_PG_LOG_MAX)
		return;
	if ((pin_pa & ~0xfffULL) == (win_pa & ~0xfffULL))
		return;			/* the window guess already agrees */
	if (ch->pushpg_va == page_va)
		return;
	ch->pushpg_va = page_va;
	ch->pushpg_n++;
	pr_info("sema-pushpg: h=0x%x va=0x%llx pin=1 pa=0x%llx win=0x%llx\n",
		ch->h_object, page_va, pin_pa & ~0xfffULL,
		win_pa & ~0xfffULL);
}

/*
 * Cheap candidate-arbitration prefix: a real push starts with a method header
 * (op 1/3/5 with a non-zero count, or a header-only 4/7), optionally after
 * the zero-filled header region UVM emits before large page-table pushes
 * (observed up to 0x1004 bytes). A zero page or unrelated data practically
 * never starts with one, so a wrong injected pin can be rejected before the
 * pump's full-stream parse. An all-zero chunk cannot refute the pin and is
 * accepted; the full parse is the final arbiter. The run length is
 * deliberately not bounded by the first chunk: a valid method run may span
 * into the next page and the full parse settles that.
 */
static bool svc_push_prefix_ok(const u8 *buf, size_t len)
{
	u32 hdr, op, count;
	size_t off = 0;

	while (off + 4 <= len) {
		memcpy(&hdr, buf + off, 4);
		if (hdr != 0)
			break;
		off += 4;
	}
	if (off + 4 > len)
		return true;		/* all zeros: not refutable here */
	op = (hdr >> 29) & 0x7;
	if (op == 4 || op == 7)		/* header-only methods */
		return true;
	if (op != 1 && op != 3 && op != 5)
		return false;
	count = (hdr >> 16) & 0xfff;
	return count != 0;
}

/* Fallback-line budget for the whole boot. */
static u32 svc_pushpg_fb_log;
/* Bounded split-read rejection lines (cross-page CE push, r129 class). */
static u32 svc_pushpg_split_log;

/*
 * Read a push the way the engine does: every 4 KB page of the range is
 * translated independently.
 *
 * The old push read trusted the window's linear mapping for the whole range
 * (through the pins svc_pb_pair installed). When the guest's push-buffer
 * allocation is not physically contiguous, the continuation page answered
 * with the wrong PA, the method-stream plausibility check failed, and the
 * release the client waited on was never applied (observed: push #25 on
 * h=0xcaf00012 at va=0x120000f58 crossing into a page whose PA was not
 * base+0x1000; the pool semaphore stalled at 24 and the guest UVM hung).
 *
 * Order per page:
 *   1. injected pin (svc_ipin_lookup): host-verified ground truth, but the
 *      content arbitrates - a pin whose first chunk does not start like a
 *      method stream is rejected and the remaining candidates are tried
 *      (observed: a wrong injected pin for the push page made every push
 *      decode no release, starving the client's tracker);
 *   2. the displaced injected pair (svc_ipin_alt_lookup): what the page
 *      resolved to before a later injection overwrote the primary slot -
 *      the fall-back when a foreign/stale injection shadowed a good page
 *      (observed r129: a continuation page of a cross-page CE push under
 *      an all-FF pin);
 *   3. validated self-pin (svc_pin_lookup_valid): read-back-validated pages
 *      (content rescue, first-push pairing), window guesses excluded;
 *   4. the channel's linear window mapping (svc_pb_win_lookup): last resort
 *      for a page no validated source knows;
 *   5. outside any window: the remaining trusted sources
 *      (svc_lookup_trusted), exactly the old behaviour for GR/other pushes.
 *
 * For a contiguous allocation every path resolves to the same PA the old
 * read returned, so the normal case is byte-for-byte unchanged; only a
 * non-contiguous or wrongly-pinned page changes behaviour (to its next
 * validated candidate). Reads stay defensively copied through
 * svc_read_ap()/vfio_dma_rw(), which enforce the aperture bounds.
 */
static int svc_read_va_push_ex(struct nv_vgpu_device *vgpu,
			       struct svc_channel *ch, u64 va, void *buf,
			       size_t len, bool skip_ipin)
{
	u8 *p = buf;

	while (len) {
		u64 page_va = va & ~(u64)(SEMA_PAGE_SIZE - 1);
		size_t chunk = min_t(size_t, len,
				     SEMA_PAGE_SIZE - (va & (SEMA_PAGE_SIZE - 1)));
		u64 pa = 0, win_pa = 0;
		int ap = SVC_APERTURE_SYS;
		bool have_win, done = false;
		bool first = (p == buf);
		int last_rc = -ENOENT;
		u32 src;

		have_win = !svc_pb_win_lookup(ch, page_va, &win_pa);

		for (src = 0; src < 5 && !done; src++) {
			bool via_ipin = false;
			bool untrusted = false;

			pa = 0;
			ap = SVC_APERTURE_SYS;
			switch (src) {
			case 0:
				if (skip_ipin ||
				    svc_ipin_lookup(va, &pa, &ap))
					continue;
				via_ipin = true;
				untrusted = true;
				if (have_win)
					svc_pushpg_note(ch, page_va, pa,
							win_pa);
				break;
			case 1:
				/*
				 * Displaced injected pin (svc_ipin_alt):
				 * the mapping this page had before a later
				 * injection overwrote it. The push decode
				 * is the consumer here, so a pin that no
				 * longer reads like the page's validated
				 * content (all-FF continuation chunks,
				 * see below) can fall back to the pair the
				 * current injection displaced.
				 */
				if (svc_ipin_alt_lookup(va, &pa, &ap))
					continue;
				untrusted = true;
				break;
			case 2:
				if (svc_pin_lookup_valid(va, &pa, &ap))
					continue;
				if (have_win)
					svc_pushpg_note(ch, page_va, pa,
							win_pa);
				break;
			case 3:
				if (!have_win)
					continue;
				pa = win_pa + (va & (SEMA_PAGE_SIZE - 1));
				ap = SVC_APERTURE_SYS;
				untrusted = true;
				break;
			default:
				/* learned cache / discovered map / page
				 * directories / targeted rm_mem resolve */
				if (svc_lookup_trusted(vgpu, va, &pa, &ap))
					continue;
				break;
			}

			if (ap == SVC_APERTURE_SYS && pa >= SEMA_PA_MAX) {
				last_rc = -EIO;
				continue;
			}
			if (svc_read_ap(vgpu, pa,
					ap == SVC_APERTURE_FB ?
						SVC_APERTURE_FB :
						SVC_APERTURE_SYS,
					p, chunk)) {
				last_rc = -EIO;
				continue;
			}
			if (via_ipin && first &&
			    !svc_push_prefix_ok(p, chunk))
				continue;	/* content says: wrong pin */
			/*
			 * A continuation chunk (not the push start) read from
			 * an unvalidated source can be a stale/foreign pin:
			 * observed r129, a 216-byte CE push whose last 24
			 * bytes (the SET_SEMAPHORE_A + LAUNCH_DMA) fell in a
			 * page whose injected pin resolved to an all-0xFF
			 * page while the first page was correct. A full
			 * chunk of 0xFF is never a method stream - fresh
			 * emulation pages read 0xFF - so reject it and try
			 * the remaining sources (the displaced alt pair
			 * first). The bounded line names the rejected
			 * (va, pa, src) for the post-mortem.
			 */
			if (untrusted && !first && chunk >= 64 &&
			    !memchr_inv(p, 0xff, chunk)) {
				if (svc_pushpg_split_log < 8) {
					svc_pushpg_split_log++;
					pr_info("sema-pushpg: split reject va=0x%llx pa=0x%llx src=%s (all-FF) at page 0x%llx\n",
						va, pa,
						src == 0 ? "ipin" :
						(src == 1 ? "ipin-alt" :
						 "win"),
						page_va);
				}
				last_rc = -EIO;
				continue;
			}
			/*
			 * ISSUE-0002 (r51): a window guess that reads ALL
			 * ZEROS cannot be right - the paired base page is
			 * real, so a zero first chunk means the linear window
			 * does not describe this page (r49: the second
			 * session's CE push pages read zeros and, because the
			 * read "succeeded", shadowed the per-page resolvers).
			 * Fall through to src=4 instead. Non-zero window
			 * content stays trusted exactly as before (r50:
			 * requiring method-stream plausibility rejected valid
			 * non-method push prefixes and corrupted c1).
			 */
			if (src == 3 && first && !memchr_inv(p, 0, chunk))
				continue;
			done = true;
		}
		if (!done)
			return last_rc;
		p += chunk;
		va += chunk;
		len -= chunk;
	}
	return 0;
}

static int svc_read_va_push(struct nv_vgpu_device *vgpu,
			    struct svc_channel *ch, u64 va, void *buf,
			    size_t len)
{
	return svc_read_va_push_ex(vgpu, ch, va, buf, len, false);
}

/*
 * Read the GPFIFO get/put pair from a candidate USERD. Returns 0 when the
 * values are plausible for a channel with `entries` GPFIFO slots.
 */
static int svc_userd_probe(struct nv_vgpu_device *vgpu, u64 pa, u32 as,
			   u32 entries, u32 *put, u32 *get)
{
	u32 p = 0, g = 0;

	if (!pa)
		return -EINVAL;
	if (svc_read_ap(vgpu, pa + SVC_USERD_GP_PUT, as, &p, sizeof(p)))
		return -ENOENT;
	if (svc_read_ap(vgpu, pa + SVC_USERD_GP_GET, as, &g, sizeof(g)))
		return -ENOENT;
	*put = p;
	*get = g;
	if (p > entries || g > p)
		return -EINVAL;
	if (!p && !g)
		return -EAGAIN;		/* plausible but idle: callers decide */
	return 0;
}

/*
 * Locate a channel's USERD. The allocation parameters carry an offset that is
 * relative to a client pool the emulation cannot see, so it is only one
 * candidate: for the combined GPFIFO+USERD allocations the control block sits
 * 0x2000 bytes into the same 0x3000 chunk as the ring (observed layout).
 * Whichever candidate reads a coherent get/put pair wins and is cached. An
 * idle candidate (0/0) is not accepted until it shows activity, so a zeroed
 * page is never mistaken for the control block.
 *
 * H2 (FORENSICS-v2): every ring-derived and registered candidate is tried in
 * BOTH apertures. The registered `userd_as` can be mis-classified - v2's GR
 * channel read its USERD through FB and got 0/0 (`probe rc=-11`, -EAGAIN)
 * while the same boot pins the GR pushbuffer in guest sysmem - and the old
 * FB-only candidate list then had no way to reach the real block. The first
 * aperture stays the channel's own; a wrong second aperture only costs a
 * failed probe (the values must still read as a coherent put/get pair).
 */
static int svc_chan_userd(struct nv_vgpu_device *vgpu, struct svc_channel *ch,
			  u64 ring_pa, int ring_ap, u32 *put, u32 *get, int rrc)
{
	u64 cand[8];
	u32 as[8], nc = 0, i;
	int ring_alt = ring_ap == SVC_APERTURE_FB ? SVC_APERTURE_SYS
						  : SVC_APERTURE_FB;

	/*
	 * ISSUE-0002 (r40): prefer the layout-derived CE USERD and accept it
	 * while it is still idle. In a second session the registered userdMem
	 * offset (pool-relative, see below) aliases a DIFFERENT rank's real
	 * USERD whose stale put/get from the previous session won the
	 * coherent-pair probe while this channel's true block was still 0/0:
	 * c2 rank0 read rank3's stale 1/1 at FB 0xf0000 and the pump never
	 * followed rank0's own GP_PUT. The true CE USERD sits at
	 * ring + 0x10000 in the ring's aperture - confirmed by the guest
	 * CPU mapping of gpFifoGpuVa (GPU VA gpfifo+0x20000 maps to BAR
	 * offset ring+0x10000) and by every CE rank that resolved correctly.
	 * An idle (0/0) read is accepted here because the guest writes the
	 * block on the channel's first push; only unreadable or incoherent
	 * candidates fall through to the old list.
	 *
	 * The ring itself must validate first (entry0 = a CE push VA + len,
	 * same gate as svc_ring_autopin): r41 showed svc_lookup can answer a
	 * fresh gpfifo VA with an unrelated FB offset (rank4 -> 0x90000), and
	 * an idle acceptance on that bogus base cemented the wrong USERD.
	 */
	if (ring_pa && ch->engine_type != 0) {
		u8 e[SVC_GPFIFO_ENTRY_SIZE];
		u32 e0 = 0, e1 = 0, len = 0, p = 0, g = 0;
		u64 va = 0;
		bool ring_ok = false;
		int irc = -1, rc = -1;

		if (!svc_read_ap(vgpu, ring_pa, ring_ap, e, sizeof(e))) {
			irc = 0;
			memcpy(&e0, e, 4);
			memcpy(&e1, e + 4, 4);
			va = ((u64)(e1 & 0xff) << 32) |
			     (u64)(e0 & 0xfffffffc);
			len = ((e1 >> 10) & 0x1fffff) << 2;
			ring_ok = !(va & 0xfffff) &&
				  va >= 0x120000000ULL && va < 0x121000000ULL &&
				  len >= 4 && len <= 0x10000;
		}
		/*
		 * ISSUE-0002 (r47): read only the PUT word for the CE layout
		 * block. The GET word is GPU-owned and its initial content is
		 * not coherent - session 2 rank0 read PUT=1 / GET=136 (a
		 * leftover from the previous session) and requiring g <= p
		 * rejected the LIVE layout block forever (r44 strict never
		 * accepted it; r42/r46 fell back to the stale registered
		 * candidate instead). The pump tracks its own position in
		 * ch->last_get and rewrites GP_GET as it consumes entries, so
		 * the initial GET value is irrelevant.
		 */
		if (ring_ok) {
			if (!svc_read_ap(vgpu,
					 ring_pa + 0x10000 + SVC_USERD_GP_PUT,
					 ring_ap, &p, sizeof(p))) {
				(void)svc_read_ap(vgpu,
						  ring_pa + 0x10000 +
						  SVC_USERD_GP_GET,
						  ring_ap, &g, sizeof(g));
				rc = p <= ch->gpfifo_entries ? 0 : -EINVAL;
			} else {
				rc = -ENOENT;
			}
		}
		/*
		 * ISSUE-0002 (r46 diag): name the exact failing check on the
		 * CE discovery decision. Three lines per rank, 36 per session.
		 */
		if (gsp_sema_dbg && ch->ce_index < 32 &&
		    svc_userd_dbg_ch[ch->ce_index] < 3 && svc_userd_dbg < 36) {
			svc_userd_dbg_ch[ch->ce_index]++;
			svc_userd_dbg++;
			pr_info("sema-userd: h=0x%x rank=%u rrc=%d rpa=0x%llx rap=%d irc=%d e0=0x%x e1=0x%x va=0x%llx len=%u ring_ok=%d prc=%d p=%u g=%u lat=0\n",
				ch->h_object, ch->ce_index, rrc, ring_pa,
				ring_ap, irc, e0, e1, va, len, ring_ok ? 1 : 0,
				rc, p, g);
		}
		if (ring_ok && (rc == 0 || rc == -EAGAIN)) {
			ch->userd_pa = ring_pa + 0x10000;
			ch->userd_as = ring_ap;
			ch->userd_ok = true;
			/*
			 * ISSUE-0002 (r55): a PUT >= 2 at discovery is NOT
			 * necessarily the previous session's residual state.
			 * UVM publishes the put once per submitted push
			 * (host_hal->write_gpu_put stores
			 * (cpu_put + 1) % entries), and a client that streams
			 * pushes while the service is still discovering the
			 * channel leaves a LIVE put far above 1 (r56: a healthy
			 * session's CE puts reached 66/134 within seconds; r54's
			 * third-session rank2 discovery read p=67, g=67). The
			 * r48 seeding (last_get = p) then skipped those LIVE
			 * entries and the client's first push (entry 0) was
			 * never decoded - the channel_pool_add stall. Always
			 * start at slot 0; a genuinely stale block is still
			 * handled: the fresh channel's first publish drops the
			 * put below the stale put_prev and the pump's drop
			 * resync rewinds last_get to slot 0.
			 */
			ch->userd_wait_fresh = p >= 1;
			ch->last_get = 0;
			*put = p;
			*get = g;
			if (ch->ce_index < 32)
				svc_userd_sweep_at[ch->ce_index] = 0;
			return 0;
		}
	} else if (ch->engine_type != 0) {
		/* No ring translation this pass: log once per bounded budget. */
		if (gsp_sema_dbg && ch->ce_index < 32 &&
		    svc_userd_dbg_ch[ch->ce_index] < 3 && svc_userd_dbg < 36) {
			svc_userd_dbg_ch[ch->ce_index]++;
			svc_userd_dbg++;
			pr_info("sema-userd: h=0x%x rank=%u rrc=%d rpa=0x%llx rap=%d irc=-2 norrng\n",
				ch->h_object, ch->ce_index, rrc, ring_pa,
				ring_ap);
		}
	}

	/*
	 * ISSUE-0002 (r47): for CE channels the ring-derived layout block is
	 * authoritative. Never fall back to the registered pool-relative
	 * offset or the neighbour candidates: r46 proved that when the layout
	 * probe reads a transient incoherent pair at discovery (session 2
	 * rank0: -EINVAL while the guest was (re)initialising the block) the
	 * old list immediately latched the stale registered block (0xf0000 =
	 * the previous session's rank3 USERD) whose frozen 1/1 then hid every
	 * later GP_PUT. Retry on the next pass instead; arm the deferred
	 * sweep so the live block can be located if it never turns coherent
	 * at the layout offset.
	 */
	if (ch->engine_type != 0) {
		svc_userd_sweep_sched(ch);
		return -ENOENT;
	}

	if (ring_pa) {
		cand[nc] = ring_pa + 0x2000; as[nc++] = ring_ap;
		cand[nc] = ring_pa + 0x2000; as[nc++] = ring_alt;
		cand[nc] = ring_pa + 0x1000; as[nc++] = ring_ap;
		cand[nc] = ring_pa + 0x1000; as[nc++] = ring_alt;
		/*
		 * UVM's CE channel allocations place the USERD one 0x10000
		 * block after the ring (observed for all eight CE channels:
		 * ring at FB 0x80000 + 0x20000*i, USERD at ring + 0x10000).
		 * The allocation parameters' userdMem base is relative to a
		 * client pool and does not describe this layout.
		 */
		if (ch->engine_type != 0) {
			cand[nc] = ring_pa + 0x10000;
			as[nc++] = ring_ap;
			cand[nc] = ring_pa + 0x10000;
			as[nc++] = ring_alt;
		}
	}
	if (ch->userd_pa) {
		cand[nc] = ch->userd_pa; as[nc++] = ch->userd_as;
		cand[nc] = ch->userd_pa;
		as[nc++] = ch->userd_as == SVC_APERTURE_FB
				   ? SVC_APERTURE_SYS : SVC_APERTURE_FB;
	}

	for (i = 0; i < nc; i++) {
		if (!cand[i])
			continue;
		if (!svc_userd_probe(vgpu, cand[i], as[i], ch->gpfifo_entries,
				     put, get)) {
			/* ISSUE-0002 r46: name a fallback latch (CE wrong block). */
			if (gsp_sema_dbg && ch->engine_type &&
			    ch->ce_index < 32 &&
			    svc_userd_dbg_ch[ch->ce_index] < 3 &&
			    svc_userd_dbg < 36) {
				svc_userd_dbg_ch[ch->ce_index]++;
				svc_userd_dbg++;
				pr_info("sema-userd: h=0x%x rank=%u fallback cand=0x%llx as=%u i=%u/%u put=%u get=%u\n",
					ch->h_object, ch->ce_index, cand[i],
					as[i], i, nc, *put, *get);
			}
			ch->userd_pa = cand[i];
			ch->userd_as = as[i];
			ch->userd_ok = true;
			return 0;
		}
	}

	/*
	 * r496b: no candidate matched. For a GR channel whose ring is known
	 * (translated and pinned - the sysmem content scan or the VRAM
	 * conventions), the USERD may still be elsewhere: the X/GL driver
	 * allocates its USERD in VRAM and the CPU RM maps it through a BAR1
	 * window, so the driver's GP_PUT write lands at a BAR1 offset that is
	 * neither the registered memdesc base nor ring-derived. Scan the
	 * emulated VRAM for the USERD shape and validate each hit against the
	 * ring: the put it claims must correspond to entries whose pushbuffer
	 * VAs all sit in the ring's allocation window. A foreign channel's
	 * USERD cannot pass that test. One scan per channel (the result
	 * persists through the pump's write-back), logged on latch.
	 */
	if (!ch->engine_type && ch->userd_scans < 8 && ring_pa) {
		u64 off, lim;
		u8 *base = vgpu->bars[1].vaddr;
		u64 best = 0, best_dist = ~0ULL;
		u32 best_put = 0, best_get = 0;
		bool best_pending = false;

		ch->userd_scans++;
		lim = min_t(u64, svc_fb_shadow_size(vgpu), 0x20000000ULL);
		if (base && lim) {
			for (off = 0; off + 0xa0 <= lim; off += 0x200) {
				u32 hp, hg;
				bool ok = true;
				u32 k;
				u64 dist;
				bool pending;

				memcpy(&hp, base + off + SVC_USERD_GP_PUT, 4);
				memcpy(&hg, base + off + SVC_USERD_GP_GET, 4);
				if (!hp || hp > ch->gpfifo_entries || hg > hp)
					continue;
				/* Validate: every claimed entry decodes to a
				 * pushbuffer VA in the ring's window. */
				for (k = 0; k < hp && k < 64; k++) {
					u8 e[8];
					u64 eva;
					u32 elen, a0, a1;

					if (svc_read_va(vgpu,
							ch->gpfifo_va +
							(u64)k * 8,
							e, sizeof(e))) {
						ok = false;
						break;
					}
					memcpy(&a0, e, 4);
					memcpy(&a1, e + 4, 4);
					eva = ((u64)(a1 & 0xff) << 32) |
					      (u64)(a0 & 0xfffffffc);
					elen = ((a1 >> 10) & 0x1fffff) << 2;
					/*
					 * Every entry the put claims must name a
					 * VA in the ring's allocation window -
					 * pushbuffers below the ring, the
					 * progress tracker above it.
					 */
					if (!eva ||
					    eva + SVC_GR_RAM_WIN / 2 <
						ch->gpfifo_va ||
					    eva >= ch->gpfifo_va +
						SVC_GR_RAM_WIN / 2 ||
					    elen < 4 || elen > 0x100000) {
						ok = false;
						break;
					}
				}
				if (!ok)
					continue;
				/*
				 * Several blocks can validate: a previous
				 * session leaves its old USERD holding the same
				 * put/entry values while the new channel's block
				 * sits elsewhere (observed r504: the re-
				 * registered channel re-scanned, adopted the
				 * stale block, and its DMA test timed out).
				 * Prefer a block with work PENDING (get < put);
				 * among equals prefer the one nearest the
				 * registered memdesc offset (the driver's own
				 * hint). The pump's GP_GET write-back goes to
				 * the adopted block, so a stale adoption strands
				 * the client's poll.
				 */
				dist = off > ch->userd_pa ? off - ch->userd_pa
							  : ch->userd_pa - off;
				pending = hg < hp;
				if (best &&
				    (best_pending > pending ||
				     (best_pending == pending && dist >= best_dist)))
					continue;
				best = off;
				best_dist = dist;
				best_put = hp;
				best_get = hg;
				best_pending = pending;
			}
			if (best) {
				ch->userd_pa = best;
				ch->userd_as = SVC_APERTURE_FB;
				ch->userd_ok = true;
				*put = best_put;
				*get = best_get;
				pr_info("sema-chan: GR USERD h=0x%x rank=%u found by VRAM shape scan at fb 0x%llx (put=%u get=%u%s, ring-validated)\n",
					ch->h_object, ch->gr_index, best,
					best_put, best_get,
					best_pending ? "" : ", idle");
				return 0;
			}
		}
	}
	return -ENOENT;
}

/*
 * Complete a channel's work-submission notification the way the GPU does.
 *
 * The driver marks the channel's WORK_SUBMIT_TOKEN notification slot
 * in-progress (status 0xffff, info32 = work-submit token) and then polls the
 * notification memory for it to come back cleared - the GPU clearing it is
 * the acknowledgement that the submission was picked up. The emulated GPU
 * never did that, so libcuda's context setup spun forever. Write the cleared
 * notification when the slot is busy.
 *
 * NvNotification layout (16 bytes): timestamp[2], info32, info16, status.
 */
#define SVC_NOTIFY_SIZE		16
#define SVC_NOTIFY_STATUS_OFF	14
#define SVC_NOTIFY_INFO32_OFF	8
#define SVC_NOTIFY_INFO16_OFF	12
#define SVC_NOTIFY_TOKEN_SLOT	1	/* NV_CHANNELGPFIFO_NOTIFICATION_TYPE_WORK_SUBMIT_TOKEN */
/* P6c C3: the status the RC notifier carries for a channel error. */
#define SVC_NOTIFY_ERROR_STATUS	0xffffu
/* Hard cap on how long a delivered fault notifier is protected from the
 * pump's completion clear before the normal path resumes. */
#define SVC_NOTIFIER_ERR_HOLD	(2 * HZ)

static void svc_notify_complete(struct nv_vgpu_device *vgpu,
				struct svc_channel *ch)
{
	u8 zero[SVC_NOTIFY_SIZE + SVC_NOTIFY_SIZE] = {0};
	u64 base = ch->notifier_pa;
	u32 status = 0, info32 = 0;
	int slot, busy = 0;

	if (!ch->notifier_pa)
		return;

	/*
	 * P6c C3: while a delivered fault notifier is latched the pump must
	 * not clear the error slot. The latch clears when the guest ack reads
	 * back clear (status==0 && info32==0), when its hard expiry passes, or
	 * when the pump sees the GPFIFO put advance (checked at the read).
	 */
	if (ch->notifier_err) {
		if (time_after(jiffies, ch->notifier_err_until)) {
			ch->notifier_err = false;
		} else {
			status = 0;
			info32 = 0;
			if (svc_read_ap(vgpu, base + SVC_NOTIFY_STATUS_OFF,
					ch->notifier_as, &status, 2) ||
			    svc_read_ap(vgpu, base + SVC_NOTIFY_INFO32_OFF,
					ch->notifier_as, &info32, 4) ||
			    status || info32)
				return;
			ch->notifier_err = false;
		}
	}

	/* Both the error slot (0) and the work-submit-token slot (1) must read
	 * as completed; the client polls one of them per submission. */
	for (slot = 0; slot <= SVC_NOTIFY_TOKEN_SLOT && !busy; slot++) {
		u64 pa = base + slot * SVC_NOTIFY_SIZE;

		status = 0;
		info32 = 0;
		if (svc_read_ap(vgpu, pa + SVC_NOTIFY_STATUS_OFF,
				ch->notifier_as, &status, 2) ||
		    svc_read_ap(vgpu, pa + SVC_NOTIFY_INFO32_OFF,
				ch->notifier_as, &info32, 4))
			continue;
		if (status || info32)
			busy = 1;
	}
	if (!busy)
		return;

	/*
	 * Clear both slots: they are adjacent, and whichever one the client is
	 * polling must read as completed for a healthy channel.
	 */
	if (!svc_write_ap(vgpu, base, ch->notifier_as, zero, sizeof(zero))) {
		ch->notified++;
		if (gsp_sema_dbg &&
			    (ch->notified <= 4 || (ch->notified % 10000) == 0))
			pr_info("sema-chan: notifier cleared h=0x%x info32=0x%x status=0x%x (n=%llu)\n",
				ch->h_object, info32, status, ch->notified);

		/*
		 * The GPU consumed the submission: post the channel's event so
		 * the client's CPU-side RM signals the OS event the submitting
		 * thread waits on (a real GPU would raise an interrupt here).
		 */
		gsp_rm_post_channel_event(vgpu, ch->h_object);

		/* Keep the completion visible to clients that start waiting
		 * after the event fired. */
		svc.post_hint_until = jiffies + msecs_to_jiffies(SVC_POST_HINT_MS);
	}
}

/*
 * Run the work the guest has submitted on each registered channel.
 *
 * A submission is visible as GPPut moving ahead of our own read position in
 * the channel's USERD. For every new GPFIFO entry we fetch the pushbuffer it
 * points at, decode its method stream and perform the pushed work (PTE
 * memsets, copies, semaphore releases) - this is what makes the guest's UVM
 * progress waits complete. The GPU's own GPGet is updated as we go.
 */

/*
 * The guest's UVM allocates each CE channel's ring and USERD in one
 * contiguous video-memory block, in channel creation order, and the emulation
 * sees the ring only as a GPU VA. The block's layout is a function of the
 * channel's rank (ring at 0x80000 + 0x20000 * rank, USERD at ring + 0x10000;
 * observed for every CE channel across boots). The derived offset is verified
 * against the ring's first GPFIFO entry, so a layout change costs a failed
 * pin, not a wrong one.
 */
#define SVC_CE_RING_FB_BASE	0x80000ULL
#define SVC_CE_RING_FB_STRIDE	0x20000ULL

static unsigned long svc_ring_done;	/* CE ranks whose ring is pinned */
static bool svc_fbs_scan_done;		/* one-shot FB entry scan diagnostic */
static u64 svc_gr_ring_base;		/* FB offset where GR chunks start */

/* Read and decode the channel's first GPFIFO entry (its first push). */
static int svc_chan_entry0(struct nv_vgpu_device *vgpu, struct svc_channel *ch,
			   u64 *va, u32 *len)
{
	u8 e[SVC_GPFIFO_ENTRY_SIZE];
	u32 e0, e1;

	if (svc_read_va(vgpu, ch->gpfifo_va, e, sizeof(e)))
		return -ENOENT;
	memcpy(&e0, e, 4);
	memcpy(&e1, e + 4, 4);
	*va = ((u64)(e1 & 0xff) << 32) | (u64)(e0 & 0xfffffffc);
	*len = ((e1 >> 10) & 0x1fffff) << 2;
	return 0;
}

/*
 * GR (compute) channel rings live in the same video-memory allocation as the
 * CE rings, immediately after them: the CE region is 0x80000 + 0x20000 * (CE
 * channel count) and each GR channel then occupies a 0x3000 chunk in
 * registration order - the ring (0x2000, 1024 entries) followed by the USERD
 * at +0x2000. The chunk is only accepted when entry 0 decodes to a 1 MB
 * aligned push in the client VA window *and* the USERD reads a coherent
 * put/get pair, so a layout change costs a failed pin, not a wrong one.
 */
#define SVC_GR_RING_STRIDE	0x3000ULL
#define SVC_GR_USERD_OFF	0x2000ULL
bool gsp_sema_gr_rings = true;

/*
 * Validate a candidate translation for a GR ring: the first GPFIFO entry
 * must decode to a 1 MB aligned push in the client VA window with a sane
 * length, and the USERD at +SVC_GR_USERD_OFF must be readable through the
 * same translation. Returns false (candidate rejected) on any unreadable
 * or implausible content, so a wrong translation costs a failed probe, not
 * a wrong pin. `put`/`get` are set to zero for a readable idle pair.
 */
static bool svc_gr_ring_candidate(struct nv_vgpu_device *vgpu,
				  const struct svc_channel *ch, u64 cand_pa,
				  int cand_ap, u64 *va, u32 *len, u32 *put,
				  u32 *get)
{
	u8 e[SVC_GPFIFO_ENTRY_SIZE];
	u32 e0, e1;
	int prc;

	if (svc_read_ap(vgpu, cand_pa, cand_ap, e, sizeof(e)))
		return false;
	memcpy(&e0, e, 4);
	memcpy(&e1, e + 4, 4);
	*va = ((u64)(e1 & 0xff) << 32) | (u64)(e0 & 0xfffffffc);
	*len = ((e1 >> 10) & 0x1fffff) << 2;
	if ((*va & 0xfffff) || *va < SEMA_VA_LO || *va >= SEMA_VA_HI ||
	    *len < 4 || *len > 0x10000)
		return false;
	/*
	 * Gate: the USERD must be readable. rc==0 is an active get/put
	 * pair; rc==-EAGAIN is a readable idle (0/0) block, accepted so a
	 * freshly created channel is not rejected. -EINVAL (implausible
	 * values) and -ENOENT (unreadable) reject the candidate.
	 */
	*put = 0;
	*get = 0;
	prc = svc_userd_probe(vgpu, cand_pa + SVC_GR_USERD_OFF, cand_ap,
			      ch->gpfifo_entries, put, get);
	return prc == 0 || prc == -EAGAIN;
}

/*
 * H1 last resort - kernel-native content discovery of the GR ring/USERD.
 *
 * FORENSICS-v2 H1: the guest authors its eight GR context-init pushes
 * (release records `[200426c0][00000002][0400ffXX][00000001]`, verified
 * byte-for-byte in guest RAM; m104 geometry) but the host resolves neither
 * the ring VA (0x200200000 + 0x3000*rank) nor its USERD, so
 * svc_pump_channels never reads a GR GPFIFO entry: ring_auto=6 (CE only),
 * pub_calls=0, gr_rel=0, work_gr req=0, and the client spins at DEVICE.
 *
 * The deterministic sources are tried first (per channel: the USERD-derived
 * candidates in both apertures, the FB convention, an existing pin, and
 * svc_lookup_trusted - the driver-published VAS walk that resolved the CE
 * pool page `src=trusted` in v2, 11-hostdmesg-v2-r1.log:2313). This pass is
 * the bounded last resort when none of them knows the ring VA: locate the
 * ring page and the release-bearing push page by exact content in guest RAM.
 *
 * Content truth (m104 `17-host-m104-r1.txt:169`, handoff ~2576-2597):
 *   - rank r (0..7) owns counter slot VA 0x20400fff0 - 0x10*r, and its
 *     ctx-init push carries `[200426c0][00000002][0400ffXX][00000001]`
 *     with the group at push offset len-20, the push page-aligned at VA
 *     0x200400000 + 0x400000*r (ranks 0..7 observed; the PA backing
 *     differs per boot);
 *   - the ring chunk is VA 0x200200000 + 0x3000*r (the registered
 *     gpfifo_va), entry0 at page offset 0 pointing at that push VA with
 *     the same length; the USERD follows at +0x2000.
 *
 * Each pass scans the emulated VRAM mapping (vgpu->bars[1].vaddr) FIRST for
 * ring-entry candidates - direct host reads, milliseconds - then pairs them
 * with RAM push candidates from this or a previous pass; only if a needed
 * push is still missing does the pass walk guest RAM (64 KB chunks,
 * descending so the high-RAM work allocations are reached immediately, with
 * an early exit once every ring-carrying rank has a push). FORENSICS-grv1
 * proved the GR ring lives in the vidmem aperture on this guest (the 4 GiB
 * guest-RAM scan found all eight pushes but no page-aligned ring entry0;
 * svc_read() cannot address FB), and m104's green ring was FB
 * `0x140000 + R*0x3000`. A (ring, push) pair is accepted only when the whole
 * gate passes: entry0 bytes exact (push VA + length), the push page parses
 * start to end as a method stream, the release group sits exactly at len-20
 * with this rank's slot and payload 1, and the USERD reads back a plausible
 * get/put pair (or a readable idle 0/0) through the ring's own aperture.
 * Only then are the ring VA and the push VA page pinned (the ring in its
 * aperture as found, the push in SYS); a wrong or stale candidate pins
 * nothing. Bounded: one pass per 2 s while a registered rank 0..7 has no
 * translation, SVC_GR_CONTENT_PASS_MAX passes per epoch with a
 * SVC_GR_CONTENT_COOLDOWN rest after a full epoch, and an epoch starts
 * immediately on a channel-registration batch. Taking the cap therefore
 * never retires discovery while the guest is still trying (FORENSICS-grv3
 * sections 4-5A); it stops - with one log line - only when every registered
 * GR channel has a ring.
 */
#define SVC_GR_CONTENT_RANKS	8
#define SVC_GR_PUSH_VA_BASE	0x200400000ULL
#define SVC_GR_PUSH_VA_STRIDE	0x400000ULL
#define SVC_GR_RING_VA_BASE	0x200200000ULL
#define SVC_GR_SLOT_LO_BASE	0x0400fff0ULL
#define SVC_GR_SLOT_LO_STRIDE	0x10ULL
#define SVC_GR_REL_HDR		0x200426c0ULL
#define SVC_GR_REL_HI		2ULL
#define SVC_GR_CONTENT_CANDS	4
#define SVC_GR_CONTENT_PASS_MAX	60
/*
 * Upper bound of the emulated-VRAM scan per pass. Matches the existing
 * gsp_sema_dbg-gated one-shot fbs scan, and covers every observed ring
 * allocation (m104: FB 0x140000 + rank*0x3000). A ring beyond this bound
 * is simply not content-discoverable and waits for a structural source.
 */
#define SVC_GR_CONTENT_FB_LIMIT	0x20000000ULL
/*
 * Rest after a full discovery epoch (FORENSICS-grv3 sections 4-5A): the pass
 * cap must bound the scanning rate, not retire discovery. When the epoch is
 * full the pass count resets and discovery rests this long before starting a
 * fresh epoch, for as long as a registered GR channel still lacks a ring.
 */
#define SVC_GR_CONTENT_COOLDOWN	(30 * HZ)

struct svc_gr_content_cand {
	u64	pa_page;
	u32	len;
	u8	ap;	/* SVC_APERTURE_* the candidate page lives in */
};

static struct svc_gr_content_cand
	svc_gr_content_ring[SVC_GR_CONTENT_RANKS][SVC_GR_CONTENT_CANDS];
static struct svc_gr_content_cand
	svc_gr_content_push[SVC_GR_CONTENT_RANKS][SVC_GR_CONTENT_CANDS];
static u8 svc_gr_content_nring[SVC_GR_CONTENT_RANKS];
static u8 svc_gr_content_npush[SVC_GR_CONTENT_RANKS];
static unsigned long svc_gr_content_last;
static unsigned long svc_gr_content_cooldown;
static u32 svc_gr_content_passes;
static bool svc_gr_content_active;	/* a pass ran while rings were missing */

/*
 * A ring page's bytes after entry0 are either zero (a fresh ring with
 * put==1) or further plausible GPFIFO entries; a pageful of unrelated data
 * rejects the candidate.
 */
static bool svc_gr_ring_tail_ok(const u8 *p, u32 n)
{
	u32 i;

	for (i = 0; i + 8 <= n; i += 8) {
		u32 e0, e1;
		u64 va;
		u32 len;

		memcpy(&e0, p + i, 4);
		memcpy(&e1, p + i + 4, 4);
		if (!e0 && !e1)
			continue;
		va = ((u64)(e1 & 0xff) << 32) | (e0 & 0xfffffffc);
		len = ((e1 >> 10) & 0x1fffff) << 2;
		if ((va & 0xfffff) || va < SEMA_VA_LO || va >= SEMA_VA_HI ||
		    len < 4 || len > 0x10000)
			return false;
	}
	return true;
}

static void svc_gr_content_record(struct svc_gr_content_cand *tab, u8 *n,
				  u64 pa_page, u32 len, u8 ap)
{
	u32 i;

	for (i = 0; i < *n; i++)
		if (tab[i].pa_page == pa_page && tab[i].len == len)
			return;
	if (*n >= SVC_GR_CONTENT_CANDS)
		return;
	tab[*n].pa_page = pa_page;
	tab[*n].len = len;
	tab[*n].ap = ap;
	(*n)++;
}

/*
 * Validate one (ring, push) pair from content and install both pins.
 * The ring page is read through `ring_ap` (SYS for a guest-RAM ring, FB for
 * one in the emulated vidmem aperture - grv1 proved the ring can live only
 * in FB while the pushes stay in RAM, FORENSICS-grv1 section 1); the push
 * page and its release group are always guest RAM (SYS). The ring's entry0
 * must be the exact (push VA, len) pair, the push must parse as a complete
 * method stream, the release group must sit exactly at len-20 with this
 * rank's slot and payload 1, and the USERD at ring+0x2000 must be readable
 * through the same aperture as the ring (this supersedes the registered
 * userdMem base, which is pool-relative and reads zeros - FORENSICS-grv1
 * section 3). Returns true when the pins were installed.
 */
static bool svc_gr_content_pin(struct nv_vgpu_device *vgpu, u32 rank,
			       u64 ring_va, u32 entries, u64 ring_pa,
			       int ring_ap, u64 push_pa, u32 len)
{
	u64 push_va = SVC_GR_PUSH_VA_BASE + SVC_GR_PUSH_VA_STRIDE * rank;
	u32 slot_lo = (u32)(SVC_GR_SLOT_LO_BASE -
			    SVC_GR_SLOT_LO_STRIDE * rank);
	u8 e[SVC_GPFIFO_ENTRY_SIZE], tail[20];
	u8 *full;
	u32 e0, e1, put = 0, get = 0, hdr, hi, lo, pay;
	u64 va;
	int prc;

	if (len < 24 || svc_read_ap(vgpu, ring_pa, ring_ap, e, sizeof(e)))
		return false;
	memcpy(&e0, e, 4);
	memcpy(&e1, e + 4, 4);
	va = ((u64)(e1 & 0xff) << 32) | (u64)(e0 & 0xfffffffc);
	if (va != push_va || (((e1 >> 10) & 0x1fffff) << 2) != len)
		return false;
	full = kmalloc(len, GFP_KERNEL);
	if (!full)
		return false;
	if (svc_read(vgpu, push_pa, full, len) ||
	    !svc_stream_parse(full, len)) {
		kfree(full);
		return false;
	}
	kfree(full);
	if (svc_read(vgpu, push_pa + len - 20, tail, sizeof(tail)))
		return false;
	memcpy(&hdr, tail + 0, 4);
	memcpy(&hi, tail + 4, 4);
	memcpy(&lo, tail + 8, 4);
	memcpy(&pay, tail + 12, 4);
	if (hdr != SVC_GR_REL_HDR || hi != SVC_GR_REL_HI ||
	    lo != slot_lo || pay != 1)
		return false;
	prc = svc_userd_probe(vgpu, ring_pa + SVC_GR_USERD_OFF, ring_ap,
			      entries, &put, &get);
	if (prc && prc != -EAGAIN)
		return false;
	svc_pin_store(ring_va, ring_pa, ring_ap);
	svc_lat_store(ring_va, ring_pa, ring_ap);
	/* The hot-page bitmap indexes guest PAs; an FB offset is not one. */
	if (ring_ap == SVC_APERTURE_SYS)
		svc_mark_hot(ring_pa);
	svc_pin_store(push_va, push_pa, SVC_APERTURE_SYS);
	svc_lat_store(push_va, push_pa, SVC_APERTURE_SYS);
	svc_mark_hot(push_pa);
	/* m177c: a content-verified UVM-space pair - feed the ring-space
	 * directory discovery (counter pages resolve through it). */
	svc_pd_ring_note(push_va, push_pa);
	if (ring_ap == SVC_APERTURE_FB)
		pr_info("sema-chan: content-discovered GR ring rank=%u va=0x%llx -> fb 0x%llx (entry0 va=0x%llx len=%u; push pa=0x%llx; userd rc=%d put=%u get=%u)\n",
			rank, ring_va, ring_pa, push_va, len, push_pa, prc,
			put, get);
	else
		pr_info("sema-chan: content-discovered GR ring rank=%u va=0x%llx -> pa=0x%llx ap=1 (entry0 va=0x%llx len=%u; push pa=0x%llx; userd rc=%d put=%u get=%u)\n",
			rank, ring_va, ring_pa, push_va, len, push_pa, prc,
			put, get);
	return true;
}

/*
 * True when every rank that has a ring candidate also has a push candidate
 * (all inputs of the pairing loop are present) and at least one such rank
 * exists. The ring table is rebuilt every pass while the push table is kept
 * across passes (FORENSICS-grv3 section 5A), so after the first pass this is
 * the fast-path condition that lets a newly appeared FB ring pair without
 * re-paying the 6 GiB RAM walk.
 */
static bool svc_gr_content_pushes_ready(const u64 *gva)
{
	bool any = false;
	u32 r;

	for (r = 0; r < SVC_GR_CONTENT_RANKS; r++) {
		if (!gva[r] || !svc_gr_content_nring[r])
			continue;
		any = true;
		if (!svc_gr_content_npush[r])
			return false;
	}
	return any;
}

/*
 * Pair every recorded ring candidate with a recorded push candidate by
 * length and run the full content gate (svc_gr_content_pin). Returns the
 * number of pins installed by this call. Candidates that fail the gate pin
 * nothing, so a wrong or stale pair costs a rejected validation, no write.
 */
static u32 svc_gr_content_pair(struct nv_vgpu_device *vgpu, const u64 *gva,
			       const u32 *ent)
{
	u32 pinned = 0;
	u32 i, a, b;

	for (i = 0; i < SVC_GR_CONTENT_RANKS; i++) {
		u32 nr = svc_gr_content_nring[i];
		u32 np = svc_gr_content_npush[i];

		if (!gva[i] || !nr || !np)
			continue;
		for (a = 0; a < nr; a++) {
			for (b = 0; b < np; b++) {
				if (svc_gr_content_ring[i][a].len !=
				    svc_gr_content_push[i][b].len)
					continue;
				if (!svc_gr_content_pin(
					    vgpu, i, gva[i], ent[i],
					    svc_gr_content_ring[i][a].pa_page,
					    svc_gr_content_ring[i][a].ap,
					    svc_gr_content_push[i][b].pa_page,
					    svc_gr_content_ring[i][a].len))
					continue;
				pinned++;
				break;
			}
			if (b < np)
				break;
		}
	}
	return pinned;
}

static void svc_gr_content_discover(struct nv_vgpu_device *vgpu)
{
	u64 gva[SVC_GR_CONTENT_RANKS] = { 0 };
	u32 ent[SVC_GR_CONTENT_RANKS] = { 0 };
	unsigned long flags;
	u8 *buf;
	bool need = false;
	u64 gpa;
	u32 i, o;

	if (!gsp_sema_gr_rings)
		return;

	/*
	 * Consume a registration re-arm: a (re)created channel batch is new
	 * evidence, so start a fresh epoch instead of staying capped. The
	 * flag is a plain cross-thread hint; a registration arriving during
	 * this pass re-arms the next one.
	 */
	if (READ_ONCE(svc_gr_content_rearm)) {
		WRITE_ONCE(svc_gr_content_rearm, false);
		svc_gr_content_passes = 0;
		svc_gr_content_cooldown = 0;
	}

	spin_lock_irqsave(&svc.chan_lock, flags);
	for (i = 0; i < SVC_MAX_CHANNELS; i++) {
		struct svc_channel *c = &svc.chan[i];
		u64 ppa = 0;
		int pap = 0;
		u32 r = c->gr_index;

		if (!c->valid || c->vgpu != vgpu || c->engine_type ||
		    r >= SVC_GR_CONTENT_RANKS)
			continue;
		if (test_bit(r, &svc_gr_ring_done))
			continue;
		if (c->gpfifo_va !=
		    SVC_GR_RING_VA_BASE + SVC_GR_RING_STRIDE * r)
			continue;	/* layout changed: stay on the safe paths */
		gva[r] = c->gpfifo_va;
		ent[r] = c->gpfifo_entries;
		if (!svc_pin_lookup_any(c->gpfifo_va, &ppa, &pap))
			continue;	/* translated: the autopin will latch it */
		need = true;
	}
	spin_unlock_irqrestore(&svc.chan_lock, flags);
	if (!need) {
		/*
		 * Every registered GR channel has a ring: stop scanning and
		 * say so once (FORENSICS-grv3 section 5A "stop, log once"),
		 * so a healthy boot stays quiet after the first scan burst.
		 * The flag only suppresses spam, never a future need: new
		 * channels set it active again on the next pass.
		 */
		if (svc_gr_content_active) {
			svc_gr_content_active = false;
			pr_info("sema-chan: GR content discovery idle: every registered GR channel has a ring\n");
		}
		return;
	}

	/*
	 * Bounded cadence (FORENSICS-grv3 sections 4-5A): a full epoch is
	 * SVC_GR_CONTENT_PASS_MAX passes at one pass per 2 s. Taking the cap
	 * used to retire discovery for the rest of the boot - grv3 capped at
	 * ~4189 and never scanned again while the guest lived ~8 more
	 * minutes, so any late ring submission was invisible. Reset the pass
	 * count and rest SVC_GR_CONTENT_COOLDOWN, then start a fresh epoch
	 * while rings are still missing; registration re-arms immediately
	 * (above).
	 */
	if (svc_gr_content_passes >= SVC_GR_CONTENT_PASS_MAX) {
		svc_gr_content_passes = 0;
		svc_gr_content_cooldown = jiffies + SVC_GR_CONTENT_COOLDOWN;
		pr_info_ratelimited("sema-chan: GR content discovery epoch full (%u passes); cooling down %lus, then re-arming while rings are missing\n",
				    (unsigned)SVC_GR_CONTENT_PASS_MAX,
				    (unsigned long)(SVC_GR_CONTENT_COOLDOWN / HZ));
		return;
	}
	if (time_before(jiffies, svc_gr_content_cooldown))
		return;
	if (time_before(jiffies, svc_gr_content_last + 2 * HZ))
		return;
	svc_gr_content_last = jiffies;
	svc_gr_content_passes++;
	svc_gr_content_active = true;

	/*
	 * Ring candidates are rebuilt every pass (ring content can move);
	 * push candidates are kept across passes (FORENSICS-grv3 section
	 * 5A): once a pass has found a rank's staged ctx-init push, a later
	 * pass can pair a newly appeared FB ring immediately instead of
	 * re-paying the 6 GiB RAM walk first. The pairing gate re-validates
	 * every candidate, so a stale entry can only cost a rejected pair.
	 */
	memset(svc_gr_content_ring, 0, sizeof(svc_gr_content_ring));
	memset(svc_gr_content_nring, 0, sizeof(svc_gr_content_nring));

	/*
	 * FB aperture scan goes first (FORENSICS-grv3 section 5A): the GR
	 * ring lives in the emulated vidmem on this guest and this scan is a
	 * direct host read (bounded to SVC_GR_CONTENT_FB_LIMIT at a page
	 * stride, milliseconds), so a ring that appears - even late - is
	 * found at the very start of the pass instead of after the 6 GiB RAM
	 * walk (grv3's first pin was ~3.5 s late because FB ran last). The
	 * filter matches the RAM scan, and the candidate is still only a
	 * candidate - the full gate in svc_gr_content_pin decides. No push
	 * candidate is required to RECORD a ring; pairing needs one and the
	 * persistent push table (or the RAM walk below) supplies it. The ring
	 * chunk starts at a page boundary (m104: FB 0x140000 + R*0x3000) and
	 * entry0 must sit at the pinned page's offset 0 for the page-granular
	 * pin to be correct.
	 */
	if (vgpu->bars[1].vaddr && svc_fb_shadow_size(vgpu)) {
		const u8 *fb = (const u8 *)vgpu->bars[1].vaddr;
		u64 lim = min_t(u64, svc_fb_shadow_size(vgpu),
				SVC_GR_CONTENT_FB_LIMIT);
		u64 off;

		for (off = 0; off + 0x40 <= lim; off += SEMA_PAGE_SIZE) {
			u32 w0, e1, r, va_hi, len;

			memcpy(&w0, fb + off, 4);
			if ((w0 & 0x3fffff) != 0 || w0 < 0x00400000 ||
			    w0 > 0x02000000)
				continue;
			r = (w0 - 0x00400000) / 0x400000;
			if (r >= SVC_GR_CONTENT_RANKS || !gva[r])
				continue;
			if (svc_gr_content_nring[r])
				continue;	/* first hit for this rank */
			memcpy(&e1, fb + off + 4, 4);
			va_hi = e1 & 0xff;
			len = ((e1 >> 10) & 0x1fffff) << 2;
			if (va_hi != 2 || (len & 3) || len < 4 ||
			    len > SEMA_PAGE_SIZE)
				continue;
			if (!svc_gr_ring_tail_ok(fb + off + 8, 0x38))
				continue;
			svc_gr_content_record(svc_gr_content_ring[r],
					      &svc_gr_content_nring[r],
					      off, len, SVC_APERTURE_FB);
		}
	}

	/*
	 * Fast path: every ring candidate's rank already has a push
	 * candidate (this pass's FB scan plus the persistent push table), so
	 * pair now and skip the RAM walk entirely. This is what makes a late
	 * ring submission visible within one 2 s pass instead of after a
	 * full re-scan.
	 */
	if (svc_gr_content_pushes_ready(gva)) {
		svc_gr_content_pair(vgpu, gva, ent);
		return;
	}

	/*
	 * Push (release-group) scan over guest RAM, descending (FORENSICS-grv3
	 * section 5A; the same reasoning as the CE content rescue in
	 * svc_rescue_push_page): the guest's work allocations live in the high
	 * RAM block (grv3 pushes at 0x1028f...0x12df8..., 4.0-4.8 GiB), so a
	 * descending walk reaches them within the first chunk or two of the
	 * valid high range while an ascending walk from 0 needs ~4 GiB. The
	 * walk stops as soon as every ring-carrying rank has a push candidate,
	 * so the pass ends in about a second instead of a full 6 GiB walk.
	 * RAM ring candidates (the session-2 path) are still recorded here for
	 * boots whose ring is not in FB.
	 */
	buf = kmalloc(SVC_SCAN_CHUNK, GFP_KERNEL);
	if (!buf)
		return;

	for (gpa = SEMA_PA_MAX - SVC_SCAN_CHUNK;; gpa -= SVC_SCAN_CHUNK) {
		if (svc_read(vgpu, gpa, buf, SVC_SCAN_CHUNK))
			goto next_chunk;
		for (o = 0; o + 24 <= SVC_SCAN_CHUNK; o += 4) {
			u32 w0;

			memcpy(&w0, buf + o, 4);
			if (w0 == (u32)SVC_GR_REL_HDR) {
				u32 hi, lo, pay, r, oip, len;

				memcpy(&hi, buf + o + 4, 4);
				memcpy(&lo, buf + o + 8, 4);
				memcpy(&pay, buf + o + 12, 4);
				if (hi != SVC_GR_REL_HI || pay != 1)
					continue;
				if ((u64)lo > SVC_GR_SLOT_LO_BASE ||
				    (SVC_GR_SLOT_LO_BASE - lo) %
					    SVC_GR_SLOT_LO_STRIDE)
					continue;
				r = (u32)((SVC_GR_SLOT_LO_BASE - lo) /
					  SVC_GR_SLOT_LO_STRIDE);
				if (r >= SVC_GR_CONTENT_RANKS || !gva[r])
					continue;
				oip = (u32)((gpa + o) &
					    (SEMA_PAGE_SIZE - 1));
				if (oip + 20 > SEMA_PAGE_SIZE)
					continue;
				/* page-aligned push start: len = oip + group */
				len = oip + 20;
				svc_gr_content_record(
					svc_gr_content_push[r],
					&svc_gr_content_npush[r],
					(gpa + o) &
						~(u64)(SEMA_PAGE_SIZE - 1),
					len, SVC_APERTURE_SYS);
			} else if ((w0 & 0x3fffff) == 0 &&
				   w0 >= 0x00400000 && w0 <= 0x02000000) {
				u32 r = (w0 - 0x00400000) / 0x400000;
				u32 e1, va_hi, len;

				if (r >= SVC_GR_CONTENT_RANKS || !gva[r])
					continue;
				if ((gpa + o) & (SEMA_PAGE_SIZE - 1))
					continue;	/* entry0 at page start */
				memcpy(&e1, buf + o + 4, 4);
				va_hi = e1 & 0xff;
				len = ((e1 >> 10) & 0x1fffff) << 2;
				if (va_hi != 2 || (len & 3) || len < 4 ||
				    len > SEMA_PAGE_SIZE)
					continue;
				if (!svc_gr_ring_tail_ok(buf + o + 8, 0x38))
					continue;
				svc_gr_content_record(svc_gr_content_ring[r],
						      &svc_gr_content_nring[r],
						      gpa + o, len,
						      SVC_APERTURE_SYS);
			}
		}
next_chunk:
		if (svc_gr_content_pushes_ready(gva))
			break;
		if (!gpa)
			break;
	}
	kfree(buf);
	svc_gr_content_pair(vgpu, gva, ent);
}

/*
 * In-kernel GR completion-counter slot derivation (svc_counter_derive): on an
 * injected-pin miss, resolve a release's counter slot from the structural
 * translations (published page directories, self-discovered directory,
 * targeted rm_mem record) instead of holding the release until the external
 * pin watcher lands. Default on; set 0 to restore the injected-pin-only
 * behaviour for an A/B without a rebuild.
 */
bool gsp_sema_counter_derive = true;

/*
 * GR (compute) entries whose push page is not translatable are left pending
 * for this long before the pump consumes them as stale. The push pages are
 * mapped and pinned by a host watcher from guest truth a moment after the
 * channels appear; without the grace the first entries are consumed before
 * the pin lands and the releases they carry are lost.
 */
unsigned gsp_sema_gr_grace_ms = 8000;

/*
 * GRFIX FIX1b (r213): absolute per-LAUNCH bound (ms) for the data-stalled
 * hold of svc_gr_data_fill. The identity is the launch push VA, not the
 * GPFIFO slot: pin-batch rewinds/replays re-decode the same launch at
 * different slot indices (r213: entry 107 -> 107 -> 99 -> ... on one
 * channel), so an idx-keyed deadline re-armed on every pass and never
 * fired - 410+ holds over 216 s, gr_hold_exp=0, client killed at its 240 s
 * timeout. The deadline is fixed at the first hold of a launch; when it
 * passes, svc_gr_request proceeds with the launch exactly as the
 * pre-8b058884 path did (forward best-effort - never block the guest).
 */
unsigned gsp_phys_gr_hold_max_ms = 3000;

/*
 * GRFIX FIX1e (r215): master gate for the GR fill hold on dropped operand
 * pages. Default 0 = LOG-ONLY: svc_gr_data_fill never holds on dropped
 * pages - the drops are logged (GRFILL-DROP) and the launch takes the
 * historical forward path immediately (exactly the pre-8b058884 behaviour);
 * the GRFILL-HOLD/GRFILL-EXPIRED machinery and the per-launch absolute
 * bound are skipped entirely (the pump's own m150/m156 hold and its
 * absolute bound are NOT - they run regardless of this gate; the record
 * fields are now in the snapshot write-back list, see the GRFIX NOTE).
 * When set to 1 the page-count hold + absolute bound apply on the fill
 * path too.
 */
unsigned gsp_phys_gr_fill_hold;	/* default 0: log-only, never hold */

/*
 * r346: trace GMMU walks for unresolved high-VA operands (the arg-miss
 * diagnostic re-walks each published vaspace for a failing base). When
 * nonzero, those walks print the per-level entries (L0..L2, PD0 halves)
 * so a failing VA shows exactly where the walk dies.
 */
unsigned gsp_sema_walk_trace;

/*
 * F1-b: GR release-word authorship gate (default 1). While a forwarded GR
 * launch is in flight, the RAM-content sweep must not author the very QMD
 * completion release the backend poll is waiting for: a sweep write could
 * satisfy the poll before the engine retires the QMD (false completion,
 * silent corruption). With the gate on, such a write is deferred - the
 * release stays in RAM and later sweep passes re-see it; when the hardware
 * copy resolves, the hold/fallback path applies it. 0 restores the
 * unconditional sweep apply for an A/B.
 */
bool gsp_sema_gr_swrel_gate = true;

/*
 * m164 CLASS-2: hold window (ms) for a readable GR launch push whose decode
 * saw QMD words but built no launch candidate for its channel (a replay-
 * suppressed capture, a partial/split QMD, or a push page the pin stream has
 * not reached yet). The entry is left unconsumed for this window so the next
 * pass re-decodes it with a forced fresh capture (gr_rehold_idx); on expiry
 * the historical consume applies. Without this, such entries were consumed
 * silently and the client's launch never ran (streams2 second vadd: 56
 * consumes / 2 captures on one channel; the client read zeros).
 */
unsigned gsp_sema_gr_nocap_hold_ms = 6000;

/*
 * m165 (D-F2a): when set (default), a pool release is only deferred by the
 * post-registration hold while NO host-verified injected pin exists for its
 * VA; a fresh pin is this session's ground truth and lets the apply land at
 * pin time (~0.5-2 s) instead of registration+5 s. Set 0 to restore the
 * legacy blanket 5 s hold.
 */
bool gsp_sema_pool_hold_fresh = 1;

/*
 * m169 (AGENT-F R1): hold device-destination copies whose only
 * translation is a page-directory walk or RAM scan (no pin). Default on;
 * 0 restores the historical immediate-write behavior.
 */
bool gsp_sema_copy_dst_pin_guard = 1;
/*
 * r336/r34x wait gate: honor the C56F host-semaphore acquire ops captured
 * for a ring entry before running its work. DEFAULT ON since r408: the
 * r408 streams2d forensics reproduced the class the gate was built for
 * with the gate off - the c2 readback (C56F ACQ_CIRC_GEQ pay=4 on the
 * scale channel's progress counter 0x20400ffd0) ran at 106617.279 with
 * cur=2, i.e. BEFORE the c2-add launch was even submitted (106617.411),
 * read the not-yet-produced buffer (zeros) and the client failed with
 * 'c2 all zeros'. With the gate on the same readback holds (sema-wait:
 * hold ... cur=2 waited_ms=353) until the counter reaches 4 (pass ...
 * cur=4 at 106812.259) and the ordering is correct. The semantics are
 * the class contract's: op 0 = equal, 2 = strict GEQ, 3 = circular GEQ,
 * 4 = AND, 5 = NOR; the wait set is captured PER ENTRY (the old
 * single-last-wait global leaked a later entry's acquire into an earlier
 * entry - the r340 over-hold); the entry's own release counts only when
 * its method order precedes the acquire; pending releases our machinery
 * is merely late about are drained first; and every hold is bounded at
 * gsp_sema_wait_hold_ms (default 4000 ms, r401) then fails open loudly
 * ('give-up') so a value that can only be installed behind an upstream
 * opdef hold cannot park a channel. Diagnostics: 'sema-wait:
 * pass/hold/give-up' rows carry op, payload, observed value and decision.
 * sema_wait_gate=0 restores the pre-r336 pass-through for an A/B.
 */
bool gsp_sema_wait_gate = 1;

/*
 * m169b: the guard above must never deadlock the boot's first client. The
 * first device-destination H2D of a client runs before any launch, and the
 * pins for device VAs are (re)discovered by the launch/fill paths - so at
 * that instant NO pin can exist. r173: mail's H2D was held forever
 * (opdef_held ~6000 passes, six expiry cycles, the entry re-held on every
 * re-decode because the retry keeps resolving prov>=3). Bound the wait per
 * destination page: after this many ms the guard releases and the copy runs
 * with the walk translation (the historical behavior; the walk of a
 * just-built client table is fresh), logged loudly.
 */
unsigned gsp_sema_copy_dst_guard_ms = 3000;

/*
 * r609: the m169 first-touch window is per PAGE, but the stale-table risk it
 * covers is per CLIENT TABLE BUILD. The driver's H2D relocation burst on the
 * eng==0 copy channel writes N distinct first-write pages back to back, and
 * because the pump holds the FIRST held entry and the rest of the chain
 * decodes only after it drains, each page paid its own full window,
 * serialized (r606 red draw: `sema-pend: hold h=0x5c000059 idx=90` held
 * 362167.7->362170.8, idx=92 held 362177.7->362182.9; the b H2D entry ran
 * 362182.882, 326 ms AFTER the launch forward -> `VADD bad=32735
 * csum=8139264`, c = a + 0). The guard's bet - a fresh pin lands inside the
 * window - is a property of the client's table state, not of one page: once
 * ONE device-dst page of a channel has waited the full window with NO pin
 * arriving (every observed release logs "without a pin"), the same bet for
 * the next page of the same burst is already lost. Age the channel for
 * gsp_sema_copy_dst_age_ms after such a release; further first-write
 * device-dst pages of that channel inside the window skip the hold and run
 * with the walk translation - the exact translation the expired guard would
 * have used anyway. The first page of every burst still pays the full
 * window, so the anti-stale bet is unchanged; only the N x window
 * serialization is removed (r606 class: ~20 s of chain -> one window).
 * Keyed by h_object like every channel table; the session flush clears it,
 * so a recycled handle can never inherit the previous client's ageing
 * (the r604 lifetime lesson). 0 disables (= per-page windows, pre-r609).
 */
unsigned gsp_sema_copy_dst_age_ms = 3000;
#define SVC_DST_AGE_SLOTS	16
static u32 svc_dst_age_ch[SVC_DST_AGE_SLOTS];
static unsigned long svc_dst_age_j[SVC_DST_AGE_SLOTS];
static u32 svc_dst_age_pos;
static u32 svc_dst_age_log;

/* r609: the current decode channel's guard window expired without a pin. */
static void svc_dst_guard_age(void)
{
	u32 i;

	if (!gsp_sema_copy_dst_age_ms)
		return;
	for (i = 0; i < SVC_DST_AGE_SLOTS; i++)
		if (svc_dst_age_ch[i] == svc.cur_ch) {
			svc_dst_age_j[i] = jiffies;
			return;
		}
	i = svc_dst_age_pos++ % SVC_DST_AGE_SLOTS;
	svc_dst_age_ch[i] = svc.cur_ch;
	svc_dst_age_j[i] = jiffies;
}

/* r609: is the current decode channel inside its post-expiry ageing window? */
static bool svc_dst_guard_aged(void)
{
	unsigned long now = jiffies;
	u32 i;

	if (!gsp_sema_copy_dst_age_ms || !svc.cur_ch)
		return false;
	for (i = 0; i < SVC_DST_AGE_SLOTS; i++)
		if (svc_dst_age_ch[i] == svc.cur_ch &&
		    time_before(now, svc_dst_age_j[i] +
				msecs_to_jiffies(gsp_sema_copy_dst_age_ms)))
			return true;
	return false;
}

/*
 * r609: decide whether a first-write device-dst page pays the m169 window.
 * An aged channel skips it (the burst's first page already paid and no pin
 * arrived); otherwise the normal per-page window runs.
 */
static bool svc_dst_guard_should_hold(u64 va)
{
	if (svc_dst_guard_aged()) {
		if (svc_dst_age_log < 16) {
			svc_dst_age_log++;
			pr_info("sema-svc: device-dst guard age-skipped dst=0x%llx h=0x%x (same-channel burst after an un-pinned release; walk translation)\n",
				va, svc.cur_ch);
		}
		return false;
	}
	return svc_dst_guard_hold(va);
}

/*
 * r231 READ-ORDER guard (default 0: witness only). A device-src copy whose
 * source VA has a PENDING device-dst write hold (the m169 guard window is
 * still open) reads the PRE-write content: the writer's bytes land only
 * when the guard resolves, while the reader can execute immediately. The
 * ctaid_probe RAWA round trip is the reproducer - upload a fresh 64 KB
 * buffer, read it straight back with no kernel - and the readback came
 * back as foreign deterministic content. With this on, such a read is
 * deferred through the existing bounded-hold machinery (-ENOENT) so it
 * re-decodes after the write resolves; with it off the condition is
 * logged (READ-ORDER-WIT) so the next capture proves the coincidence.
 * Opt-in until an A/B proves no green regression.
 */
bool gsp_sema_read_order_guard;

/*
 * COPYWIT fail4: per-boot budget for the sema-bigcopy resolution witnesses
 * (svc_copy's large-copy proof: both operands' VA -> pa/aperture/provenance
 * plus the first 16 bytes each side). The shipped default kept the boot's
 * head only; a failing-client run happens minutes later, so the budget is a
 * module parameter now - raise it for a discrimination cycle and correlate
 * each D2H's resolved source PA with the booter's OUT-PAGE-WIT copy-out PA
 * for the same device VA. 0 disables the lines.
 */
unsigned gsp_sema_bigcopy_log_max = 24;
#define SVC_DST_GUARD_SLOTS	16
struct svc_dst_guard {
	u64		va_page;
	unsigned long	first;
};
static struct svc_dst_guard svc_dst_guard[SVC_DST_GUARD_SLOTS];
static u32 svc_dst_guard_next;

/* true = the guard may hold this destination; false = release it. */
static bool svc_dst_guard_hold(u64 va)
{
	u64 page = va & ~(u64)(SEMA_PAGE_SIZE - 1);
	unsigned long now = jiffies;
	u32 i, slot = SVC_DST_GUARD_SLOTS;

	for (i = 0; i < SVC_DST_GUARD_SLOTS; i++) {
		if (svc_dst_guard[i].va_page == page) {
			if (time_before(now, svc_dst_guard[i].first +
					msecs_to_jiffies(
						gsp_sema_copy_dst_guard_ms)))
				return true;
			if (svc_dst_guard[i].first) {
				svc_dst_guard[i].first = 0;
				svc.copy_dst_relaxed++;
				svc_dst_guard_age();	/* r609: burst ageing */
				pr_info("sema-svc: device-dst guard released without a pin va=0x%llx (using the walk translation)\n",
					page);
			}
			return false;
		}
		if (!svc_dst_guard[i].va_page)
			slot = i;
	}
	if (slot == SVC_DST_GUARD_SLOTS)
		slot = svc_dst_guard_next++ % SVC_DST_GUARD_SLOTS;
	svc_dst_guard[slot].va_page = page;
	svc_dst_guard[slot].first = now;
	return true;
}

/*
 * r609: clear the m169 page windows and the r609 ageing ring with the
 * session. Both are keyed by VA page / h_object alone, and both would
 * otherwise pre-age the next client's first touch (a page slot still inside
 * its window makes the new client's first device-dst write skip the
 * anti-stale wait; an ageing stamp makes the new channel's whole first
 * burst skip it). The stale-table risk this guard covers is precisely the
 * new-session condition, so the windows must start fresh.
 */
static void svc_dst_guard_reset(void)
{
	memset(svc_dst_guard, 0, sizeof(svc_dst_guard));
	svc_dst_guard_next = 0;
	memset(svc_dst_age_ch, 0, sizeof(svc_dst_age_ch));
	memset(svc_dst_age_j, 0, sizeof(svc_dst_age_j));
	svc_dst_age_pos = 0;
}

/*
 * r231 READ-ORDER guard: true while a held device-dst write for this VA
 * page is still inside its bounded window (the writer's bytes have not
 * landed yet). See the gsp_sema_read_order_guard declaration.
 */
static bool svc_dst_guard_pending(u64 va)
{
	u64 page = va & ~(u64)(SEMA_PAGE_SIZE - 1);
	unsigned long now = jiffies;
	u32 i;

	for (i = 0; i < SVC_DST_GUARD_SLOTS; i++)
		if (svc_dst_guard[i].va_page == page &&
		    svc_dst_guard[i].first &&
		    time_before(now, svc_dst_guard[i].first +
				msecs_to_jiffies(gsp_sema_copy_dst_guard_ms)))
			return true;
	return false;
}

/*
 * CE release fallback: when a push carrying a tracking-semaphore release
 * cannot be read (and the content rescue failed), advance the channel's
 * tracking semaphore to the expected payload directly. The push's data
 * writes are lost either way - the rescue path only applies the release,
 * never the work - so acknowledging the release is strictly better than
 * making the driver wait for the multi-second full-RAM sweep. Off by
 * default; enabled per run through the module parameter.
 */
bool gsp_sema_fake_rel;

/*
 * Bounded recovery for CE release pushes whose page cannot be read or found
 * by the content rescue within the CE grace window: apply the channel's
 * expected tracking value so the client's wait clears. Same write as
 * sema_fake_rel, but only after the grace window and a full rescue attempt;
 * the push's data writes (if any) are not executed in that case. Off by
 * default; counter-visible as releases_recovered.
 */
bool gsp_sema_rel_recover;

/*
 * Master diagnostic switch for the per-push/per-doorbell/per-op tracing.
 * Off by default: a healthy boot must leave dmesg quiet (boot stats and
 * state changes only). Enable per run through the module parameter when
 * instrumenting; the finer-grained watch knobs (ops_log, copy_watch,
 * copy_pat, copy_dst) only take effect while this is on.
 */
bool gsp_sema_dbg;

/*
 * r365: execute fill-shaped CE transfers whose destination is a VIDMEM
 * WINDOW VA (>= SVC_VIDMEM_VA_LO, below the 1 TiB VA floor). The guest's
 * page-table writes arrive exactly this way (dma=0x586, REMAP+PITCH, a
 * count=1 SET_REMAP_CONST_A, line=4, out=0x2000c0xxx) and previously
 * decoded no op, so the shadow never saw them and the first client of a
 * fresh boot dropped operand pages (GRFILL-DROP -> launch held/fail-open
 * with 8 dropped pages -> wrong results or a client wedge).
 *
 * The op is built with the VA unchanged (phys=0): svc_fill's virtual path
 * resolves it through the guest's own published page tables
 * (svc_op_translate) and only falls back to the shadow for floor-range
 * VAs - never through the window convention (r362 proved a forced
 * `addr - SVC_VIDMEM_VA_BASE` writes the wrong page and corrupts results:
 * reduce sum=0 + mail hang). Default off for A/B.
 */
bool gsp_sema_winfill;

/*
 * Skip executing a push's collected work (CE memsets/copies into the vidmem
 * shadow) while still applying its semaphore release. The client only ever
 * observes the release; the shadow writes exist so the emulation can walk
 * page tables it built, and the critical translations are injected from guest
 * truth instead. Running thousands of memsets per context creation is what
 * pushes the client past its context-init deadline; skipping them trades
 * emulation-internal fidelity for the latency the client deadline requires.
 * Off by default; enabled per run through the module parameter.
 */
bool gsp_sema_skip_ops;

/* Executed-op log cap (see header). */
unsigned gsp_sema_ops_log = 8;

/* Data-path watch: copy size whose first bytes are logged (0 = off). */
unsigned gsp_sema_copy_watch;

/*
 * Data-path watch: 8-byte value matched against a copy's first source and
 * destination words (either end), logged regardless of size (0 = off). Used
 * to find the push that carries a known payload when its size is unknown.
 */
u64 gsp_sema_copy_pat;

/*
 * Data-path watch: log copies whose destination falls in this address's
 * page, dumping the source bytes. Used to read the page-table entries the
 * guest writes to vidmem (32-byte PD updates) and learn their encoding.
 */
u64 gsp_sema_copy_dst;
u64 gsp_sema_copy_dst2;

/*
 * Grace window (ms) an untranslatable CE entry stays pending before the
 * fallback acknowledges its release and consumes it. The push's work (data
 * copies the client will read back) must run before the release the client
 * synchronizes on; the translation usually lands within a service pass, so
 * keep the entry pending inside the window instead of dropping the work.
 * The window stays generous on purpose: a faked entry's work is never run
 * (running it late, after the client refilled the staging buffer, would
 * write the next chunk's data over a finished one), so the hold is the only
 * chance the work has.
 */
unsigned gsp_sema_ce_grace_ms = 25000;

/*
 * Bounded work-before-release hold (ms) for an unreadable CE entry. The
 * deferred retry probe shows the translation/pins for a faked push typically
 * land 0.5-2 s later, so hold the entry for a fixed absolute grace: a late
 * translation then executes the work before its release reaches the client
 * instead of the copy being skipped. Per-entry absolute deadline, never
 * reset by replay/rescue paths (the noclaim9 livelock lesson); when it
 * passes the entry is consumed exactly as before. 0 disables the hold.
 */
unsigned gsp_sema_push_hold_ms = 2500;

static unsigned long svc_gr_ring_tried;	/* ranks that got a diagnostic line */

static bool svc_gr_ram_ring_scan(struct nv_vgpu_device *vgpu,
				 struct svc_channel *ch, u64 *pa_out)
{
	static u8 *buf;
	u64 start = ch->gr_ram_cursor;
	u64 end = start + SVC_GR_RAM_SLICE;
	u64 gpa;
	int i;
	unsigned long flags;

	if (end > SEMA_PA_MAX)
		end = SEMA_PA_MAX;
	if (!buf) {
		buf = kmalloc(SVC_SCAN_CHUNK, GFP_KERNEL);
		if (!buf)
			return false;
	}
	for (gpa = start; gpa + SEMA_PAGE_SIZE <= end;
	     gpa += SVC_SCAN_CHUNK) {
		u64 chunk = min_t(u64, SVC_SCAN_CHUNK, end - gpa);
		u32 o;

		if (svc_read(vgpu, gpa, buf, chunk))
			continue;
		for (o = 0; o + 16 <= chunk; o += SEMA_PAGE_SIZE) {
			u32 e0, e1, f0, f1;
			u64 va0, va1;
			u32 len0, len1;

			memcpy(&e0, buf + o, 4);
			memcpy(&e1, buf + o + 4, 4);
			va0 = ((u64)(e1 & 0xff) << 32) |
			      (u64)(e0 & 0xfffffffc);
			len0 = ((e1 >> 10) & 0x1fffff) << 2;
			/* entry0: main pushbuffer, just below the ring */
			if (va0 >= ch->gpfifo_va ||
			    va0 + SVC_GR_RAM_WIN / 2 < ch->gpfifo_va)
				continue;
			if (va0 < SEMA_VA_LO || va0 >= SEMA_VA_HI)
				continue;
			if (len0 < 4 || len0 > 0x100000)
				continue;
			memcpy(&f0, buf + o + 8, 4);
			memcpy(&f1, buf + o + 12, 4);
			va1 = ((u64)(f1 & 0xff) << 32) |
			      (u64)(f0 & 0xfffffffc);
			len1 = ((f1 >> 10) & 0x1fffff) << 2;
			/* entry1: progress tracker, above entry0 */
			if (va1 <= va0 ||
			    va1 > ch->gpfifo_va + SVC_GR_RAM_WIN / 2)
				continue;
			if (len1 < 4 || len1 > 0x100000)
				continue;
			*pa_out = gpa + o;
			return true;
		}
	}
	ch->gr_ram_cursor = (end >= SEMA_PA_MAX) ? 0 : end;
	ch->gr_ram_passes++;
	if (ch->gr_ram_cursor == 0 && !ch->gr_ram_logged) {
		ch->gr_ram_logged = true;
		pr_info("sema-chan: GR ring h=0x%x rank=%u RAM content scan found no candidate in %u slice(s) (va=0x%llx)\n",
			ch->h_object, ch->gr_index, ch->gr_ram_passes,
			ch->gpfifo_va);
	}
	/*
	 * Persist the cursor immediately: the pump's stalled-userd path
	 * `continue`s past the end-of-pass write-back, so without this the
	 * scan would restart from slice 0 every pass and never reach the
	 * ring's page.
	 */
	spin_lock_irqsave(&svc.chan_lock, flags);
	for (i = 0; i < SVC_MAX_CHANNELS; i++) {
		if (svc.chan[i].valid && svc.chan[i].vgpu == vgpu &&
		    svc.chan[i].h_object == ch->h_object) {
			svc.chan[i].gr_ram_cursor = ch->gr_ram_cursor;
			svc.chan[i].gr_ram_passes = ch->gr_ram_passes;
			svc.chan[i].gr_ram_logged = ch->gr_ram_logged;
			break;
		}
	}
	spin_unlock_irqrestore(&svc.chan_lock, flags);
	return false;
}

/*
 * r496f: discover a kernel-RM client VAS's page directory in the emulated
 * VRAM by verification. The CPU RM builds internal-VAS page tables in
 * vidmem and never publishes them (SET_PAGE_DIRECTORY is an externally
 * owned / UVM-only RPC), so the pushbuffer pages and the progress
 * semaphore of an X/GL channel cannot be translated from any existing
 * source. Try each 4 KB page as the walk root and accept the first whose
 * walk reproduces the ring VA -> ring PA pair we already validated by
 * content; registering it with the VAS table makes every other VA of the
 * same client resolvable through the existing walker. Bounded to the
 * vidmem shadow; verified, so a wrong candidate cannot be registered.
 */
static void svc_xvas_pdb_discover(struct nv_vgpu_device *vgpu, u64 ring_va,
				  u64 ring_pa)
{
	static const u32 ent_tab[] = { 4, 8, 16, 32, 64, 2, 128, 256, 512 };
	u64 lim = min_t(u64, svc_fb_shadow_size(vgpu), 0x20000000ULL);
	u64 off;
	unsigned int ei;

	if (!vgpu->bars[1].vaddr || !lim)
		return;
	for (off = 0; off + 0x1000 <= lim; off += 0x1000) {
		for (ei = 0; ei < ARRAY_SIZE(ent_tab); ei++) {
			u64 pa = 0;
			int ap = 0;

			if (!svc_gmmu_walk(vgpu, off, ent_tab[ei],
					   ring_va & ~0xfffULL,
					   SVC_APERTURE_FB, &pa, &ap, false) &&
			    (pa & ~0xfffULL) == (ring_pa & ~0xfffULL)) {
				struct sema_vaspace_desc d;

				memset(&d, 0, sizeof(d));
				d.h_vaspace = 0x5a5a0000u |
					      (u32)(ring_va >> 20);
				d.pdb = off;
				d.num_entries = ent_tab[ei];
				d.b_vidmem = true;
				gsp_sema_service_vaspace_add(&d);
				pr_info("sema-chan: client VAS page directory discovered pdb=0x%llx entries=%u (ring VA 0x%llx -> pa 0x%llx verified; the client's other VAs are now walkable)\n",
					off, ent_tab[ei], ring_va, ring_pa);
				return;
			}
		}
	}
}

static void svc_gr_ring_autopin(struct nv_vgpu_device *vgpu,
				struct svc_channel *ch)
{
	u64 base, pa, pin_pa, va = 0;
	int pin_ap = SVC_APERTURE_SYS;
	u8 e[SVC_GPFIFO_ENTRY_SIZE];
	u32 e0 = 0, e1 = 0, len = 0, put = 0, get = 0, max_ce = 0;
	unsigned long flags;
	int k;

	if (!gsp_sema_gr_rings)
		return;
	if (ch->gr_index >= 32)
		return;
	if (test_bit(ch->gr_index, &svc_gr_ring_done))
		return;

	/*
	 * Recompute the CE region size on every attempt. An early attempt can
	 * run before all CE channels are registered; a latched-too-early base
	 * would point at the wrong chunk forever.
	 */
	spin_lock_irqsave(&svc.chan_lock, flags);
	for (k = 0; k < SVC_MAX_CHANNELS; k++)
		if (svc.chan[k].valid && svc.chan[k].vgpu == vgpu &&
		    svc.chan[k].engine_type &&
		    svc.chan[k].ce_index + 1 > max_ce)
			max_ce = svc.chan[k].ce_index + 1;
	spin_unlock_irqrestore(&svc.chan_lock, flags);
	if (!max_ce)
		return;	/* wait until the CE channels are known */

	/*
	 * Guest truth first: the channel registration carries the USERD
	 * memdesc base for THIS session's allocation, and the ring sits one
	 * USERD block before it (observed for every GR channel across
	 * boots). The fixed-offset convention below only matches when the
	 * guest's VRAM allocator happens to place the channel allocation at
	 * 0x80000 + 0x20000*CE_count; that layout varies per boot (the
	 * stall class: the convention candidate reads all-zero and the ring
	 * never resolves, so the client's RM event loop waits forever).
	 * Deriving the candidate from the registration removes the guess;
	 * the entry0 + USERD validation stays exactly the same, so a
	 * wrong derived candidate costs a failed probe, not a wrong pin.
	 */
	if (ch->userd_pa > SVC_GR_USERD_OFF) {
		static const u64 deltas[] = { SVC_GR_USERD_OFF, 0x1000, 0x0,
					      0x10000 };
		int caps[2];
		unsigned int ci, di;

		/*
		 * H2 (FORENSICS-v2): the registered aperture can be
		 * mis-classified - v2 read the GR USERD through FB
		 * (0xc0R000) and got 0/0, rc=-EAGAIN, while the pushbuffer
		 * of the same boot is pinned in guest sysmem - so every
		 * derived candidate is tried in the registered aperture
		 * first and in the other one second. The entry0 + userd gate
		 * below is unchanged; a wrong aperture only costs a failed
		 * probe.
		 */
		caps[0] = ch->userd_as ? ch->userd_as : SVC_APERTURE_SYS;
		caps[1] = caps[0] == SVC_APERTURE_FB ? SVC_APERTURE_SYS
						     : SVC_APERTURE_FB;
		for (ci = 0; ci < 2; ci++) {
			int cap = caps[ci];

			for (di = 0; di < ARRAY_SIZE(deltas); di++) {
				u64 cand = ch->userd_pa - deltas[di];

				if (ch->userd_pa <= deltas[di])
					continue;
				if (svc_read_ap(vgpu, cand, cap, e, sizeof(e)))
					continue;
				memcpy(&e0, e, 4);
				memcpy(&e1, e + 4, 4);
				va = ((u64)(e1 & 0xff) << 32) |
				     (u64)(e0 & 0xfffffffc);
				len = ((e1 >> 10) & 0x1fffff) << 2;
				if ((va & 0xfffff) || va < SEMA_VA_LO ||
				    va >= SEMA_VA_HI || len < 4 ||
				    len > 0x10000)
					continue;
				if (svc_userd_probe(vgpu, ch->userd_pa, cap,
						    ch->gpfifo_entries, &put,
						    &get))
					continue;
				svc_pin_store(ch->gpfifo_va, cand, cap);
				svc_lat_store(ch->gpfifo_va, cand, cap);
				ch->userd_as = cap;
				ch->userd_ok = true;
				svc_gr_ring_base = cand;
				set_bit(ch->gr_index, &svc_gr_ring_done);
				svc_ring_n++;
				pr_info("sema-chan: auto-pinned GR ring h=0x%x rank=%u va=0x%llx -> pa=0x%llx ap=%d (userd-derived d=0x%llx; entry0 va=0x%llx len=%u put=%u get=%u)\n",
					ch->h_object, ch->gr_index,
					ch->gpfifo_va, cand, cap, deltas[di],
					va, len, put, get);
				return;
			}
		}
	}

	base = SVC_CE_RING_FB_BASE + SVC_CE_RING_FB_STRIDE * max_ce;
	pa = base + SVC_GR_RING_STRIDE * ch->gr_index;

	/*
	 * Validate the candidate chunk before trusting anything else: an
	 * existing pin may come from a convention guess that is wrong for
	 * this window (observed: a bogus vidmem offset for a GR ring VA,
	 * which made the old "already translated" shortcut skip the ring
	 * with a wrong USERD forever).
	 */
	if (!svc_read_ap(vgpu, pa, SVC_APERTURE_FB, e, sizeof(e))) {
		memcpy(&e0, e, 4);
		memcpy(&e1, e + 4, 4);
		va = ((u64)(e1 & 0xff) << 32) | (u64)(e0 & 0xfffffffc);
		len = ((e1 >> 10) & 0x1fffff) << 2;
		if (!(va & 0xfffff) && va >= SEMA_VA_LO && va < SEMA_VA_HI &&
		    len >= 4 && len <= 0x10000 &&
		    !svc_userd_probe(vgpu, pa + SVC_GR_USERD_OFF,
				     SVC_APERTURE_FB, ch->gpfifo_entries,
				     &put, &get)) {
			svc_pin_store(ch->gpfifo_va, pa, SVC_APERTURE_FB);
			svc_lat_store(ch->gpfifo_va, pa, SVC_APERTURE_FB);
			ch->userd_pa = pa + SVC_GR_USERD_OFF;
			ch->userd_as = SVC_APERTURE_FB;
			ch->userd_ok = true;
			svc_gr_ring_base = base;
			set_bit(ch->gr_index, &svc_gr_ring_done);
			svc_ring_n++;
			pr_info("sema-chan: auto-pinned GR ring h=0x%x rank=%u va=0x%llx -> fb 0x%llx (entry0 va=0x%llx len=%u put=%u get=%u)\n",
				ch->h_object, ch->gr_index, ch->gpfifo_va, pa,
				va, len, put, get);
			return;
		}
	}

	/*
	 * The candidate chunk did not validate. If another source already
	 * translates this ring VA (bridge or manual pin), do not just trust
	 * it: read the first GPFIFO entry through that translation exactly
	 * like the FB candidate above and validate it with the same checks.
	 * Previously this branch latched the rank without storing the
	 * translation or the USERD, so for a sysmem pin svc_chan_userd() had
	 * no candidate (its FB-only ring offset path is skipped) and the
	 * pump stalled before ever draining the ring: the GR push decode,
	 * its release and the client's completion counter all never
	 * happened. Only a validated read may latch the rank, so a stale or
	 * wrong pin still falls through to the "not at fb" retry.
	 */
	if (!svc_pin_lookup_any(ch->gpfifo_va, &pin_pa, &pin_ap)) {
		if (!svc_read_ap(vgpu, pin_pa, svc_ap_of(pin_ap), e,
				 sizeof(e))) {
			memcpy(&e0, e, 4);
			memcpy(&e1, e + 4, 4);
			va = ((u64)(e1 & 0xff) << 32) |
			     (u64)(e0 & 0xfffffffc);
			len = ((e1 >> 10) & 0x1fffff) << 2;
			if (!(va & 0xfffff) && va >= SEMA_VA_LO &&
			    va < SEMA_VA_HI && len >= 4 && len <= 0x10000) {
				/*
				 * Best effort only: a wrapped GP_PUT
				 * legitimately exceeds the entry count, so a
				 * failed probe must not reject the ring; the
				 * pump reads the raw put/get itself and
				 * reduces put modulo the entry count.
				 */
				(void)svc_userd_probe(vgpu,
						      pin_pa + SVC_GR_USERD_OFF,
						      svc_ap_of(pin_ap),
						      ch->gpfifo_entries, &put,
						      &get);
				svc_pin_store(ch->gpfifo_va, pin_pa, pin_ap);
				svc_lat_store(ch->gpfifo_va, pin_pa, pin_ap);
				ch->userd_pa = pin_pa + SVC_GR_USERD_OFF;
				ch->userd_as = svc_ap_of(pin_ap);
				ch->userd_ok = true;
				svc_gr_ring_base = base;
				set_bit(ch->gr_index, &svc_gr_ring_done);
				svc_ring_n++;
				pr_info("sema-chan: auto-pinned GR ring h=0x%x rank=%u va=0x%llx -> pa=0x%llx ap=%d (entry0 va=0x%llx len=%u put=%u get=%u)\n",
					ch->h_object, ch->gr_index,
					ch->gpfifo_va, pin_pa,
					svc_ap_of(pin_ap), va, len, put, get);
				return;
			}
		}
	}

	/*
	 * H1: kernel-native trusted translation for the ring VA. The
	 * driver-published VAS walk (with the self-discovered directory and
	 * the targeted rm_mem fallback behind it) is the deterministic
	 * guest-truth source that resolved the CE pool page in v2
	 * (`pool-pa ... src=trusted`, 11-hostdmesg-v2-r1.log:2313), and it
	 * is tried here for the ring: v2 has no pin for 0x200200000+R*0x3000
	 * and the FB convention candidates read zeros. The same entry0 +
	 * readable-USERD gate as everywhere else applies, so a wrong walk
	 * result costs a failed probe, not a pin.
	 */
	{
		u64 wpa = 0;
		int wap = SVC_APERTURE_SYS;

		if (!svc_lookup_trusted(vgpu, ch->gpfifo_va, &wpa, &wap) &&
		    svc_gr_ring_candidate(vgpu, ch, wpa, wap, &va, &len, &put,
					  &get)) {
			svc_pin_store(ch->gpfifo_va, wpa, wap);
			svc_lat_store(ch->gpfifo_va, wpa, wap);
			ch->userd_pa = wpa + SVC_GR_USERD_OFF;
			ch->userd_as = wap;
			ch->userd_ok = true;
			svc_gr_ring_base = wpa;
			set_bit(ch->gr_index, &svc_gr_ring_done);
			svc_ring_n++;
			pr_info("sema-chan: auto-pinned GR ring h=0x%x rank=%u va=0x%llx -> pa=0x%llx ap=%d (trusted walk; entry0 va=0x%llx len=%u put=%u get=%u)\n",
				ch->h_object, ch->gr_index, ch->gpfifo_va,
				wpa, wap, va, len, put, get);
			return;
		}
	}

	if (!test_and_set_bit(ch->gr_index, &svc_gr_ring_tried)) {
		u8 d1[8] = { 0 }, d2[8] = { 0 };
		int cap = ch->userd_as ? ch->userd_as : SVC_APERTURE_SYS;
		u64 w1 = 0, w2 = 0;
		u32 p2 = 0, g2 = 0;
		int prc;

		if (ch->userd_pa > SVC_GR_USERD_OFF &&
		    !svc_read_ap(vgpu, ch->userd_pa - SVC_GR_USERD_OFF, cap,
				 d1, sizeof(d1)))
			memcpy(&w1, d1, 8);
		if (ch->userd_pa &&
		    !svc_read_ap(vgpu, ch->userd_pa, cap, d2, sizeof(d2)))
			memcpy(&w2, d2, 8);
		prc = ch->userd_pa ?
			svc_userd_probe(vgpu, ch->userd_pa, cap,
					ch->gpfifo_entries, &p2, &g2) : -1;
		pr_info("sema-chan: GR ring h=0x%x rank=%u not at fb 0x%llx yet (e0=0x%x e1=0x%x va=0x%llx len=%u); userd 0x%llx ap=%d w@u-0x2000=0x%llx w@u=0x%llx probe rc=%d put=%u get=%u\n",
			ch->h_object, ch->gr_index, pa, e0, e1, va, len,
			ch->userd_pa, cap, w1, w2, prc, p2, g2);

		/* One-shot content scan of the emulated VRAM for a GPFIFO
		 * entry0-shaped word (1 MB aligned push VA, sane length). The
		 * client's ring allocation offset varies per boot; the scan
		 * names the real location for the fix. */
		if (gsp_sema_dbg && vgpu->bars[1].vaddr && svc_fb_shadow_size(vgpu) &&
		    !svc_fbs_scan_done) {
			u64 lim = min_t(u64, svc_fb_shadow_size(vgpu), 0x20000000ULL);
			u64 off;
			int hits = 0;

			svc_fbs_scan_done = true;
			for (off = 0; off + 8 <= lim && hits < 40; off += 8) {
				u32 h0, h1;
				u64 hva;
				u32 hlen;

				memcpy(&h0, vgpu->bars[1].vaddr + off, 4);
				memcpy(&h1, vgpu->bars[1].vaddr + off + 4, 4);
				hva = ((u64)(h1 & 0xff) << 32) |
				      (u64)(h0 & 0xfffffffc);
				hlen = ((h1 >> 10) & 0x1fffff) << 2;
				if (!hva || (hva & 0xfffff) ||
				    hva < SEMA_VA_LO || hva >= SEMA_VA_HI ||
				    hlen < 4 || hlen > 0x10000)
					continue;
				pr_info("sema-chan:   fbs scan hit off=0x%llx e0=0x%x e1=0x%x va=0x%llx len=%u\n",
					off, h0, h1, hva, hlen);
				hits++;
			}
			pr_info("sema-chan:   fbs scan done h=0x%x hits=%d (lim 0x%llx)\n",
				ch->h_object, hits, lim);
		}

		/*
		 * r495 diagnostic (X/GL channel): the X driver's GR channel
		 * registers its USERD at a memdesc base that may be an FB
		 * offset or a BAR1 window. The driver's kickoff writes GP_PUT
		 * through its CPU mapping of that object; if the write landed
		 * in the emulated FB shadow, scanning for the USERD shape
		 * (GP_PUT in [1..entries] at +0x8c, GP_GET <= GP_PUT at +0x90,
		 * both nonzero somewhere in the 0x200 block) names the real
		 * offset. One-shot per channel, diagnostic only.
		 */
		if (gsp_sema_dbg && vgpu->bars[1].vaddr &&
		    svc_fb_shadow_size(vgpu) && ch->gpfifo_entries <= 0x20000) {
			u64 lim = min_t(u64, svc_fb_shadow_size(vgpu), 0x20000000ULL);
			u64 off;
			int hits = 0;

			for (off = 0; off + 0xa0 <= lim && hits < 8;
			     off += 0x200) {
				u32 hp, hg;

				memcpy(&hp, vgpu->bars[1].vaddr + off + 0x8c, 4);
				memcpy(&hg, vgpu->bars[1].vaddr + off + 0x90, 4);
				if (!hp || hp > ch->gpfifo_entries || hg > hp)
					continue;
				pr_info("sema-chan:   userd scan hit off=0x%llx put=%u get=%u (blk %08x %08x %08x %08x)\n",
					off, hp, hg,
					*(u32 *)(vgpu->bars[1].vaddr + off + 0x80),
					*(u32 *)(vgpu->bars[1].vaddr + off + 0x84),
					*(u32 *)(vgpu->bars[1].vaddr + off + 0x88),
					*(u32 *)(vgpu->bars[1].vaddr + off + 0x94));
				hits++;
			}
			pr_info("sema-chan:   userd scan done h=0x%x hits=%d (lim 0x%llx)\n",
				ch->h_object, hits, lim);
		}
	}

	/*
	 * r496b: guest-RAM content scan for the ring (see the gr_ram_cursor
	 * field comment). The driver's kickoff writes GPFIFO entries whose
	 * pushbuffer VAs sit just BELOW the ring VA in the same allocation
	 * (main pushbuffer first, GPFIFO after - nvidia-push-priv.h): entry0
	 * in (ring_va - 0x100000, ring_va), entry1 above entry0 and up to
	 * ring_va + 0x100000 (the progress tracker). A page whose first two
	 * 8-byte words both name such VAs with sane lengths is the ring; pin
	 * it (validated) and its allocation window (guesses) so the ring
	 * entry and pushbuffer reads resolve. Sliced so the service thread
	 * stays responsive; gives up per channel after
	 * SVC_GR_RAM_PASS_MAX slices.
	 */
	if (ch->gr_ram_passes < SVC_GR_RAM_PASS_MAX &&
	    !test_bit(ch->gr_index, &svc_gr_ring_done)) {
		u64 hit_pa = 0;

		if (svc_gr_ram_ring_scan(vgpu, ch, &hit_pa)) {
			/*
			 * Pin ONLY the content-validated ring page (validated,
			 * not a window guess). The pushbuffer pages and the
			 * tracker push of this client resolve through the VAS
			 * page directory registered from COPY_SERVER_PDES
			 * (r496g) - the surface is NONCONTIGUOUS, so a linear
			 * window guess is wrong for them and, being a
			 * pin_lookup_any hit, would shadow the correct walk in
			 * svc_lookup_trusted (observed r502: the tracker push
			 * read zeros through the wrong window page and the
			 * driver's DMA poll never completed).
			 */
			svc_pin_store(ch->gpfifo_va, hit_pa,
				      SVC_APERTURE_SYS);
			svc_lat_store(ch->gpfifo_va, hit_pa,
				      SVC_APERTURE_SYS);
			ch->gr_ram_logged = true;
			ch->gr_ram_ring = true;
			set_bit(ch->gr_index, &svc_gr_ring_done);
			svc_ring_n++;
			/*
			 * r496j: with the ring content-validated, verify the
			 * parked COPY_SERVER_PDES candidates against it and
			 * register the directory that reproduces the ring's
			 * PA; its walk then resolves the client's other VAs
			 * (pushbuffer pages, the progress semaphore the
			 * driver polls). r496f's blind vidmem sweep stays as
			 * a fallback for directories the control never
			 * published.
			 */
			svc_vas_candidates_verify(vgpu, ch->gpfifo_va,
						  hit_pa);
			svc_xvas_pdb_discover(vgpu, ch->gpfifo_va, hit_pa);
			/*
			 * Persist the latch immediately: a later stalled
			 * path in this pass may `continue` past the
			 * end-of-pass write-back, and the next pass's
			 * snapshot must carry gr_ram_ring (the zero-NOP
			 * exception and the no-capture-hold skip key on
			 * it).
			 */
			{
				unsigned long flags2;
				int i2;

				spin_lock_irqsave(&svc.chan_lock, flags2);
				for (i2 = 0; i2 < SVC_MAX_CHANNELS; i2++)
					if (svc.chan[i2].valid &&
					    svc.chan[i2].vgpu == vgpu &&
					    svc.chan[i2].h_object ==
						ch->h_object) {
						svc.chan[i2].gr_ram_ring = true;
						svc.chan[i2].gr_ram_logged = true;
						break;
					}
				spin_unlock_irqrestore(&svc.chan_lock, flags2);
			}
			pr_info("sema-chan: GR ring h=0x%x rank=%u found by RAM content scan va=0x%llx -> pa=0x%llx (allocation window pinned; entry/push reads resolve through it)\n",
				ch->h_object, ch->gr_index, ch->gpfifo_va,
				hit_pa);
			return;
		}
	}
}

static void svc_ring_autopin(struct nv_vgpu_device *vgpu,
			     struct svc_channel *ch)
{
	u64 pa = 0, va = 0;
	int ap = SVC_APERTURE_SYS;	u8 e[SVC_GPFIFO_ENTRY_SIZE];
	u32 e0, e1, len;

	if (!ch->engine_type) {
		svc_gr_ring_autopin(vgpu, ch);
		return;
	}
	if (ch->ce_index >= 32)
		return;
	if (test_bit(ch->ce_index, &svc_ring_done))
		return;
	if (!svc_pin_lookup_any(ch->gpfifo_va, &pa, &ap)) {
		set_bit(ch->ce_index, &svc_ring_done);
		svc_ring_n++;
		return;
	}

	pa = SVC_CE_RING_FB_BASE + SVC_CE_RING_FB_STRIDE * ch->ce_index;
	if (svc_read_ap(vgpu, pa, SVC_APERTURE_FB, e, sizeof(e)))
		return;
	memcpy(&e0, e, 4);
	memcpy(&e1, e + 4, 4);
	va = ((u64)(e1 & 0xff) << 32) | (u64)(e0 & 0xfffffffc);
	len = ((e1 >> 10) & 0x1fffff) << 2;
	if ((va & 0xfffff) || va < SEMA_VA_LO || va >= SEMA_VA_HI ||
	    len < 4 || len > 0x10000)
		return;

	svc_pin_store(ch->gpfifo_va, pa, SVC_APERTURE_FB);
	svc_lat_store(ch->gpfifo_va, pa, SVC_APERTURE_FB);
	set_bit(ch->ce_index, &svc_ring_done);
	svc_ring_n++;
	pr_info("sema-chan: auto-pinned ring h=0x%x rank=%u va=0x%llx -> fb 0x%llx (entry0 va=0x%llx len=%u)\n",
		ch->h_object, ch->ce_index, ch->gpfifo_va, pa, va, len);
}

/*
 * Pair a channel's push buffer with its base page: the ring's first entry
 * carries the push-buffer VA, the base page was found by content and its
 * release names the channel's slot (4 bytes per rank).
 */
static void svc_pb_pair(struct nv_vgpu_device *vgpu, struct svc_channel *ch)
{
	u64 hit_pa = 0, va = 0;
	u32 len = 0, i, hit_i = 0, want, off;

	if (!ch->engine_type || ch->ce_index >= 32)
		return;
	if (test_bit(ch->ce_index, &svc_pb_done))
		return;
	want = 4 * ch->ce_index;
	for (i = 0; i < svc_pb_n; i++)
		if (svc_pb[i].slot == want) {
			hit_pa = svc_pb[i].pa_page;
			hit_i = i;
			break;
		}
	if (!hit_pa)
		return;
	if (svc_chan_entry0(vgpu, ch, &va, &len))
		return;
	if ((va & 0xfffff) || va < SEMA_VA_LO || va >= SEMA_VA_HI ||
	    len < 4 || len > 0x10000)
		return;

	/*
	 * Install the window mapping as tagged *guesses*: only the base page
	 * was paired against real content (svc_chan_entry0 read the first
	 * push there). The rest of the 1 MB window is NOT assumed physically
	 * contiguous - a push may cross into a page whose PA is not
	 * base+N*0x1000 (observed: a push at window offset 0xf58 whose
	 * continuation page lived one page *below* the base). Push reads
	 * skip these guesses and resolve each page on its own
	 * (svc_read_va_push), using this window mapping only as a last-resort
	 * fallback; every other consumer still sees the pins as before.
	 */
	for (off = 0; off < 0x100000; off += SEMA_PAGE_SIZE) {
		svc_pin_store_win(va + off, hit_pa + off, SVC_APERTURE_SYS);
		svc_lat_store(va + off, hit_pa + off, SVC_APERTURE_SYS);
		svc_mark_hot(hit_pa + off);
	}
	svc_pb[hit_i].va = va;
	set_bit(ch->ce_index, &svc_pb_done);
	/* m177c: the base page was content-read (svc_chan_entry0) - a
	 * verified UVM-space sample for the ring-space directory. */
	svc_pd_ring_note(va, hit_pa);

	/*
	 * The pinned pairs are verified samples of UVM's own page directory;
	 * the next discovery call sees the grown sample set as fresh evidence
	 * and re-runs the scan (svc_pd_discover's attempt/evidence gates keep
	 * that bounded), so the walk can translate the parts of the pool no
	 * base page describes. On the old one-shot latch this pairing was the
	 * only re-arm; the retryable discovery no longer needs it.
	 */

	pr_info("sema-svc: push-buffer pinned h=0x%x rank=%u slot=%u va=0x%llx -> pa=0x%llx (first push len=%u)\n",
		ch->h_object, ch->ce_index, want, va, hit_pa, len);
}

/*
 * Match one buffer for this channel's pool-semaphore release group and append
 * candidate pin bases. The group is:
 *   +0x00 SET_SEMAPHORE_A header (0x20038090, count 3, subch 4)
 *   +0x04 hi == 1
 *   +0x08 lo & 0xfff == this channel's pool slot
 *   +0x0c payload (any small value; the tracked expectation can lag)
 *   +0x10 LAUNCH_DMA semaphore-release follower (transfer none)
 * Candidates are the page the group sits in (correct when the push starts in
 * that page, e.g. a stale release push) and the pages implied by treating the
 * group as the end of this entry's push, walking back a page at a time so a
 * trailing method run after the release does not defeat the guess. Returns the
 * updated candidate count.
 */
static u32 svc_rescue_match_buf(const u8 *buf, u32 len, u64 base_pa, u32 slot,
				u32 want_payload, u64 entry_va, u64 entry_len,
				u64 *cand, u64 *cand_va, u32 ncand, u32 *maxp)
{
	u32 o;

	for (o = 0; o + 24 <= len && ncand < SVC_MBUF_MAX; o += 4) {
		u32 hdr, hi, lo, payload, w5, v5;
		u64 rel_pa, d;

		memcpy(&hdr, buf + o, 4);
		if (hdr != 0x20038090u)
			continue;
		memcpy(&hi, buf + o + 4, 4);
		if (hi != 1)
			continue;
		memcpy(&lo, buf + o + 8, 4);
		if ((lo & 0xfff) != slot)
			continue;
		memcpy(&payload, buf + o + 12, 4);
		if (!payload || payload >= (1u << 24))
			continue;
		/*
		 * Record the highest payload this channel's slot shows in
		 * RAM (regardless of whether it is this entry's release):
		 * the real push watermark, used to re-sync an expectation
		 * that fakes have pushed ahead of the content.
		 */
		if (maxp && payload > *maxp)
			*maxp = payload;
		/*
		 * When the channel's next expected release payload is known
		 * (learned from the pool), require it exactly: a recycled or
		 * stale copy of an older push for the same channel rank has a
		 * lower payload and must not be pinned as this entry's page
		 * (observed: the second push of a channel re-pinned to the
		 * page of its first push, so the real push was never read).
		 */
		if (want_payload && payload != want_payload) {
			/*
			 * Near-miss observability: a group with this channel's
			 * slot but a different payload means content for the
			 * rank exists in RAM; the distance from `want` tells
			 * whether the expectation drifted (payloads ahead of
			 * want were faked) or the content is stale/other.
			 * Bounded to 16 lines per boot.
			 */
			static u32 near_log;

			if (gsp_sema_dbg && near_log < 32 &&
			    time_before(jiffies, svc.op_trace_until)) {
				near_log++;
				pr_info("sema-rescue: payload near-miss slot=%u want=%u got=%u (delta=%d)\n",
					slot, want_payload, payload,
					(int)payload - (int)want_payload);
			}
			continue;
		}
		memcpy(&w5, buf + o + 16, 4);
		memcpy(&v5, buf + o + 20, 4);
		if ((w5 >> 29) != 1 || ((w5 >> 13) & 0x7) != 4 ||
		    ((w5 & 0x1fff) << 2) != 0x300 ||
		    (v5 & 0x3) != 0)
			continue;

		/*
		 * The mapping is page-granular: the physical page holding the
		 * release group backs the VA page holding the group
		 * (entry_va + entry_len - 24), and every earlier candidate is
		 * the same page distance back in VA. Without this, a push
		 * crossing into a non-contiguous page was validated against
		 * the entry's *first* VA page and always rejected (observed:
		 * continuation page of 0x120000f58 really at 0x1033c9000,
		 * candidates pinned at the entry page instead).
		 */
		rel_pa = base_pa + o;
		{
			u64 group_pa = rel_pa & ~(u64)(SEMA_PAGE_SIZE - 1);
			u64 group_va = entry_va + (entry_len >= 24 ?
						  entry_len - 24 : 0);

			cand[ncand] = group_pa;
			if (cand_va)
				cand_va[ncand] = group_va &
						 ~(u64)(SEMA_PAGE_SIZE - 1);
			ncand++;
			for (d = entry_len >= 24 ? entry_len - 24 : 0;
			     d > 0 && ncand < SVC_MBUF_MAX;
			     d -= SEMA_PAGE_SIZE) {
				u64 s = (rel_pa - d) &
					~(u64)(SEMA_PAGE_SIZE - 1);

				if (s == cand[ncand - 1])
					continue;
				cand[ncand] = s;
				if (cand_va)
					cand_va[ncand] =
						(group_va &
						 ~(u64)(SEMA_PAGE_SIZE - 1)) -
						(group_pa - s);
				ncand++;
			}
		}
	}
	return ncand;
}

/*
 * Full method-stream parse: every word run must be a valid INC_METHOD header
 * covering the entire buffer, nothing left over. Real pushes satisfy this by
 * construction; arbitrary data (firmware pages, page tables, allocator free
 * lists) practically never does - a false candidate must pass this test for
 * the whole push, not just for its first header.
 */
static bool svc_stream_full_ok(const u8 *buf, u32 len)
{
	return svc_stream_parse(buf, len);
}

/*
 * Does the read-back push carry the release this channel's entry should?
 * When the expected payload is known it must appear verbatim; a recycled or
 * stale page otherwise validates as a method stream but belongs to a previous
 * push (observed: the second push of a channel accepted its own first push's
 * page, whose release payload was one behind).
 */
static bool svc_rescue_payload_ok(u32 slot, u32 want, const u8 *buf, u32 len)
{
	u64 dummy[SVC_MBUF_MAX];

	return svc_rescue_match_buf(buf, len, 0, slot, want, 0, len,
				    dummy, NULL, 0, NULL) > 0;
}

/*
 * Verify a candidate page as the translation of one VA page of the entry's
 * push. The whole push is assembled by *direct physical reads*: the
 * candidate's VA page reads from cand_pa, every other page through the
 * existing trusted translations. Nothing is written to the pin table until
 * the assembled push parses as a complete method stream and carries the
 * expected release, so a rejected candidate cannot poison the very pages it
 * was tried for (observed: failed rescue attempts overwrote previously
 * validated pins with window guesses, turning readable pool pages into
 * zeros and cascading stalls). On success the candidate is pinned. Returns 0
 * on success, -ENOENT on validation failure.
 */
static int svc_rescue_try(struct nv_vgpu_device *vgpu, struct svc_channel *ch,
			  u64 entry_va, u32 entry_len, u64 cand_pa,
			  u64 cand_va_page, u32 cand_i, u32 ncand)
{
	u8 *full;
	u32 off = 0;
	int rc = 0;

	full = kmalloc(entry_len, GFP_KERNEL);
	if (!full)
		return -ENOMEM;
	while (off < entry_len) {
		u64 va = entry_va + off;
		size_t chunk = min_t(size_t, entry_len - off,
				     SEMA_PAGE_SIZE -
				     (va & (SEMA_PAGE_SIZE - 1)));
		u64 pa;
		int ap = SVC_APERTURE_SYS;

		if ((va & ~(u64)(SEMA_PAGE_SIZE - 1)) == cand_va_page) {
			pa = (cand_pa & ~(u64)(SEMA_PAGE_SIZE - 1)) |
			     (va & (SEMA_PAGE_SIZE - 1));
		} else if (svc_lookup_trusted(vgpu, va, &pa, &ap)) {
			rc = -ENOENT;
			break;
		}
		if (svc_read_ap(vgpu, pa,
				ap == SVC_APERTURE_FB ? SVC_APERTURE_FB :
							SVC_APERTURE_SYS,
				full + off, chunk)) {
			rc = -EIO;
			break;
		}
		off += chunk;
	}
	if (!rc && svc_stream_full_ok(full, entry_len) &&
	    svc_rescue_payload_ok(4 * ch->ce_index,
				  ch->expected_sem_payload, full,
				  entry_len)) {
		svc_pin_store(cand_va_page, cand_pa, SVC_APERTURE_SYS);
		svc_lat_store(cand_va_page, cand_pa, SVC_APERTURE_SYS);
		/*
		 * m150: a content-validated page is stronger evidence than an
		 * unverified host injection. Replace the injected pair so a
		 * wrong injection (e.g. an off-by-one watcher pin) cannot
		 * shadow the validated page on the next read and re-run this
		 * rescue per pass (the second-session rescue crawl).
		 */
		svc_ipin_store(cand_va_page, cand_pa, SVC_APERTURE_SYS);
		svc_mark_hot(cand_pa);
		pr_info("sema-svc: content rescue ch=0x%x rank=%u slot=%u entry_va=0x%llx len=%u want=%u -> pa=0x%llx va_page=0x%llx (cand %u/%u)\n",
			ch->h_object, ch->ce_index, 4 * ch->ce_index, entry_va,
			entry_len, ch->expected_sem_payload, cand_pa,
			cand_va_page, cand_i + 1, ncand);
		rc = 0;
	} else if (gsp_sema_dbg && svc.rescue_rej_log < 32) {
		u32 w0 = 0, craw = 0;
		u64 ipa = 0;
		int iap = SVC_APERTURE_SYS;
		bool have_ipin;

		svc.rescue_rej_log++;
		if (!rc && entry_len >= 4)
			memcpy(&w0, full, 4);
		svc_read(vgpu, (cand_pa & ~(u64)(SEMA_PAGE_SIZE - 1)) |
			       (entry_va & (SEMA_PAGE_SIZE - 1)),
			 &craw, sizeof(craw));
		have_ipin = !svc_ipin_lookup(entry_va, &ipa, &iap);
		pr_info("sema-svc: rescue reject cand=0x%llx va=0x%llx va_page=0x%llx read_rc=%d w0=0x%08x cand_first=0x%08x ipin=%d ipa=0x%llx want=%u\n",
			cand_pa, entry_va, cand_va_page, rc, w0, craw,
			have_ipin ? 1 : 0, ipa, ch->expected_sem_payload);
		rc = -ENOENT;
	}
	kfree(full);
	return rc;
}

/*
 * Multi-page content rescue run (ISSUE-0001 durable direction).
 *
 * svc_rescue_try() substitutes exactly one candidate page and requires every
 * other page of the entry to resolve through svc_lookup_trusted(). For a
 * multi-page push whose pages have no translations yet that precondition can
 * never hold: the stalled-boot class reads the CE entry at va=0x120021db8
 * (len=12816, four pages, release #39 at the last page) through a window
 * guess that is wrong for the entry page while the three continuation pages
 * are missing from every trusted source; the content scan finds the
 * release-group page (the matcher's candidate) but every single-substitution
 * candidate is rejected because the untranslated pages are exactly the ones
 * that need a candidate. The userspace pin stream was the only supplier of
 * those translations (SA-STALL 3.2/3.4; 17-host-m84-r1.txt:841-842).
 *
 * A pushbuffer allocation is physically contiguous, so once content has
 * anchored ONE page of the entry, the remaining pages sit at the same signed
 * page delta from the anchor in one of the two directions. Observed both
 * directions in the evidence: rank-2's consecutive release pages descend by
 * 0x1000 per VA page ascending (17-host-m84-r1.txt:3-13: 0x1232b8000 ->
 * 0x1232b7000 -> ... -> 0x1232b0000), i.e. dir=-1; other boots pair the
 * window base forward (svc_pb_pair's convention), i.e. dir=+1. Try both:
 *   dir=+1: VA page anchor_va + k*PAGE  -> PA anchor_pa + k*PAGE
 *   dir=-1: VA page anchor_va + k*PAGE  -> PA anchor_pa - k*PAGE
 * Read every page of the entry directly from the candidate PAs, validate the
 * assembled buffer exactly as svc_rescue_try() does (full method-stream parse
 * + this channel's exact next release), and only then pin every page of the
 * run. A failed direction writes nothing, so a wrong anchor or direction
 * cannot poison the pin table; a passed validation is content proof for
 * every page, strictly stronger than the watcher pin it replaces.
 *
 * Bounded: entry_len <= SVC_PUSH_MAX, at most SVC_RESCUE_RUN_MAX pages
 * (128 KB pushes fit), one direct read per page. Service-thread only.
 */
#define SVC_RESCUE_RUN_MAX	32	/* pages one rescue run may pin */

static int svc_rescue_run_try(struct nv_vgpu_device *vgpu,
			      struct svc_channel *ch, u64 entry_va,
			      u32 entry_len, u64 anchor_pa,
			      u64 anchor_va_page, int dir)
{
	u64 pin_va[SVC_RESCUE_RUN_MAX];
	u64 pin_pa[SVC_RESCUE_RUN_MAX];
	u8 *full;
	u32 npages = 0, off = 0;
	int rc = 0;

	if (!entry_len || (dir != 1 && dir != -1))
		return -EINVAL;

	full = kmalloc(entry_len, GFP_KERNEL);
	if (!full)
		return -ENOMEM;

	while (off < entry_len) {
		u64 va = entry_va + off;
		u64 va_page = va & ~(u64)(SEMA_PAGE_SIZE - 1);
		size_t chunk = min_t(size_t, entry_len - off,
				     SEMA_PAGE_SIZE - (va & (SEMA_PAGE_SIZE - 1)));
		s64 delta = (s64)(va_page - anchor_va_page) * dir;
		u64 pa;

		if (npages >= SVC_RESCUE_RUN_MAX) {
			rc = -E2BIG;
			break;
		}
		if (delta < 0 && (u64)(-delta) > anchor_pa) {
			rc = -EINVAL;
			break;
		}
		pa = (u64)((s64)anchor_pa + delta);
		if (pa + SEMA_PAGE_SIZE > SEMA_PA_MAX) {
			rc = -EINVAL;
			break;
		}
		if (svc_read(vgpu, pa | (va & (SEMA_PAGE_SIZE - 1)),
			     full + off, chunk)) {
			rc = -EIO;
			break;
		}
		pin_va[npages] = va_page;
		pin_pa[npages] = pa;
		npages++;
		off += chunk;
	}

	if (!rc && svc_stream_full_ok(full, entry_len) &&
	    svc_rescue_payload_ok(4 * ch->ce_index, ch->expected_sem_payload,
				  full, entry_len)) {
		u32 i;

		for (i = 0; i < npages; i++) {
			svc_pin_store(pin_va[i], pin_pa[i], SVC_APERTURE_SYS);
			svc_lat_store(pin_va[i], pin_pa[i], SVC_APERTURE_SYS);
			/*
			 * m150: see svc_rescue_try - validated pages replace
			 * a wrong injection so the rescue is paid once, not
			 * on every rewind pass.
			 */
			svc_ipin_store(pin_va[i], pin_pa[i], SVC_APERTURE_SYS);
			svc_mark_hot(pin_pa[i]);
		}
		svc.resc_run++;
		pr_info("sema-svc: content rescue run ch=0x%x rank=%u entry_va=0x%llx len=%u want=%u dir=%d anchor=0x%llx pages=%u (pinned from content)\n",
			ch->h_object, ch->ce_index, entry_va, entry_len,
			ch->expected_sem_payload, dir, anchor_pa, npages);
		rc = 0;
	} else if (!rc) {
		rc = -ENOENT;
	}
	kfree(full);
	return rc;
}

/*
 * STALLFREE: wall-clock cap for one content-rescue scan range. The scan is
 * bounded by the guest-RAM range, not by time: the full fallback walks up to
 * 6 GB in 4 KB vfio reads, and under a pin storm / leftover crashed client's
 * churn that walk can run for tens of seconds on the service thread,
 * delaying every channel (GR launches included). Green scans answer from the
 * hot set or the near window in milliseconds, so a 3 s cap never fires on a
 * healthy boot; when it does fire the entry falls through its existing grace
 * path (hold, then consume with the software release) instead of pinning the
 * whole pump.
 */
#define SVC_RESCUE_SCAN_MAX_MS	3000u

/*
 * Scan a guest-RAM range descending for a page that validates as this entry's
 * push (method stream + expected release payload), pinning it and returning 0
 * on the first hit. `hi` and `lo` are inclusive chunk start addresses.
 */
static int svc_rescue_scan_range(struct nv_vgpu_device *vgpu,
				 struct svc_channel *ch, u64 entry_va,
				 u32 entry_len, u32 slot,
				 u64 hi, u64 lo, u8 *buf, u64 *cand,
				 u64 *cand_va)
{
	u64 gpa = hi;
	unsigned long t0 = jiffies;
	unsigned long deadline =
		t0 + msecs_to_jiffies(SVC_RESCUE_SCAN_MAX_MS);
	u32 total = 0;
	u64 bytes = 0;

	for (;;) {
		if (time_after_eq(jiffies, deadline)) {
			svc_rescue_scan_capped++;
			if (svc_rescue_scan_capped <= 8)
				pr_warn("sema-svc: RESCUE-SCAN-CAP h=0x%x va=0x%llx [0x%llx..0x%llx] %llu MB in %u ms (capped; entry keeps its grace path)\n",
					ch->h_object, entry_va, hi, lo,
					bytes >> 20, SVC_RESCUE_SCAN_MAX_MS);
			break;
		}
		if (!svc_read(vgpu, gpa, buf, SVC_SCAN_CHUNK)) {
			u32 ncand, n;

			bytes += SVC_SCAN_CHUNK;
			ncand = svc_rescue_match_buf(buf, SVC_SCAN_CHUNK, gpa,
						     slot,
						     ch->expected_sem_payload,
						     entry_va, entry_len,
						     cand, cand_va, 0,
						     &ch->content_max);
			total += ncand;
			for (n = 0; n < ncand; n++) {
				/*
				 * Run first: when the entry spans pages with
				 * no translations yet, only the multi-page
				 * assembly can validate the candidate (see
				 * svc_rescue_run_try); the single-page try
				 * below stays as the fallback for entries
				 * whose other pages are already trusted.
				 */
				if (!svc_rescue_run_try(vgpu, ch, entry_va,
							entry_len, cand[n],
							cand_va[n], 1) ||
				    !svc_rescue_run_try(vgpu, ch, entry_va,
							entry_len, cand[n],
							cand_va[n], -1))
					return 0;
				if (!svc_rescue_try(vgpu, ch, entry_va,
						    entry_len, cand[n],
						    cand_va[n], n, ncand))
					return 0;
			}
		}
		if (gpa <= lo)
			break;
		gpa = (gpa - lo > SVC_SCAN_CHUNK) ?
			gpa - SVC_SCAN_CHUNK : lo;
	}
	if (gsp_sema_dbg)
		pr_info("sema-svc: rescue scan h=0x%x va=0x%llx [0x%llx..0x%llx] cand=%u %llu MB %u ms\n",
			ch->h_object, entry_va, hi, lo, total, bytes >> 20,
			jiffies_to_msecs(jiffies - t0));
	return -ENOENT;
}

/*
 * Content rescue for unmapped push-buffer pool VAs.
 * When the pump encounters a GPFIFO entry whose push-buffer VA is not in the
 * VA->PA map, we scan guest RAM for a page containing a push whose semaphore
 * release matches this channel's tracking semaphore (slot = 4 * ce_index) and
 * the expected next payload. If found, we pin the entire 1 MB push-buffer slot
 * at the entry VA so the pump can execute the push.
 */
static int svc_rescue_push_page(struct nv_vgpu_device *vgpu,
				struct svc_channel *ch, u64 entry_va, u32 entry_len)
{
	u8 *buf;
	u64 gpa;
	u32 slot = 4 * ch->ce_index;
	u64 cand[SVC_MBUF_MAX], cand_va[SVC_MBUF_MAX];
	u32 ncand = 0, i;

	/*
	 * The matcher needs only the channel rank (slot) and the release-push
	 * shape; it does NOT need the pool semaphore translation that
	 * expected_sem_payload is learned from. Requiring the learned payload
	 * here made an unreadable first push fail instantly when the pool page
	 * was still untranslated (observed: entry consumed after two -ENOENT
	 * "rescues" 40 ms apart, release lost, client waits forever). Let the
	 * content scan run in that case: a validated candidate pins the push
	 * page, the pump re-reads the entry and applies/queues the release.
	 */
	if (!ch->engine_type || ch->ce_index >= 32)
		return -ENOENT;
	if (entry_va < SEMA_VA_LO || entry_va >= SEMA_VA_HI)
		return -EINVAL;

	/*
	 * Fast path: once a channel's push-buffer window base is verified
	 * (svc_pb_pair pinned it from the first push), a later entry's page
	 * sits at the same window-relative offset in guest RAM. Validate the
	 * candidate by content (method stream + this entry's release payload)
	 * before pinning - a recycled or non-contiguous window must not be
	 * trusted blindly.
	 */
	for (i = 0; i < svc_pb_n; i++) {
		u64 cand_pa;

		if (svc_pb[i].slot != slot || !svc_pb[i].va ||
		    entry_va < svc_pb[i].va)
			continue;
		cand_pa = svc_pb[i].pa_page + (entry_va - svc_pb[i].va);
		/*
		 * The window base is guest-truth only for its first page; a
		 * multi-page entry may continue in either physical direction
		 * (observed both). Try the whole run first: it pins every page
		 * from content and needs no pre-existing translations, which
		 * the single-page try below does.
		 */
		if (!svc_rescue_run_try(vgpu, ch, entry_va, entry_len,
					cand_pa & ~(u64)(SEMA_PAGE_SIZE - 1),
					entry_va & ~(u64)(SEMA_PAGE_SIZE - 1),
					1) ||
		    !svc_rescue_run_try(vgpu, ch, entry_va, entry_len,
					cand_pa & ~(u64)(SEMA_PAGE_SIZE - 1),
					entry_va & ~(u64)(SEMA_PAGE_SIZE - 1),
					-1))
			return 0;
		if (!svc_rescue_try(vgpu, ch, entry_va, entry_len, cand_pa,
				    entry_va & ~(u64)(SEMA_PAGE_SIZE - 1),
				    i, svc_pb_n))
			return 0;
	}

	buf = kmalloc(SEMA_PAGE_SIZE, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	/*
	 * Hot pages first: pushbuffer pages are recycled and this workload
	 * touches only a small working set, so the page holding a just-written
	 * push is almost always already marked hot. Scanning the hot set is
	 * milliseconds - the client's waits expire long before the multi-
	 * second full-RAM scan below can run, and that scan also competes
	 * with the targeted resolver and the sweeps for the service thread.
	 */
	{
		unsigned long h;

		for (h = find_next_bit(svc_hot, SEMA_HOT_PAGES, 0);
		     h < SEMA_HOT_PAGES;
		     h = find_next_bit(svc_hot, SEMA_HOT_PAGES, h + 1)) {
			u32 n;

			gpa = (u64)h << SEMA_PAGE_SHIFT;
			if (svc_read(vgpu, gpa, buf, SEMA_PAGE_SIZE))
				continue;
			ncand = svc_rescue_match_buf(buf, SEMA_PAGE_SIZE, gpa,
						     slot, ch->expected_sem_payload,
						     entry_va, entry_len, cand,
						     cand_va, 0,
						     &ch->content_max);
			for (n = 0; n < ncand; n++) {
				if (!svc_rescue_run_try(vgpu, ch, entry_va,
							entry_len, cand[n],
							cand_va[n], 1) ||
				    !svc_rescue_run_try(vgpu, ch, entry_va,
							entry_len, cand[n],
							cand_va[n], -1) ||
				    !svc_rescue_try(vgpu, ch, entry_va,
						    entry_len, cand[n],
						    cand_va[n], n, ncand)) {
					kfree(buf);
					return 0;
				}
			}
		}
	}

	/*
	 * The full-RAM targeted resolver (rm_mem record search) runs
	 * incrementally on lookups and can be busy for minutes on a 6 GB
	 * range; do not let it suppress the content rescue, which looks for
	 * the push bytes themselves and is the only path that can pin a push
	 * page fast. The 2 s rate limit below bounds the duplicate work.
	 */
	if (time_before(jiffies, ch->rescue_last + 2 * HZ)) {
		kfree(buf);
		return -EAGAIN;
	}
	ch->rescue_last = jiffies;

	kfree(buf);
	buf = kmalloc(SVC_SCAN_CHUNK, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	/*
	 * Near scan: a channel's push pages are allocated in the slab around
	 * its verified first-push page (observed ~350 MB away), while the
	 * entry's grace window rarely covers a full descending pass over the
	 * 6 GB range. Scan +/-512 MB around every known push-buffer base for
	 * this rank before the full-range fallback.
	 */
	for (i = 0; i < svc_pb_n; i++) {
		u64 hi, lo;

		if (svc_pb[i].slot != slot || !svc_pb[i].pa_page)
			continue;
		hi = ALIGN_DOWN(svc_pb[i].pa_page + (512ULL << 20),
				SVC_SCAN_CHUNK);
		lo = ALIGN(svc_pb[i].pa_page > (512ULL << 20) ?
			   svc_pb[i].pa_page - (512ULL << 20) :
			   (u64)SVC_SCAN_CHUNK, SVC_SCAN_CHUNK);
		if (hi > SEMA_PA_MAX - SVC_SCAN_CHUNK)
			hi = SEMA_PA_MAX - SVC_SCAN_CHUNK;
		if (lo <= hi &&
		    !svc_rescue_scan_range(vgpu, ch, entry_va, entry_len,
					   slot, hi, lo, buf, cand, cand_va)) {
			kfree(buf);
			return 0;
		}
	}

	/*
	 * Full-range fallback, descending from the top of the scanned range.
	 * The header is checked first so the inner loop is one compare for
	 * almost every offset; the remaining exact fields make false positives
	 * (the firmware-page matches of the old matcher) negligible. Each
	 * candidate is validated by pinning and reading the entry VA back; the
	 * first that parses as a push wins.
	 *
	 * Descending order matters for latency: the guest's work allocations
	 * (push buffers, page directories, semaphore pools) live in the high
	 * RAM block (observed 0x1054fe000..0x1221e050) while the entry's
	 * grace window is a few seconds - an ascending scan from 0 needs
	 * 4.4+ GB to reach them, a descending one finds them in the first
	 * few hundred MB.
	 */
	i = svc_rescue_scan_range(vgpu, ch, entry_va, entry_len, slot,
				  SEMA_PA_MAX - SVC_SCAN_CHUNK, 0, buf, cand,
				  cand_va);
	kfree(buf);
	if (!i)
		return 0;

	/*
	 * Content watermark re-sync. A fake release advances the
	 * expectation even when its write is only queued, so a burst of
	 * unreadable entries can push `expected` past every push the guest
	 * has actually written (observed: expected=67 while RAM's newest
	 * release for the slot was 53; the exact-payload matcher then
	 * rejects the real pages and the scan can never recover). The
	 * highest payload the scans saw for this slot is the real
	 * watermark: when it sits behind the expectation, re-sync down to
	 * watermark+1 so the next attempt demands the payload the guest's
	 * next push actually carries. Forward-only, never below the
	 * watermark.
	 *
	 * The drift a fake burst can create is small (the number of
	 * entries consumed while content was unreadable); a watermark
	 * far behind the expectation is old RAM content, not the push
	 * watermark, and must not drag the expectation back to it.
	 */
	if (ch->content_max && ch->content_max + 1 < ch->expected_sem_payload &&
	    ch->expected_sem_payload - ch->content_max <= 64) {
		u32 want = ch->content_max + 1;

		if (svc.resc_resync < 64)
			pr_info("sema-resync: h=0x%x rank=%u expected=%u -> %u (content watermark=%u)\n",
				ch->h_object, ch->ce_index,
				ch->expected_sem_payload, want,
				ch->content_max);
		svc.resc_resync++;
		ch->expected_sem_payload = want;
	}
	return -ENOENT;
}

/*
 * Try to read the current semaphore value from the pool for this channel,
 * so we can initialize expected_sem_payload to current + 1.
 */
static void svc_init_expected_payload(struct nv_vgpu_device *vgpu,
				      struct svc_channel *ch)
{
	/*
	 * The exact slot is the release VA this channel's last decoded push
	 * carried. Until one is decoded, the rank-derived VA is a guess (the
	 * UVM pool index is allocated in channel creation order, not by
	 * rank); it is only used to seed the expectation early. Once a push
	 * decodes, last_rel_va is the authoritative slot and the expectation
	 * (and the automatic recovery write) follows it.
	 */
	u64 pool_va;
	u64 pa = 0;
	int ap = SVC_APERTURE_SYS;
	u32 cur = 0;
	u32 want;

	/*
	 * Only CE channels own a UVM tracking-semaphore pool slot; a GR
	 * channel's completion signal is its per-channel counter. Deriving a
	 * pool VA for a GR channel and resolving it here used to start a
	 * targeted RAM scan per GR channel per pass, starving the pump.
	 */
	if (!ch->engine_type)
		return;

	pool_va = ch->last_rel_va ? ch->last_rel_va :
		  0x121000000ULL + 4ULL * ch->ce_index;

	/*
	 * The expectation is a hint, never a gate. A known exact slot may go
	 * through the verified pool resolver (injected pin -> validated cache
	 * -> walk -> targeted scan); a rank-derived guess uses the learned
	 * map only, so seeding an unknown slot can never launch a multi-
	 * hundred-millisecond RAM scan from the per-pass hot path.
	 */
	if (ch->last_rel_va) {
		if (svc_pool_pa_resolve(vgpu, ch->h_object, pool_va, &pa, &ap,
					NULL) &&
		    svc_lookup_trusted(vgpu, pool_va, &pa, &ap))
			return; /* pool page not mapped yet */
	} else if (svc_lookup_trusted(vgpu, pool_va, &pa, &ap)) {
		return; /* pool page not mapped yet */
	}

	if (svc_read_ap(vgpu, pa, ap == SVC_APERTURE_FB ? SVC_APERTURE_FB : SVC_APERTURE_SYS,
			&cur, sizeof(cur)))
		return;

	if (cur >= 0x100000)
		return;

	/*
	 * Track the pool value, do not freeze on the first readable sample. A
	 * release we deferred (no translation at decode time) can land after
	 * this ran and advanced the pool, leaving the expectation one behind;
	 * the next unreadable push is then matched against a stale payload and
	 * pins the wrong page (observed: the second push rescued to the first
	 * push's page because the pool read 0 before the deferred write).
	 * Recompute whenever the pool has advanced beyond our expectation.
	 */
	want = cur + 1;
	if (want <= ch->expected_sem_payload)
		return;
	ch->expected_sem_payload = want;
	if (gsp_sema_dbg && ch->logged_expected != cur) {
		ch->logged_expected = cur;
		pr_info("sema-svc: ch=0x%x rank=%u pool sem @0x%llx cur=%u -> expected=%u\n",
			ch->h_object, ch->ce_index, pool_va, cur,
			ch->expected_sem_payload);
	}
}

/*
 * Publish the channel's GPU completion counter the way the real GPU would:
 * store the channel's current GPFIFO put position into the counter's guest
 * PA. The client's tracker polls this u32 and completes when the value
 * reaches its target, so a channel whose pushes we cannot read (GR
 * context-init pushes) still advances the client. Registered by hand through
 * the sema_counter debug parameter until in-kernel derivation lands.
 */
static void svc_counter_publish(struct nv_vgpu_device *vgpu,
				struct svc_channel *ch, u32 put)
{
	u32 val;
	u32 cur = 0;
	/*
	 * STALL FIX (rank-3 completion-word pollution): the publish must
	 * target the channel's OWN completion word - the descending slot its
	 * pushes release, which the autoreg above registers and which the
	 * decoded releases write (release_pa). Writing the ring PUT into the
	 * ascending rank slot (F1/eea5ea93) made every channel's publish land
	 * in the paired rank (19-r)'s waited word: the busy ctx-init channel
	 * rank 16 (h=0x5c000059, PUT~94) overwrote rank 3's word 0x20400ffc0
	 * from 1 to 94 (`pub-adv h=0x5c000059 pa=...fc0 val=94 cur=1`), the
	 * rank-3 stream's own release (payload 1) was then forward-only-
	 * skipped, and its exact-value sync wait never completed (evtest3
	 * cudaStreamSynchronize(st[2]); victory_streams_events). release_pa
	 * is the push-named truth and wins when known; counter_pa stays the
	 * fallback for a channel whose pushes are unreadable.
	 */
	u64 pa = ch->release_pa ? ch->release_pa : ch->counter_pa;

	if (!pa)
		return;
	/*
	 * COMPLETION GATE (r205 mail/matmul regression): GP_PUT is the
	 * client's SUBMISSION position; the pump's last_get is its next
	 * unconsumed entry. While any submitted entry is outstanding
	 * (last_get != put) the pushes up to put have NOT all completed, so
	 * the put must never be published into the completion word: doing so
	 * short-circuits every client wait (r205 mail: rank-0's word jumped
	 * to the submitted 108 at last_get=104 - `pub-adv h=0x5c000019
	 * pa=...ff0 val=108 cur=104` - ~1 s before the engine ran
	 * `output retirement wait: 1/968 ... settled`, so the host's
	 * sub-put release payloads were then forward-only-skipped and the
	 * client read a stale buffer and failed; matmul's stage ordering
	 * broke the same way). Only the release applies deliver completions;
	 * this publish is the catch-up for entries the pump consumed WITHOUT
	 * a decoded release, so it may run solely when nothing is
	 * outstanding - the same equality the entry loop consumes to
	 * (wrap-safe for the 1024-entry rings).
	 */
	if (ch->last_get != put)
		return;
	svc.counter_pub_calls++;
	if (gsp_sema_dbg && !ch->engine_type &&
	    svc.counter_pub_dbg < 96) {
		svc.counter_pub_dbg++;
		pr_info("sema-chan: pub-info h=0x%x rank=%u pa=0x%llx put=%u last=%u\n",
			ch->h_object, ch->gr_index, pa, put,
			ch->counter_last);
	}
	svc_counter_flush_pending(vgpu, ch);

	/*
	 * mm2 (r207/r208 second-client hang): suppress the GR publish until
	 * the channel is proven to belong to the current session. During a
	 * fresh session's first pass the pump consumes the PREVIOUS
	 * session's residual ring; the completion gate above passes exactly
	 * then (the stale consumption satisfies last_get == put) and the
	 * residual put would land in the client's own completion word
	 * (release_pa). The fresh client's UVM then sees a far-forward
	 * payload followed by its real release sequence - a downward
	 * observation larger than UVM_GPU_SEMAPHORE_MAX_JUMP that corrupts
	 * the tracking counter and wedges the session's first waits (r207
	 * victory_matmul: 1 GR push per channel, zero forwards, 242 s).
	 * gr_pub_armed is set at the fresh-put-drop rewind (session switch
	 * proven) or when a GR channel is seen with put <= 1 (pristine
	 * ring, nothing stale to mispublish); a live mid-stream discovery
	 * (put high, never dropping) loses only this catch-up publish,
	 * which the release applies already cover.
	 */
	if (!ch->engine_type && !ch->gr_pub_armed)
		return;

	val = put;
	/*
	 * r471: never advance the guest's completion word past a push whose
	 * content was still unwritten when its entry was consumed. The
	 * clamp position is the lowest all-zero GR slot (gr_bad_put = slot
	 * + 1; 0 = none). Without it the publish can satisfy a D2H wait
	 * before its copy ran and the client drains a reused staging buffer
	 * holding the previous copy's bytes (streams_events h_c[2] = c0).
	 * The clamp heals when the rewinds re-read the slot with real
	 * content; the real completions still arrive through the decoded
	 * releases.
	 */
	if (!ch->engine_type && ch->gr_bad_put && val >= ch->gr_bad_put) {
		val = ch->gr_bad_put - 1;
		if (gsp_sema_dbg && svc.counter_pub_dbg < 96) {
			svc.counter_pub_dbg++;
			pr_info("sema-diag: pub-clamp h=0x%x pa=0x%llx val=%u (bad=%u) cur=%u\n",
				ch->h_object, pa, val, ch->gr_bad_put, cur);
		}
	}
	if (val == ch->counter_last)
		return;
	/*
	 * A decoded release (svc_counter_release_apply) may already have
	 * advanced the slot past the put position the client last submitted;
	 * the client polls this u32, so never write it backwards.
	 */
	if (svc_read_ap(vgpu, pa, SVC_APERTURE_SYS, &cur, sizeof(cur)))
		return;
	if (val <= cur) {
		if (cur > ch->counter_last)
			ch->counter_last = cur;
		return;
	}
	/*
	 * C5 (GAP-1 H4 secondary): the put-based publish is about to advance
	 * the same word the decoded releases target; a pre-advance here can
	 * make a later absolute release a silent skip. Witness every advance.
	 */
	if (gsp_sema_dbg)
		pr_info("sema-diag: pub-adv h=0x%x pa=0x%llx val=%u cur=%u last=%u\n",
			ch->h_object, pa, val, cur,
			ch->counter_last);
	{
		int wrc = svc_write_ap(vgpu, pa, SVC_APERTURE_SYS,
				       &val, sizeof(val));
		if (wrc) {
			if (gsp_sema_dbg && svc.pend_dbg_log < 1024) {
				svc.pend_dbg_log++;
				pr_info("sema-diag: pub-adv-wrc h=0x%x pa=0x%llx val=%u wrc=%d (write did not land)\n",
					ch->h_object, pa, val, wrc);
			}
			return;
		}
	}
	ch->counter_last = val;
	ch->counter_gen = svc_sess_gen;
	if (gsp_sema_dbg && svc.counter_pub_dbg < 48) {
		svc.counter_pub_dbg++;
		pr_info("sema-chan: counter publish h=0x%x pa=0x%llx val=%u (was %u)\n",
			ch->h_object, pa, val, cur);
	}
}

/*
 * Acknowledge a CE tracking-semaphore release without reading the push that
 * carried it: write the expected payload into the exact semaphore slot the
 * channel last released to. That slot is push/CE-side evidence: the decoded
 * release VA itself (uvm_channel_tracking_semaphore_get_gpu_va() =
 * pool-page GPU VA + semaphore->index * 4; gsp_sema_service.c pool-wr lines
 * show one slot per CE channel). The pool index is allocated by UVM in
 * channel creation order and does NOT generally match the channel rank, so
 * the rank-derived VA (`0x121000000 + 4*ce_index`) is a guess: it is only
 * used when the operator explicitly asked for it via gsp_sema_fake_rel /
 * gsp_sema_rel_recover. The automatic recovery path (no module parameter)
 * requires the decoded VA and never writes into an unproven slot.
 *
 * Returns false only when there is no exact slot to fall back on at all
 * (no decoded release VA and no operator-selected rank guess). A known
 * slot is always acknowledged: when its page is not translatable the
 * expected write is queued for the pending-release retry pass, the
 * expectation still advances and the caller consumes the GPFIFO entry.
 * A missing translation must never hold/starve the channel.
 */
static bool svc_fake_release(struct nv_vgpu_device *vgpu, struct svc_channel *ch)
{
	u64 pool_va;
	u64 spa = 0;
	int sap = SVC_APERTURE_SYS;
	u32 scur = 0;
	u32 deliver;
	bool have_pa = true;
	bool delivered = false;

	if (!ch->engine_type || !ch->expected_sem_payload)
		return false;

	pool_va = ch->last_rel_va;
	if (!pool_va) {
		if (!gsp_sema_fake_rel && !gsp_sema_rel_recover)
			return false;
		pool_va = 0x121000000ULL + 4ULL * ch->ce_index;
	}
	deliver = ch->expected_sem_payload;

	/*
	 * The release can only be delivered when the pool page translates.
	 * svc_pool_pa_resolve() is the verified resolver (injected pin ->
	 * read-back-validated cache -> walk -> targeted rm_mem record with
	 * read-back); a translated page is still read at the exact release
	 * offset before the write. Failure here is not fatal: the exact slot
	 * is known, so the write is queued and the entry is released.
	 */
	if (svc_pool_sem_va(pool_va)) {
		if (svc_pool_pa_resolve(vgpu, ch->h_object, pool_va, &spa,
					&sap, NULL) &&
		    svc_lookup_trusted(vgpu, pool_va, &spa, &sap))
			have_pa = false;
	} else if (svc_lookup_trusted(vgpu, pool_va, &spa, &sap)) {
		have_pa = false;
	}
	if (have_pa &&
	    !svc_read_ap(vgpu, spa, svc_ap_of(sap), &scur, sizeof(scur))) {
		if (scur >= ch->expected_sem_payload) {
			/* Another path already delivered this payload. */
			delivered = true;
		} else {
			u32 nv = ch->expected_sem_payload;
			u32 back = 0;

			/*
			 * UVM's update_completed_value() asserts on a jump
			 * beyond UVM_GPU_SEMAPHORE_MAX_JUMP (a stale
			 * expectation must never slam the whole page): if the
			 * expectation is far ahead, deliver exactly one step
			 * and re-seed it.
			 */
			if (nv - scur > 0x1000) {
				nv = scur + 1;
				ch->expected_sem_payload = nv + 1;
			}
			deliver = nv;
			if (!svc_write_ap(vgpu, spa, svc_ap_of(sap), &nv,
					  sizeof(nv)) &&
			    !svc_read_ap(vgpu, spa, svc_ap_of(sap), &back,
					 sizeof(back)) &&
			    back == nv) {
				delivered = true;
				if (svc_pool_sem_va(pool_va)) {
					svc_pool_pa_store(pool_va, spa,
							  svc_ap_of(sap));
					/* r539: reach the secondary candidate
					 * page too (pin/walk disagreement). */
					svc_pool_boot_fanout(vgpu,
							     ch->h_object,
							     pool_va, nv);
				}
				svc.releases_applied++;
				if (!gsp_sema_fake_rel)
					svc.releases_recovered++;
				svc.post_hint_until = jiffies + msecs_to_jiffies(SVC_POST_HINT_MS);
			}
		}
	}
	if (!delivered) {
		/*
		 * The exact target is known but not translatable right now.
		 * Never hold the channel: queue the exact-slot write for the
		 * retry pass so it still lands when the mapping appears.
		 */
		svc_pending_add(pool_va, deliver, 0);
		svc.releases_forwarded++;
	}
	/*
	 * r576b DIAG: witness every authored/queued recovery release and the
	 * target it chose. The r575 atomics wedge (a UVM tracker wait for
	 * payload 34 that stalled at 25 while the ring was consumed) needs
	 * this to prove which VA the fakes targeted when the client's pool
	 * stopped advancing - last_rel_va is learned from readable pushes and
	 * a foreign release VA there would send every later recovery to the
	 * wrong semaphore.
	 */
	if (gsp_sema_dbg && svc_fake_rel_log < 256) {
		svc_fake_rel_log++;
		pr_info("sema-fake: h=0x%x pool=0x%llx deliver=%u delivered=%d have_pa=%d last_rel=0x%llx exp=%u\n",
			ch->h_object, pool_va, deliver, delivered ? 1 : 0,
			have_pa ? 1 : 0, ch->last_rel_va,
			ch->expected_sem_payload);
	}
	svc.releases_faked++;
	svc_rel_count++;
	ch->expected_sem_payload++;
	return true;
}

/*
 * True only when the exact tracking-semaphore slot this entry wants really
 * reached entry_want. expected_sem_payload can move past entry_want through
 * other entries' releases/fakes while this slot still lags; the consume
 * shortcuts treat that as "already delivered" and strand the client's wait.
 * A missing translation is "not proven reached": the caller re-seeds and
 * lets svc_fake_release author or queue the exact slot.
 */
static bool svc_entry_want_reached(struct nv_vgpu_device *vgpu,
				   const struct svc_channel *ch)
{
	u64 spa = 0;
	int sap = SVC_APERTURE_SYS;
	u32 cur = 0;

	if (!ch->entry_want)
		return true;
	if (!ch->last_rel_va)
		return false;
	if (svc_pool_sem_va(ch->last_rel_va)) {
		if (svc_pool_pa_resolve(vgpu, ch->h_object, ch->last_rel_va,
					&spa, &sap, NULL) &&
		    svc_lookup_trusted(vgpu, ch->last_rel_va, &spa, &sap))
			return false;
	} else if (svc_lookup_trusted(vgpu, ch->last_rel_va, &spa, &sap)) {
		return false;
	}
	if (svc_read_ap(vgpu, spa, svc_ap_of(sap), &cur, sizeof(cur)))
		return false;
	return cur >= ch->entry_want;
}

/* Mark a consumed GPFIFO slot for the current put epoch. */
static void svc_replay_note(struct svc_channel *ch, u32 idx, u32 put)
{
	static u32 consume_log;

	/*
	 * fail4 r303: name every consumed slot (all channels). Paired with
	 * the sema-entry decode rows this shows exactly which entries were
	 * consumed without ops and when (the vector_add chunk-drop chase:
	 * a consumed slot whose decode row carried a device-dst copy but
	 * whose op never ran is the silent skip under diagnosis).
	 */
	if (gsp_sema_dbg && consume_log < 16384) {
		consume_log++;
		pr_info("sema-consume: h=0x%x idx=%u put=%u\n",
			ch->h_object, idx, put);
	}
	(void)put;
	/*
	 * STALL FIX (entry=82/pay=84 class, r186): the entry leaving the
	 * decode path must never strand a release set that svc_opdef_release()
	 * withheld for it while an operand was pending. svc_opdef_flush() is
	 * only reachable from the entry decode path; once the entry is
	 * consumed (e.g. via the entry_want shortcut) the withheld set sat
	 * until a reset/drop cleared it WITHOUT applying, and the guest's
	 * tracker word stopped short of the waiter's value (evtest3
	 * cudaStreamSynchronize(st[2]) hung with starved=0). Deliver the set
	 * here, forward-only, before the slot is marked done.
	 */
	svc_opdef_finish_ch(ch, idx);
	if (idx < SVC_GPFIFO_MAX_BITS)
		set_bit(idx, ch->slot_done_epoch);
}

/* Was this slot already consumed in the current put epoch? */
static bool svc_replay_seen(const struct svc_channel *ch, u32 idx, u32 put)
{
	(void)put;
	return idx < SVC_GPFIFO_MAX_BITS &&
	       test_bit(idx, ch->slot_done_epoch);
}

/*
 * FNV-1a over the raw push bytes: the content witness that lets the
 * once-only op gate tell a true rewind replay (identical bytes) from a
 * rewritten push that happens to carry the same entry words (same push-buffer
 * VA and length, new methods). Entry words alone cannot separate the two, and
 * suppressing a rewritten push's ops loses its work.
 */
static u64 svc_push_hash(const u8 *p, u32 len)
{
	u64 h = 0xcbf29ce484222325ULL;
	u32 i;

	for (i = 0; i < len; i++) {
		h ^= p[i];
		h *= 0x100000001b3ULL;
	}
	return h;
}

/* ------------------------------------------------------------------ */
/* P5/P6b wave-1 shadow work forwarding                                */
/* (gsp_phys_work_forward=1, + gsp_phys_guest_mem=1 for guest data)    */
/* ------------------------------------------------------------------ */

/*
 * The pump never waits on the backend: for an eligible CE push it only marks
 * one shadow request in flight and queues a dedicated ordered work item. A
 * request that arrives while one is in flight (or before the backend/ladder
 * is ready) is dropped and counted. The work item runs the ladder's
 * module-owned copy and observes the real semaphore; the software release
 * path is unchanged and stays authoritative.
 *
 * P6b wave 1: when svc_copy() captured an eligible linear copy (virtual
 * operands, one page, resolved by the software path) and gsp_phys_guest_mem=1,
 * the work item instead resolves each operand to a host PA and runs one real
 * CE copy against guest memory or the emulated vidmem shadow on a fresh
 * scratch-PT line: a SYS operand resolves through the guest-RAM backing file,
 * a VID operand through the vmalloc backing of BAR1. Any failure (translation,
 * out-of-range shadow, missing vmalloc page, pool exhaustion, submit, timeout,
 * verify) falls back to the unchanged ladder copy, so the software pump is
 * never gated by the hardware path. Shadow-mode limit: the software copy
 * already applied the same bytes, so hardware execution is proven by
 * acceptance of the translated-HPA submission plus the semaphore release and
 * the direct-map consistency check; a late hardware write can theoretically
 * race a guest reuse of the page. The window is one ordered workqueue hop plus
 * the bounded poll (<= 200 ms); wave 2 removes it by making hardware primary.
 */
#define SVC_FWD_INFLIGHT	0
#define SVC_FWD_LOG_MASK	63

/*
 * One pending request, written by the service thread under svc_fwd_lock
 * before queue_work and read by the work item without that lock (quiesce
 * holds that lock across cancel_work_sync, so the work item must never take
 * it). The SVC_FWD_INFLIGHT bit serialises writers and queue_work orders the
 * slot write before the work item runs. vgpu is carried for the VID operand
 * math only; it is stable because the request is single-inflight and quiesce
 * quiesces the work item before the backend/device state is released.
 */
struct svc_fwd_req {
	bool guest;
	/*
	 * P6b wave 1.5: the request's captured releases are held for the
	 * hardware copy. defer is snapshotted by the pump before queue_work
	 * (the release records are service-thread state that the next decode
	 * pass resets); done/hw_rc are written by the work item and read by
	 * the pump's hold check. A request slot is never reused while a hold
	 * is active (svc_fwd_request refuses to queue), so the held request
	 * keeps its slot until the hold is resolved.
	 */
	bool defer;
	bool done;
	int hw_rc;
	struct nv_vgpu_device *vgpu;
	u8 src_kind, dst_kind;	/* SVC_APERTURE_SYS / SVC_APERTURE_FB */
	u64 src_page, dst_page;	/* SYS: page GPA; VID: shadow byte offset */
	u32 src_off, dst_off;
	u32 bytes;
	/*
	 * P6c completion relay: when relay is true this request's hardware
	 * copy additionally authors the guest-visible release of the selected
	 * deferred record (relay_index into svc_fwd_rel[]): relay_kind/page/
	 * off identify the resolved semaphore target and relay_payload is the
	 * value the engine writes. relay_done/relay_sem/relay_elapsed_ms are
	 * published by the work item before its done release, for the hold's
	 * verification/logging. Cleared with the rest of the slot whenever the
	 * releases do not qualify.
	 */
	bool relay;
	u8 relay_index;
	u8 relay_kind;
	u64 relay_page;
	u32 relay_off;
	u32 relay_payload;
	bool relay_done;
	u32 relay_sem;
	u32 relay_elapsed_ms;
	/*
	 * P6c C3: the engine fault decoded by the work item's timeout drain,
	 * published before the done release for the hold's delivery gate. Zero
	 * (valid=false) for every non-fault outcome.
	 */
	struct gsp_phys_fault_info fault;
	/*
	 * GR (compute) forwarding (gsp_phys_gr_forward=1 only): when gr is
	 * set the request is a captured guest launch, not a CE copy. The work
	 * item resolves each page entry's guest PA to an HPA, copies the
	 * captured inline bytes into the backend's shadow pages and calls
	 * gsp_phys_backend_guest_gr_submit(); gr_bridge_done is the
	 * exactly-once latch for the work-item CUDA bridge fallback.
	 */
	bool gr;
	bool gr_bridge_done;
	bool gr_page_overflow;
	/*
	 * STALLFREE: bounded-completion state for the forwarded launch. The
	 * request's backend outcome is the only host edge that can complete a
	 * launch whose release records engage no hold (svc_fwd_rel_n == 0);
	 * gr_swrel_done is the exactly-once latch for the software authorship
	 * of the QMD completion word, and gr_fill_jiffies stamps the request
	 * so the GR-STALL line reports the real waited time.
	 */
	bool gr_swrel_done;
	/*
	 * STALLFREE: set by the work item when release0 could not target the
	 * guest page (unresolved release PA / HPA), so a successful launch's
	 * engine completion lands only on the module semaphore and the guest
	 * QMD word stays behind. The pump's bounded outcome check then
	 * authors it in software (the same write the hold's success edge
	 * performs), so the client always completes.
	 */
	bool gr_rel_unobserved;
	unsigned long gr_fill_jiffies;
	u32 gr_h_object;
	u32 gr_dropped;		/* GRFIX: pages the fill's last pass could not
				 * resolve (0 = launch fully resolved); read
				 * by the absolute-bound expiry log */
	bool gr_arg_partial;	/* r543: an ARGUMENT pointer resolved 0
				 * pages while other arguments resolved - the
				 * launch would run with a stale/zero operand
				 * (the r542 matmul NOWRITE wedge: fe_esr=
				 * 0x80000000, engine fetch OK, wrote 0,
				 * client read zeros). The request path holds
				 * such a launch once per push VA through the
				 * bounded busy-defer retry. */
	u64 gr_push_va;
	u32 gr_push_len;
	u32 gr_push_n;
	u32 gr_push_qmd_hdr;
	u32 gr_push_qmd_end;
	u32 gr_raw[SVC_GR_PUSH_WORDS];
	u64 gr_qmd_dev_va;
	/*
	 * The QMD buffer page (the inline-QMD destination the CUDA driver
	 * uses), resolved VA->guest PA on the service thread. The work item
	 * turns gr_qmd_pa into an HPA; the backend maps that page and points
	 * SET_INLINE_QMD_ADDRESS_A/B at it so the IQ2M copies the QMD into
	 * the guest's own buffer, exactly like the driver's qmd->devVA.
	 */
	u64 gr_qmd_pa;
	u8 gr_qmd_ap;		/* SVC_APERTURE_* of gr_qmd_pa */
	u32 gr_rel_flags;
	u64 gr_rel_va;
	u32 gr_rel_payload;
	/*
	 * The QMD release0 page, resolved VA->guest PA on the service thread
	 * (gr_rel_va is a guest VA, never a PA); the work item turns
	 * gr_rel_pa into an HPA with the aperture below. 0 = unresolved, in
	 * which case release0 falls back to the module semaphore.
	 */
	u64 gr_rel_pa;
	u8 gr_rel_ap;		/* SVC_APERTURE_* of gr_rel_pa */
	u64 gr_prog_va;
	u64 gr_param_va;
	u32 gr_param_size;
	u32 gr_qmd[SVC_GR_QMD_WORDS];
	u32 gr_n_inline;
	struct svc_gr_inline gr_inline[SVC_GR_INLINE_MAX];
	u32 gr_n_pages;
	struct svc_gr_page gr_pages[SVC_GR_PAGES_MAX];
	u32 gr_n_data;
	struct svc_gr_data gr_data[SVC_GR_DATA_MAX];
	u32 gr_n_data_wins;
	struct svc_gr_data_win gr_data_wins[SVC_GR_DATA_WINS_MAX];
};

static struct svc_fwd_req svc_fwd_req;

static struct workqueue_struct *svc_fwd_wq;
static unsigned long svc_fwd_state;
static u64 svc_fwd_requests;
static u64 svc_fwd_dropped;
static u32 svc_grvaudit_launches;	/* GRVAUDIT: per-launch audit counter */
static u32 svc_readdiv_log;		/* r233 READ-DIVERGE-WIT budget */
/*
 * Pause gate shared by the pump's request path and the backend release path:
 * quiesce takes this lock, sets paused and waits for the in-flight work item;
 * a request either queues before quiesce (and is waited for) or observes
 * paused and drops. Without it a request could be queued after quiesce
 * returned and run while the ladder buffers are being freed.
 */
static DEFINE_MUTEX(svc_fwd_lock);
static bool svc_fwd_paused;

/*
 * F1 helpers: does a software release write target the release word of the
 * forwarded GR launch the request slot holds? The slot is written only by the
 * service thread (this code also runs there) and is never reused while the
 * hold is active, so no lock is needed - same convention as the existing
 * svc_fwd_hold_gr_release()/svc_fwd_hold_expired() reads. svc_gr_rel_match()
 * covers the just-resolved hold (done may already be true); the inflight
 * variant additionally requires the SVC_FWD_INFLIGHT bit and an unresolved
 * work item, i.e. the hardware copy the poll is waiting on is still running.
 */
static bool svc_gr_rel_match(u64 va, u32 *payload)
{
	if (!va || !svc_fwd_req.gr || svc_fwd_req.gr_rel_va != va)
		return false;
	if (payload)
		*payload = svc_fwd_req.gr_rel_payload;
	return true;
}

static bool svc_gr_rel_inflight(u64 va, u32 *payload)
{
	if (!svc_gr_rel_match(va, payload))
		return false;
	if (!test_bit(SVC_FWD_INFLIGHT, &svc_fwd_state))
		return false;
	return !smp_load_acquire(&svc_fwd_req.done);
}

/*
 * Resolve one captured operand to an HPA. SYS (guest RAM) operands resolve
 * the page-aligned GPA through the guest-RAM backing file; VID operands
 * resolve the shadow byte offset through the vmalloc backing of BAR1 (the
 * same buffer the AP helpers use). The resolver's in-page part, if any, is
 * folded into the offset. Returns 0 on success; -EINVAL for an unknown kind,
 * -ERANGE when the FB base is missing or the range is out of bounds, -EFAULT
 * when vmalloc_to_page() fails, and otherwise gsp_phys_gpa_to_hpa()'s errno.
 * The caller falls back to the ladder copy on any failure.
 */
static int svc_fwd_operand_hpa(struct nv_vgpu_device *vgpu, u8 kind,
			       u64 pa, u32 off, u32 bytes, u64 *hpa,
			       u32 *out_off)
{
	u64 page = pa & ~(u64)(SEMA_PAGE_SIZE - 1);
	u32 page_off = (u32)(pa & (SEMA_PAGE_SIZE - 1)) + off;
	int ret;

	if (kind == SVC_APERTURE_FB) {
		u8 *base = vgpu ? vgpu->bars[1].vaddr : NULL;
		struct page *pg;

		if (!base || page > svc_fb_shadow_size(vgpu) ||
		    (u64)page_off + bytes > svc_fb_shadow_size(vgpu) - page)
			return -ERANGE;
		pg = vmalloc_to_page(base + page);
		if (!pg)
			return -EFAULT;
		*hpa = (u64)page_to_phys(pg);
		*out_off = page_off;
		/*
		 * r372 two-path identity check: the copy-out writes through
		 * __va(hpa) while every reader reads base+pa - if those are
		 * not the same memory the engine's output silently vanishes
		 * (the sum=0 class). Prove it empirically, bounded.
		 */
		if (svc_fbhpa_log < 16) {
			u64 at_base = 0, at_va = 0;

			svc_fbhpa_log++;
			memcpy(&at_base, base + page, sizeof(at_base));
			memcpy(&at_va, (u8 *)__va(*hpa), sizeof(at_va));
			pr_info("sema-fbhpa: pa=0x%llx base=%px pg=%px hpa=0x%llx shadow=0x%llx at_base=%016llx at___va=%016llx %s\n",
				page, base, pg, *hpa,
				(unsigned long long)svc_fb_shadow_size(vgpu),
				at_base, at_va,
				at_base == at_va ? "SAME" : "DIFFER");
		}
		return 0;
	}
	if (kind != SVC_APERTURE_SYS)
		return -EINVAL;
	ret = gsp_phys_gpa_to_hpa_vgpu(vgpu, page, hpa);
	if (ret)
		return ret;
	*out_off = page_off;
	return 0;
}

/* Classify the pass's captured candidate into the forwarding counters. */
static void svc_fwd_cand_note(void)
{
	if (!svc_fwd_cand.valid) {
		svc.fwd_cand_none++;
		return;
	}
	if (svc_fwd_cand.src_kind == SVC_APERTURE_FB &&
	    svc_fwd_cand.dst_kind == SVC_APERTURE_FB)
		svc.fwd_cand_vid_vid++;
	else if (svc_fwd_cand.src_kind == SVC_APERTURE_SYS &&
		 svc_fwd_cand.dst_kind == SVC_APERTURE_SYS)
		svc.fwd_cand_sys_sys++;
	else
		svc.fwd_cand_mixed++;
}

/*
 * P6b wave 2: software fallback for a withheld (skipped) forwarded copy.
 * Replays the capture's linear copy between its two resolved operands: SYS
 * through the guest-DMA GPA (svc_read/svc_write -> vfio_dma_rw), VID through
 * the emulated BAR1 vidmem shadow, in 256-byte bounce chunks like svc_copy()'s
 * loop. The capture already guarantees one page per side and that the
 * in-page ranges fit, so the only remaining bounds are the shadow size (in
 * the AP helpers) and the guest-DMA mapping's own range checks. Returns 0 or
 * -errno. Service-thread only: the guest-DMA helpers require the kthread
 * context, exactly like svc_copy(). Exactly-once is enforced by the caller
 * (hold.copy_done, or the per-pass skipped flag for the inline fallback).
 */
static int svc_fwd_soft_copy(struct nv_vgpu_device *vgpu,
			     const struct svc_fwd_cand *cand)
{
	u8 bounce[256];
	size_t o;

	if (!vgpu || !cand || !cand->valid || !cand->bytes ||
	    cand->bytes > SEMA_PAGE_SIZE)
		return -EINVAL;
	if (cand->src_kind != SVC_APERTURE_SYS &&
	    cand->src_kind != SVC_APERTURE_FB)
		return -EINVAL;
	if (cand->dst_kind != SVC_APERTURE_SYS &&
	    cand->dst_kind != SVC_APERTURE_FB)
		return -EINVAL;

	for (o = 0; o < cand->bytes; ) {
		size_t chunk = cand->bytes - o;
		int rc;

		if (chunk > sizeof(bounce))
			chunk = sizeof(bounce);
		rc = svc_read_ap(vgpu, cand->src_page + cand->src_off + o,
				 cand->src_kind, bounce, chunk);
		if (rc)
			return rc;
		rc = svc_write_ap(vgpu, cand->dst_page + cand->dst_off + o,
				  cand->dst_kind, bounce, chunk);
		if (rc)
			return rc;
		o += chunk;
	}
	return 0;
}

/*
 * Inline fallback: the pass captured a skipped candidate whose release
 * records are being applied immediately (the request was not queued as a
 * guest copy). Author the data once before the releases; clearing `skipped`
 * makes the copy exactly-once for the whole decode pass. Service-thread only.
 */
static void svc_fwd_soft_copy_inline(struct nv_vgpu_device *vgpu)
{
	int rc;

	if (!svc_fwd_cand.valid || !svc_fwd_cand.skipped)
		return;
	svc_fwd_cand.skipped = false;
	rc = svc_fwd_soft_copy(vgpu, &svc_fwd_cand);
	if (rc)
		svc.fwd_copy_fail++;
	else
		svc.fwd_copy_soft++;
}

/* ------------------------------------------------------------------ */
/* P6b wave-1.5 held release state                                     */
/* ------------------------------------------------------------------ */

/*
 * At most one decode pass's releases are held: the forwarded hardware copy
 * the pump queued for that push is the only thing standing between the
 * decoded release(s) and the guest. The record array and the hold are
 * service-thread state; the work item communicates only through svc_fwd_req's
 * done/hw_rc. While a hold is active, svc_fwd_request() refuses new requests
 * so the request slot the hold reads cannot be reused. The hold is resolved
 * by the pump on a later pass: apply on hw success, apply anyway on hw
 * failure / 500 ms timeout / abort, drop on a vanished channel.
 */
#define SVC_FWD_HOLD_TIMEOUT_MS	500u
/*
 * A GR launch hold waits for the physical submission's bounded outcome
 * (the backend's GR poll is 5 s) before its software fallback fires; the CE
 * copy bound stays 500 ms. Expiring a GR hold while the request is still in
 * flight would author the launch completion release before the engine has
 * finished writing the guest pages, so the client could observe data the
 * hardware has not produced yet.
 */
#define SVC_FWD_GR_HOLD_TIMEOUT_MS	12000u
/*
 * r420: hard cap on the WEDGE-QUIET deferral of the GR hold deadline. The
 * backend's quiet hold is a bounded msleep (its own caps: <=240 s per hold,
 * two holds per launch), so the pause can only last a few minutes; the cap is
 * a defence-in-depth bound so a stuck quiet-hold flag can never defer the
 * client's completion indefinitely.
 */
#define SVC_FWD_GR_HOLD_PAUSE_MAX_MS	600000u
/*
 * r420: same defence for the per-launch consumption bound pause in
 * svc_gr_hold_bound_expired().
 */
#define SVC_GR_QUIET_PAUSE_MAX_MS	600000u

struct svc_fwd_hold {
	bool active;
	bool aborted;
	/*
	 * P6b wave 2: snapshot of the skipped candidate this hold's hardware
	 * copy was forwarded for, plus the exactly-once latch for its software
	 * fallback. If the hardware copy does not deliver (failure, timeout,
	 * abort, canceled vanish, stop flush), svc_fwd_hold_soft_copy() runs
	 * the copy once before the recorded releases are applied; a success
	 * (done && hw_rc == 0) never copies.
	 */
	bool copy_done;
	struct svc_fwd_cand cand;
	/*
	 * P6b wave 1.5 cross-device safety: the device whose channel engaged
	 * the hold. Every apply/consume path writes through THIS device's
	 * address space, never through whichever device happens to be first
	 * open when the hold is resolved.
	 */
	struct nv_vgpu_device *vgpu;
	u32 ch_handle;
	/*
	 * The channel's engine type at engage time: the shim channels the
	 * release-apply paths build must preserve it so a GR (engine_type 0)
	 * release lands through the exact completion-counter slot, exactly as
	 * the inline path would have. CE holds stay 1.
	 */
	u32 engine_type;
	u64 gpfifo_va;
	u32 entry_idx;
	u8 nrel;
	/*
	 * P6c completion relay: the request selected record relay_index and
	 * the hardware copy was asked to author it into the guest-visible
	 * semaphore page. On the success edge the hold re-reads the guest word
	 * and, when it carries the payload, skips that one record's software
	 * apply. Cleared with the hold.
	 */
	bool relay_armed;
	u8 relay_index;
	/*
	 * P6c C3: one fault delivery per hold. Set when the timeout fault was
	 * written to the guest notifier; the poll and expire paths can then
	 * never deliver a second time.
	 */
	bool fault_delivered;
	struct svc_fwd_rel rel[SVC_FWD_REL_MAX];
	u64 last_rel_va;
	unsigned long since;
	/*
	 * r420: WEDGE-QUIET deferral state. While the backend deliberately
	 * holds the in-flight launch in its bounded quiet window
	 * (gsp_phys_gr_quiet_hold_active), the GR deadline is pushed forward
	 * (paused_until) so the hold cannot author the launch's release word
	 * under the hold - the client would then verify data the post-hold
	 * copy-out has not written yet (the r419 mid-boot escape). The
	 * deferral is itself bounded by SVC_FWD_GR_HOLD_PAUSE_MAX_MS from
	 * `since` and is announced once per hold.
	 */
	unsigned long paused_until;
	bool pause_logged;
};

static struct svc_fwd_hold svc_fwd_hold;

static void svc_fwd_hold_abort(struct nv_vgpu_device *vgpu, u32 h_object)
{
	if (READ_ONCE(svc_fwd_hold.active) &&
	    svc_fwd_hold.vgpu == vgpu &&
	    svc_fwd_hold.ch_handle == h_object)
		WRITE_ONCE(svc_fwd_hold.aborted, true);
}

/*
 * P6b wave 2: exactly-once software fallback for a hold whose candidate
 * skipped the software copy. No-op for a non-skipped candidate, a copy that
 * already ran, or a hold whose hardware copy completed successfully (the
 * caller decides that last part; this helper only latches once). Runs on the
 * service thread. The counter moves on the first attempt only: fwd_copy_soft
 * on success, fwd_copy_fail on failure.
 */
static void svc_fwd_hold_soft_copy(struct nv_vgpu_device *vgpu)
{
	int rc;

	if (!vgpu || !svc_fwd_hold.cand.valid || !svc_fwd_hold.cand.skipped ||
	    svc_fwd_hold.copy_done)
		return;
	svc_fwd_hold.copy_done = true;
	rc = svc_fwd_soft_copy(vgpu, &svc_fwd_hold.cand);
	if (rc)
		svc.fwd_copy_fail++;
	else
		svc.fwd_copy_soft++;
}

/*
 * Re-apply a deferred LAUNCH record: the decode read the semaphore to compute
 * its pending/inc decision, so the apply re-reads the value only for the
 * increment arithmetic and uses the RECORDED decision for the write gate - a
 * recycled/rewound pool slot must not turn a write the wave-1 path would have
 * skipped (op==0: no pending at decode) into a stale absolute write. An
 * unreadable page queues the release the same way the decode did.
 */
static void svc_fwd_rel_apply_launch_deferred(struct nv_vgpu_device *vgpu,
					      const struct svc_channel *ch,
					      const struct svc_fwd_rel *r)
{
	u32 cur = 0;
	bool pending = r->op != 0;
	bool inc = DMA_SEM_REDUCTION_EN(r->dma) &&
		   DMA_SEM_REDUCTION(r->dma) == SEM_REDUCTION_INC;
	int rd = svc_sem_read(vgpu, r->va, &cur);

	/*
	 * C2 (GAP-1 H2/H3): prove the opdef apply handed the record to the
	 * helper and what the software read of the release word returned.
	 */
	if (gsp_sema_dbg && svc_relx_log < 128) {
		svc_relx_log++;
		pr_info("sema-diag: relx kind=%u op=%u inc_claim=%u va=0x%llx pay=%u rd=%d\n",
			(unsigned)r->kind, (unsigned)r->op,
			(unsigned)r->inc_claimed, r->va, r->payload, rd);
	}
	if (rd) {
		svc_pending_add(r->va, r->payload, inc ? 1 : 0);
		svc_rel_apply_launch(vgpu, ch, r->va, r->payload, 0, pending,
				     inc, r->inc_claimed);
		return;
	}
	svc_rel_apply_launch(vgpu, ch, r->va, r->payload, cur, pending,
			     inc, r->inc_claimed);
}

/* Skip value that never matches a record index. */
#define SVC_FWD_REL_SKIP_NONE	0xff

/*
 * Apply the recorded releases of one deferred push (service thread), except
 * the record at `skip` (SVC_FWD_REL_SKIP_NONE applies all). P6c uses the skip
 * on the relay verification success edge: the engine already authored that
 * one release into the guest-visible semaphore, so re-applying it in software
 * is unnecessary (and would count a second release).
 */
static void svc_fwd_rel_apply_all_ex(struct nv_vgpu_device *vgpu,
				     const struct svc_channel *ch,
				     const struct svc_fwd_rel *rel, u8 n,
				     u8 skip)
{
	u8 i;

	for (i = 0; i < n; i++) {
		if (i == skip)
			continue;
		switch (rel[i].kind) {
		case SVC_FWD_REL_906F:
			svc_rel_apply_906f(vgpu, ch, rel[i].va,
					   rel[i].payload, rel[i].op);
			break;
		case SVC_FWD_REL_REPORTSEM:
			svc_rel_apply_reportsem(vgpu, ch, rel[i].va,
						rel[i].payload);
			break;
		case SVC_FWD_REL_LAUNCH:
			svc_fwd_rel_apply_launch_deferred(vgpu, ch, &rel[i]);
			break;
		default:
			break;
		}
	}
}

/* Apply every recorded release (no relay skip). */
static void svc_fwd_rel_apply_all(struct nv_vgpu_device *vgpu,
				  const struct svc_channel *ch,
				  const struct svc_fwd_rel *rel, u8 n)
{
	svc_fwd_rel_apply_all_ex(vgpu, ch, rel, n, SVC_FWD_REL_SKIP_NONE);
}

/* ------------------------------------------------------------------ */
/* ISSUE-0002 (r62): unresolved-operand entry hold, releases withheld  */
/* ------------------------------------------------------------------ */

/*
 * The guest's pma scrub submits vidmem memsets whose operand translations
 * (client buffer VAs pinned by the scanner) land about a second after the
 * push. Decoding such a push fails that operand for the pass; the op is
 * retried while a bounded entry hold keeps the push pending. r59 proved
 * that retrying the op is only safe when the entry's releases are
 * withheld with it: applying the release first lets the client advance
 * (and refill the staging buffer), and the late re-run then overwrites
 * finished data (r59: c2 VADD bad, payload zeros). These slots are that
 * withheld release set: recorded while the entry is held on an unresolved
 * operand, applied in order when the retried decode completes every op -
 * or when the bounded hold expires and the entry is consumed with the op
 * left skipped, exactly as the pre-r62 one-pass skip did.
 *
 * Keyed by (device, channel, entry); a slot is alive only while that
 * entry is held, so a handful covers every concurrently held channel.
 * Cleared on apply, on expiry, when the entry is consumed (a slot for a
 * different entry of the same channel), and when the channel/session
 * disappears. Service thread only (decode and pump run on it).
 */
#define SVC_OPDEF_SLOTS		8
/*
 * Bounded hold: comfortably above the observed ~1 s pin latency and well
 * inside the 25 s CE grace, so a genuinely dead operand delays its
 * channel by this much and then falls back to the old skip-and-release.
 *
 * r549: 10000 -> 3000. r548 evidence: a reused channel handle whose new
 * client submits ~65 init entries with device-dst ops no resolver covers
 * walked one entry per 10 s (the journal shows OPDEF-EXPIRED exactly
 * every 10.5 s, idx 7 -> 18) while the client spun at 100 % CPU - the
 * release set the client waits on advances one entry per hold, so the
 * bound is the stall multiplier. Ops that do resolve land in 0.5-2 s;
 * 3 s keeps the m163 guarantee (a failed device copy is still retried
 * once after its pins arrive) and caps the dead-op walk 3.3x shorter.
 */
#define SVC_OPDEF_HOLD_MS	3000u

struct svc_opdef_ent {
	bool	active;
	struct nv_vgpu_device *vgpu;
	u32	h_object;
	u32	entry_idx;
	unsigned long since;
	u8	n;
	struct svc_fwd_rel rel[SVC_FWD_REL_MAX];
};

static struct svc_opdef_ent svc_opdef[SVC_OPDEF_SLOTS];
static u32 svc_opdef_log;	/* bounded record-append diagnostic */

static struct svc_opdef_ent *svc_opdef_find(struct nv_vgpu_device *vgpu,
					    u32 h, u32 entry_idx)
{
	int i;

	for (i = 0; i < SVC_OPDEF_SLOTS; i++) {
		struct svc_opdef_ent *e = &svc_opdef[i];

		if (e->active && e->vgpu == vgpu && e->h_object == h &&
		    e->entry_idx == entry_idx)
			return e;
	}
	return NULL;
}

static struct svc_opdef_ent *svc_opdef_alloc(struct nv_vgpu_device *vgpu,
					     u32 h, u32 entry_idx)
{
	int i;

	for (i = 0; i < SVC_OPDEF_SLOTS; i++) {
		struct svc_opdef_ent *e = &svc_opdef[i];

		if (!e->active) {
			memset(e, 0, sizeof(*e));
			e->active = true;
			e->vgpu = vgpu;
			e->h_object = h;
			e->entry_idx = entry_idx;
			e->since = jiffies;
			return e;
		}
	}
	return NULL;
}

/* C3 caller tags for the opdef-clear witness (H2: which path cleared). */
#define SVC_OPDEF_CLR_APPLY	0u
#define SVC_OPDEF_CLR_FINISH	1u
#define SVC_OPDEF_CLR_FLUSH	2u
#define SVC_OPDEF_CLR_DROP	3u
#define SVC_OPDEF_CLR_STALE	4u
#define SVC_OPDEF_CLR_COUNTED	5u
#define SVC_OPDEF_CLR_SWEEP	6u
#define SVC_OPDEF_CLR_STOP	7u

static void svc_opdef_clear(struct svc_opdef_ent *e, u32 caller)
{
	/*
	 * C3 (GAP-1 H2): every clear is witnessed with its caller and the
	 * slot contents, so a "silent" clear (n=0, or a kind the apply
	 * switch ignores) is distinguishable from a delivery.
	 */
	if (gsp_sema_dbg && e->active && svc_opdef_clr_log < 128) {
		svc_opdef_clr_log++;
		pr_info("sema-diag: opdef-clear caller=%u h=0x%x entry=%u n=%u kind0=%u va0=0x%llx pay0=%u\n",
			caller, e->h_object, e->entry_idx, (unsigned)e->n,
			e->n ? (unsigned)e->rel[0].kind : 0u,
			e->n ? e->rel[0].va : 0ull,
			e->n ? e->rel[0].payload : 0u);
	}
	/*
	 * r456/r457: the snapshot lifecycle is now "capture once, consume
	 * on the copy's success, evict on ring-slot reuse, TTL". Every
	 * opdef_clear caller can still re-decode the entry:
	 *  - APPLY (0): the pass's own op execution (which consumes the
	 *    snapshot on success) follows the apply;
	 *  - FINISH (1): the entry can be REPLAYED after a consume (the
	 *    pin-batch rewind replays entries while mappings stream in),
	 *    and an owed copy still needs the pipeline-order bytes;
	 *  - FLUSH (2): the op stays skipped this pass but a later replay
	 *    may run it.
	 * The r457 mode-C evidence: the b1 H2D's snapshot was captured at
	 * 191607.816388 with b1's bytes (first4=00000000 3e800000 ...),
	 * FINISH freed it on the entry's consume, the rewind replay
	 * re-captured at 191608.798838 from the REFILLED staging
	 * (first4=00000000 3d800000 ... = b2) and the deferred execution
	 * wrote b2's bytes into db1 (dst16_after=000000000000803d...).
	 * The r444 leak the old free guarded against is already covered
	 * by the owner key (a stale snapshot can only ever serve its own
	 * (ch, idx, hash)), the slot-reuse eviction in
	 * svc_copy_snap_capture, the ops_done skip free in svc_run_ops
	 * and the 30 s TTL.
	 */
	memset(e, 0, sizeof(*e));
}

/*
 * r551: remember releases DELIVERED by the hold-expiry paths (flush and
 * sweep) by (channel, entry, va, payload) for a short window. The pump
 * re-decodes a parked entry on every pass; without this mark each re-decode
 * recorded a fresh opdef slot and held the entry again - r550
 * victory_strided: SWEEP-EXPIRED every ~3 s for the SAME entry six times
 * (entries 41..43, ~18-21 s per entry, OPDEF-EXPIRED only after six
 * cycles), so a ~40-entry init sequence walked for 12+ minutes with the
 * client at 100 % CPU. The release is a monotonic completion signal and
 * every delivery path is forward-only, so re-applying it is a no-op: a
 * re-decode of an already-delivered entry must neither withhold the
 * release again nor re-arm the hold.
 */
static void svc_opdef_done_note(u32 h, u32 entry_idx, const struct svc_fwd_rel *r)
{
	u32 i = svc_opdef_done_next++ % SVC_OPDEF_DONE_SLOTS;

	svc_opdef_done[i].h_object = h;
	svc_opdef_done[i].entry_idx = entry_idx;
	svc_opdef_done[i].va = r->va;
	svc_opdef_done[i].payload = r->payload;
	svc_opdef_done[i].j = jiffies;
}

static bool svc_opdef_done_seen(u32 h, u32 entry_idx, const struct svc_fwd_rel *r)
{
	u32 i;

	for (i = 0; i < SVC_OPDEF_DONE_SLOTS; i++)
		if (svc_opdef_done[i].h_object == h &&
		    svc_opdef_done[i].entry_idx == entry_idx &&
		    svc_opdef_done[i].va == r->va &&
		    svc_opdef_done[i].payload == r->payload &&
		    time_before(jiffies, svc_opdef_done[i].j +
				msecs_to_jiffies(SVC_OPDEF_DONE_TTL_MS)))
			return true;
	return false;
}

/* Any release of this entry delivered recently? (hold gate) */
static bool svc_opdef_done_entry(u32 h, u32 entry_idx)
{
	u32 i;

	for (i = 0; i < SVC_OPDEF_DONE_SLOTS; i++)
		if (svc_opdef_done[i].h_object == h &&
		    svc_opdef_done[i].entry_idx == entry_idx &&
		    time_before(jiffies, svc_opdef_done[i].j +
				msecs_to_jiffies(SVC_OPDEF_DONE_TTL_MS)))
			return true;
	return false;
}

static bool svc_opdef_contains(const struct svc_opdef_ent *e,
			       const struct svc_fwd_rel *r)
{
	u8 i;

	for (i = 0; i < e->n; i++)
		if (e->rel[i].kind == r->kind && e->rel[i].va == r->va &&
		    e->rel[i].payload == r->payload)
			return true;
	return false;
}

/*
 * Apply the slot's recorded releases and clear it. Forward-only, so a
 * record whose word already carries the payload is a no-op; a record
 * whose page is still unreadable re-queues through the existing pending
 * path inside the specific apply helper.
 */
static void svc_opdef_apply(struct nv_vgpu_device *vgpu,
			    struct svc_channel *ch, u32 entry_idx)
{
	struct svc_opdef_ent *e = svc_opdef_find(vgpu, ch->h_object, entry_idx);

	if (!e)
		return;
	if (e->n) {
		svc_fwd_rel_apply_all(vgpu, ch, e->rel, e->n);
		svc.opdef_applied++;
		if (gsp_sema_dbg && svc_opdef_log < (gsp_sema_dbg ? 512 : 32)) {
			svc_opdef_log++;
			pr_info("sema-opdef: apply h=0x%x entry=%u n=%u (ops complete)\n",
				ch->h_object, entry_idx, e->n);
		}
	}
	svc_opdef_clear(e, SVC_OPDEF_CLR_APPLY);
}

/*
 * r34x: is a release to this VA currently withheld by our own machinery?
 * True when the pending-translation ring holds one (translation late) or
 * an opdef slot has one recorded (operand hold). The acquire gate calls
 * this to classify an unsatisfied wait in its diagnostics: pend=1 names
 * the 'value sits behind our own withhold' case - the bounded 100 ms
 * give-up is exactly for it (waiting longer cannot install the value
 * until the upstream entry's ops complete). Never forces an opdef release
 * here: those releases are withheld because their ops have NOT completed,
 * and delivering early re-opens the work-before-fence hole they close.
 */
static bool svc_wait_pend_release(u64 va)
{
	u32 i;

	for (i = 0; i < svc_pending_n; i++)
		if (svc_pending[i].va == va)
			return true;
	for (i = 0; i < SVC_OPDEF_SLOTS; i++) {
		struct svc_opdef_ent *e = &svc_opdef[i];
		u8 k;

		if (!e->active)
			continue;
		for (k = 0; k < e->n; k++)
			if (e->rel[k].va == va)
				return true;
	}
	return false;
}

/*
 * STALL FIX (r186 entry=82/pay=84): called from svc_replay_note() on every
 * entry-consume path. If a release set was withheld for this entry while an
 * operand was pending and the entry is now leaving the decode path (so the
 * 10 s flush can never run for it), deliver the set forward-only and clear
 * the slot. A drop without delivery is the stall class: the guest word
 * stops short of the value its tracker waits for.
 */
static void svc_opdef_finish_ch(struct svc_channel *ch, u32 idx)
{
	u32 i;

	if (!ch || idx == SVC_ENTRY_NONE)
		return;
	for (i = 0; i < SVC_OPDEF_SLOTS; i++) {
		struct svc_opdef_ent *e = &svc_opdef[i];

		if (!e->active || e->h_object != ch->h_object ||
		    e->vgpu != ch->vgpu || e->entry_idx != idx)
			continue;
		if (e->n) {
			svc_fwd_rel_apply_all(e->vgpu, ch, e->rel, e->n);
			svc.opdef_delivered_late++;
			if (svc_opdef_log < 64) {
				svc_opdef_log++;
				pr_info("sema-opdef: LATE-FLUSH h=0x%x entry=%u n=%u (entry consumed before deadline; releases delivered)\n",
					ch->h_object, idx, e->n);
			}
		}
		svc_opdef_clear(e, SVC_OPDEF_CLR_FINISH);
		return;
	}
}

/*
 * Release-site gate, called from svc_decode_stream just before a decoded
 * release would be applied inline. Returns true when the caller must NOT
 * apply its own release now:
 *   - an op of this pass still lacks a translation (svc.op_tr_pending):
 *     record the release for the held entry (never from a rescue decode,
 *     whose bytes may be a false pairing);
 *   - an earlier record set exists for this entry: when no op is pending
 *     any more the set is applied here and the caller's release is part
 *     of it (matched) or applied by the caller (not matched); while an op
 *     is still pending the set stays held.
 * Returns false when no op is pending and no set exists: the caller
 * applies inline, byte-identical to the pre-r62 behavior.
 */
static bool svc_opdef_release(struct nv_vgpu_device *vgpu,
			      struct svc_channel *ch, u32 entry_idx,
			      bool rescue, const struct svc_fwd_rel *r)
{
	struct svc_opdef_ent *e;

	if (!ch || entry_idx == SVC_ENTRY_NONE || !r)
		return false;
	e = svc_opdef_find(vgpu, ch->h_object, entry_idx);
	if (svc.op_tr_pending) {
		if (rescue)
			return e != NULL;
		/*
		 * r551: this release was already delivered forward-only by the
		 * hold-expiry flush/sweep; the pump's re-decode of the parked
		 * entry must not withhold it (or re-arm the hold) again.
		 */
		if (svc_opdef_done_seen(ch->h_object, entry_idx, r)) {
			svc_rel_va_seen = r->va;
			svc_rel_count++;
			return true;
		}
		if (!e) {
			e = svc_opdef_alloc(vgpu, ch->h_object, entry_idx);
			if (!e)
				return false;	/* table full: inline apply */
		}
		if (!svc_opdef_contains(e, r)) {
			if (r->payload && e->n < SVC_FWD_REL_MAX) {
				e->rel[e->n++] = *r;
				if (gsp_sema_dbg && svc_opdef_log < (gsp_sema_dbg ? 512 : 32)) {
					svc_opdef_log++;
					pr_info("sema-opdef: hold h=0x%x entry=%u kind=%u va=0x%llx pay=%u (operand pending)\n",
						ch->h_object, entry_idx,
						r->kind, r->va, r->payload);
				}
			}
		}
		/*
		 * The release is decoded and owned by the slot; the pump's
		 * rel_seen bookkeeping must see it on every retry pass.
		 */
		svc_rel_va_seen = r->va;
		svc_rel_count++;
		return true;
	}
	if (!e)
		return false;
	/*
	 * A release is decoded and delivered on this pass: the pump's
	 * rel_seen bookkeeping must see it, otherwise a CE channel treats
	 * the entry as release-less and holds it for the grace window.
	 */
	svc_rel_va_seen = r->va;
	svc_rel_count++;
	if (svc_opdef_contains(e, r)) {
		svc_opdef_apply(vgpu, ch, entry_idx);
		return true;
	}
	/* Apply the set, then let the caller apply its own (unrecorded) release. */
	svc_opdef_apply(vgpu, ch, entry_idx);
	return false;
}

/*
 * Pump hold decision for an entry whose pass set svc.op_tr_pending. Uses
 * the slot's first-pending timestamp as the deadline (a slot may not
 * exist yet when the push carried no release: allocate one to time the
 * hold). Returns false when the bounded hold is exhausted, so the pump
 * flushes the slot and consumes the entry.
 */
static bool svc_opdef_hold(struct nv_vgpu_device *vgpu, struct svc_channel *ch,
			   u32 entry_idx, u64 launch_va)
{
	struct svc_opdef_ent *e = svc_opdef_find(vgpu, ch->h_object, entry_idx);

	/* r551: a delivered entry is consumed, never held again. */
	if (svc_opdef_done_entry(ch->h_object, entry_idx))
		return false;
	if (!e) {
		e = svc_opdef_alloc(vgpu, ch->h_object, entry_idx);
		if (!e)
			return false;
	}
	/*
	 * r361: absolute per-launch bound keyed to the LAUNCH PUSH VA
	 * (the GRFIX lesson, r213). The slot's `since` restarts whenever
	 * a pin-batch rewind replays the entry at a different GPFIFO
	 * index, so a slot-keyed-only bound can be re-armed forever -
	 * observed as opdef=3301/32/0 (held climbing, expired 0) with the
	 * guest wedged. The push VA never changes across replays, so the
	 * first hold of a launch arms an ABSOLUTE deadline nothing moves.
	 */
	if (!launch_va)
		launch_va = 1;	/* anonymous launch: still absolutely bound */
	/*
	 * r368: an ACTIVE bound is never re-armed. The pump walks up to
	 * SVC_OPDEF_SLOTS held entries, each with its OWN push VA; the r361
	 * arm-on-VA-change rule restarted the deadline on every entry
	 * change, so with several held launches the deadline moved forever
	 * (streams2 wedge: opdef=955/13/0, held climbing, expired 0). The
	 * first hold arms the absolute deadline; entries held while it is
	 * active ride it and flush together when it fires. A fresh bound is
	 * armed once the previous one has passed.
	 */
	if (!ch->opdef_hold_dead_va ||
	    time_after_eq(jiffies, ch->opdef_hold_deadline)) {
		ch->opdef_hold_dead_va = launch_va;
		ch->opdef_hold_deadline = jiffies +
			msecs_to_jiffies(SVC_OPDEF_HOLD_MS);
		ch->opdef_hold_exp_logged = false;
	}
	if (time_before(jiffies,
			e->since + msecs_to_jiffies(SVC_OPDEF_HOLD_MS)) &&
	    time_before(jiffies, ch->opdef_hold_deadline)) {
		svc.opdef_held++;
		return true;
	}
	if (!ch->opdef_hold_exp_logged) {
		ch->opdef_hold_exp_logged = true;
		pr_err_ratelimited("vgsp-sema: OPDEF-EXPIRED h=0x%x idx=%u va=0x%llx (absolute per-launch bound %u ms; rewind replays no longer re-arm)\n",
				   ch->h_object, entry_idx, launch_va,
				   SVC_OPDEF_HOLD_MS);
	}
	return false;
}

/* Deadline hit: deliver the withheld releases; the op stays skipped. */
static void svc_opdef_flush(struct nv_vgpu_device *vgpu, struct svc_channel *ch,
			    u32 entry_idx)
{
	struct svc_opdef_ent *e = svc_opdef_find(vgpu, ch->h_object, entry_idx);

	if (!e)
		return;
	if (e->n) {
		u8 i;

		svc_fwd_rel_apply_all(vgpu, ch, e->rel, e->n);
		for (i = 0; i < e->n; i++)
			svc_opdef_done_note(ch->h_object, entry_idx, &e->rel[i]);
		pr_info("sema-opdef: EXPIRED h=0x%x entry=%u n=%u applied (operand never translated; op stays skipped)\n",
			ch->h_object, entry_idx, e->n);
	}
	svc.opdef_expired++;
	svc_opdef_clear(e, SVC_OPDEF_CLR_FLUSH);
}

/*
 * The forwarding machinery owns this release now (a candidate was captured
 * for the pass and its record set carries the same release): drop any
 * record a held-operand pass left for this entry without applying it, so
 * the forwarded hardware copy's completion is the single delivery edge.
 */
static void svc_opdef_drop(struct nv_vgpu_device *vgpu, struct svc_channel *ch,
			   u32 entry_idx)
{
	struct svc_opdef_ent *e = svc_opdef_find(vgpu, ch->h_object, entry_idx);

	if (!e)
		return;
	/*
	 * STALL FIX (r186/r187 entry=82, va=0x20400fef0 pay=84): when the
	 * forwarding machinery takes ownership of an entry, the withheld set
	 * may NOT ride the forwarded candidate's rel[] (svc_opdef_release()
	 * returned before the release was appended), so a blind clear strands
	 * the guest's tracker word with NO LATE-FLUSH/LOSS/EXPIRED ever
	 * logged (crel freezes right after the launches; evtest3
	 * cudaStreamSynchronize(st[2]) hangs). Counter releases are
	 * monotonic completion signals: apply them forward-only here - a
	 * record at/ahead of the word is a no-op, so the fwd edge cannot
	 * double-apply and an additive reduction is skipped.
	 */
	{
		u8 i;
		u32 delivered = 0;

		for (i = 0; i < e->n; i++) {
			if (!svc_counter_va(e->rel[i].va))
				continue;
			if (e->rel[i].kind == SVC_FWD_REL_906F &&
			    e->rel[i].op == HOST_SEM_OP_REDUCTION)
				continue;	/* additive: not idempotent */
			svc_fwd_rel_apply_all(vgpu, ch, &e->rel[i], 1);
			svc.opdef_delivered_late++;
			delivered++;
			pr_info_ratelimited("sema-opdef: DROP-APPLY h=0x%x entry=%u va=0x%llx pay=%u (counter release delivered at fwd-ownership handoff)\n",
					    ch->h_object, entry_idx,
					    e->rel[i].va, e->rel[i].payload);
		}
		if (delivered < e->n) {
			svc.opdef_drop_lost += (u32)(e->n - delivered);
			pr_info_ratelimited("sema-opdef: LOSS h=0x%x entry=%u %u of %u withheld release(s) dropped at fwd-ownership handoff\n",
					    ch->h_object, entry_idx,
					    (u32)(e->n - delivered), e->n);
		}
	}
	svc_opdef_clear(e, SVC_OPDEF_CLR_DROP);
}

/*
 * The ring advanced past a slot's entry (a slot for another entry of the
 * same channel is being processed): its set belongs to a consumed entry.
 * Deliver late (forward-only, so it cannot double-apply) and drop it.
 *
 * r406: an entry is only "passed" if the ring actually CONSUMED it
 * (slot_done_epoch). Without that proof the pin-batch rewind breaks the
 * invariant: it re-opens lower indices (e.g. 83) while a held entry
 * (e.g. 91) sits AHEAD in the same epoch, and the old unconditional drop
 * treated the held entry as consumed and delivered its withheld releases
 * early. Observed (r406 inplace_scale): the H2D copy's operand was
 * unresolved (rc=-2), the entry held with its release withheld; a rewind
 * pass at idx=83 fired drop-stale caller=4 for idx=91 and the release
 * went out at 104955.751 - while the copy only executed at 104957.418.
 * The client raced past its blocking memcpy, launched, the launch read
 * the stale buffer (previous run's data), and the copy landed after the
 * launch's copy-out: wrong results with 32/1032 "changed".
 */
static void svc_opdef_drop_stale(struct nv_vgpu_device *vgpu,
				 struct svc_channel *ch, u32 keep_idx, u32 put)
{
	int i;

	for (i = 0; i < SVC_OPDEF_SLOTS; i++) {
		struct svc_opdef_ent *e = &svc_opdef[i];

		if (!e->active || e->vgpu != vgpu ||
		    e->h_object != ch->h_object || e->entry_idx == keep_idx)
			continue;
		if (!svc_replay_seen(ch, e->entry_idx, put))
			continue;	/* never consumed: not stale (rewind) */
		if (e->n)
			svc_fwd_rel_apply_all(vgpu, ch, e->rel, e->n);
		svc_opdef_clear(e, SVC_OPDEF_CLR_STALE);
	}
}

/* A slot of THIS pump's guest whose channel is gone from the pass snapshot:
 * drop it. Slots of other guests are never touched (their channels are not in
 * this snapshot by construction). */
static void svc_opdef_drop_counted(struct svc_opdef_ent *e)
{
	if (e->n) {
		svc.opdef_drop_lost += e->n;
		pr_info_ratelimited("sema-opdef: LOSS entry h=0x%x idx=%u dropped with %u undelivered release(s)\n",
				    e->h_object, e->entry_idx, e->n);
	}
	svc_opdef_clear(e, SVC_OPDEF_CLR_COUNTED);
}

static void svc_opdef_drop_gone(struct nv_vgpu_device *vgpu,
				const struct svc_channel *local, int n)
{
	int i, k;

	for (i = 0; i < SVC_OPDEF_SLOTS; i++) {
		struct svc_opdef_ent *e = &svc_opdef[i];

		if (!e->active || e->vgpu != vgpu)
			continue;
		for (k = 0; k < n; k++)
			if (local[k].vgpu == e->vgpu &&
			    local[k].h_object == e->h_object)
				break;
		if (k == n)
			svc_opdef_drop_counted(e);
	}
}

static void svc_opdef_reset_all(void)
{
	int i;

	/* STALL FIX: a non-applying clear is a silent release loss - count it. */
	for (i = 0; i < SVC_OPDEF_SLOTS; i++)
		if (svc_opdef[i].active && svc_opdef[i].n)
			svc_opdef_drop_counted(&svc_opdef[i]);
	memset(svc_opdef, 0, sizeof(svc_opdef));
}

/*
 * STALL FIX (r189 entry=82/83 va=0x20400fef0 pay=84/85): the 10 s deadline
 * flush (svc_opdef_flush) is only reachable while the pump keeps RE-DECODING
 * the entry. When a withheld entry stops being revisited (ring advanced, the
 * channel went quiet, the entry was parked while the pump moved on), the
 * deadline never runs and the withheld counter release strands forever -
 * the guest's tracker word stops short (evtest3 cudaStreamSynchronize(st[2])
 * hangs; opdef=531/8/0 static, no EXPIRED/LOSS lines). Sweep expired slots
 * once per service iteration: deliver forward-only to the still-live owner
 * channel, count a LOSS when the owner is gone.
 */
/*
 * r563b: forced variant of the expiry sweep for the stall self-heal. The
 * regular sweep skips slots younger than SVC_OPDEF_HOLD_MS; when the pump
 * has already been stuck for SVC_STALL_WATCH_MS, age no longer matters -
 * deliver every withheld release forward-only (recording the delivered
 * marks so a re-decode cannot re-hold) and clear the slots. This is the
 * same delivery the slot's own 3 s bound would perform, just executed at
 * the watchdog's discretion.
 */
static void svc_opdef_force_flush(void)
{
	int i;

	for (i = 0; i < SVC_OPDEF_SLOTS; i++) {
		struct svc_opdef_ent *e = &svc_opdef[i];
		u8 k;

		if (!e->active || !e->n)
			continue;
		for (k = 0; k < e->n; k++)
			svc_opdef_done_note(e->h_object, e->entry_idx,
					    &e->rel[k]);
		{
			static struct svc_channel ch_scratch;
			unsigned long flags;
			struct svc_channel *local = NULL;
			int c;

			spin_lock_irqsave(&svc.chan_lock, flags);
			for (c = 0; c < SVC_MAX_CHANNELS; c++)
				if (svc.chan[c].valid &&
				    svc.chan[c].vgpu == e->vgpu &&
				    svc.chan[c].h_object == e->h_object) {
					ch_scratch = svc.chan[c];
					local = &ch_scratch;
					break;
				}
			spin_unlock_irqrestore(&svc.chan_lock, flags);
			if (local)
				svc_fwd_rel_apply_all(e->vgpu, local,
						      e->rel, e->n);
		}
		svc.opdef_expired++;
		svc_opdef_clear(e, SVC_OPDEF_CLR_SWEEP);
	}
}

static void svc_opdef_expire_sweep(void)
{
	/*
	 * struct svc_channel is >25 KB (per-slot op bitmaps); a stack copy
	 * overflows the 16 KB kernel stack. Only the single service thread
	 * calls this, so a static scratch is safe (same pattern as
	 * svc_handle_chan_dump / svc_pump_channels).
	 */
	static struct svc_channel ch_scratch;
	int i;

	for (i = 0; i < SVC_OPDEF_SLOTS; i++) {
		struct svc_opdef_ent *e = &svc_opdef[i];
		struct svc_channel *local = NULL;
		unsigned long flags;
		int c;

		if (!e->active || !e->n)
			continue;
		if (time_before(jiffies, e->since +
				msecs_to_jiffies(SVC_OPDEF_HOLD_MS)))
			continue;
		spin_lock_irqsave(&svc.chan_lock, flags);
		for (c = 0; c < SVC_MAX_CHANNELS; c++)
			if (svc.chan[c].valid &&
			    svc.chan[c].vgpu == e->vgpu &&
			    svc.chan[c].h_object == e->h_object) {
				ch_scratch = svc.chan[c];
				local = &ch_scratch;
				break;
			}
		spin_unlock_irqrestore(&svc.chan_lock, flags);
		if (local) {
			u8 i;

			svc_fwd_rel_apply_all(e->vgpu, local, e->rel, e->n);
			for (i = 0; i < e->n; i++)
				svc_opdef_done_note(e->h_object,
						    (u32)e->entry_idx,
						    &e->rel[i]);
			svc.opdef_expired++;
			pr_info_ratelimited("sema-opdef: SWEEP-EXPIRED h=0x%x entry=%u n=%u applied forward-only (entry parked past the hold window)\n",
					    e->h_object, e->entry_idx, e->n);
		} else {
			svc.opdef_drop_lost += e->n;
			pr_info_ratelimited("sema-opdef: SWEEP-LOSS h=0x%x entry=%u n=%u owner channel gone (releases dropped)\n",
					    e->h_object, e->entry_idx, e->n);
		}
		svc_opdef_clear(e, SVC_OPDEF_CLR_SWEEP);
	}
}

/*
 * Proof line for a held record set resolved without a successful forwarded
 * copy (failure/timeout/abort): the releases below are applied directly, so
 * none is lost to a hardware copy that never ran. Called with svc_fwd_hold
 * populated, before svc_fwd_hold_clear().
 */
static void svc_fwd_hold_direct_note(void)
{
	u8 i;

	for (i = 0; i < svc_fwd_hold.nrel; i++)
		svc_fwd_rel_direct_note(svc_fwd_hold.ch_handle,
					svc_fwd_hold.rel[i].va,
					svc_fwd_hold.rel[i].payload);
}

/*
 * Author a GR launch completion release (the QMD-level semaphore the
 * physical engine writes when the launch completes) in software,
 * forward-only. Used when a hold resolves without a successful hardware
 * copy: the backend timed out or aborted, or release0 could not be observed
 * on the guest page so only the module semaphore carried the outcome.
 * Without this the guest tracker keeps polling a word the engine never
 * wrote and the client wedges with the pump idle (ISSUE-0002: the second
 * session's forwarded launch timed out and the client spun in the launch
 * completion wait forever). A word already at/ahead of the payload is left
 * alone - the engine, the CUDA bridge or an earlier fallback authored it.
 */
static void svc_gr_sw_release(struct nv_vgpu_device *vgpu, u32 h, u64 va,
			      u32 payload)
{
	u32 cur = 0;

	if (!vgpu || !va || !payload)
		return;
	if (!svc_sem_read(vgpu, va, &cur) && cur >= payload)
		return;
	/*
	 * F1-a: this is the hold/fallback authorship of the forwarded launch's
	 * release word (src="hold"), budgeted with the sweep tag so one
	 * 256-line session window covers both authors.
	 */
	if (svc_gr_rel_match(va, NULL) && svc.gr_rel_auth_log < 256) {
		svc.gr_rel_auth_log++;
		pr_info("sema-diag: GR-REL-AUTHOR src=hold va=0x%llx pay=%u h=0x%x\n",
			va, payload, h);
	}
	if (!svc_sem_write(vgpu, h, va, payload)) {
		svc.fwd_gr_sw_rel++;
		pr_info("vgsp-work: GR launch release software-applied h=0x%x va=0x%llx pay=0x%x (no successful hardware copy; forward-only)\n",
			h, va, payload);
	}
}

/*
 * The held GR request's QMD completion release, if any. The request slot is
 * stable while a hold is active (svc_fwd_request refuses reuse), so the
 * svc_fwd_req fields read here belong to this hold's submission.
 */
static void svc_fwd_hold_gr_release(struct nv_vgpu_device *vgpu,
				    const struct svc_channel *ch)
{
	if (!svc_fwd_req.gr)
		return;
	svc_gr_sw_release(vgpu, ch ? ch->h_object : 0,
			  svc_fwd_req.gr_rel_va,
			  svc_fwd_req.gr_rel_payload);
}

/*
 * STALLFREE: bounded completion for a failed forwarded GR launch that no hold
 * completes. A GR push whose decode recorded no push-level release records
 * (svc_fwd_rel_n == 0) engages no release hold, so when the backend fails
 * (ladder timeout, fault abort, refusal) nothing authors the QMD completion
 * word the guest client polls after the kick: the client's launch wait then
 * has no host edge and lasts until the guest's own timeout (the r219/r222
 * stall class, qmd_rel frozen at the previous launch's value).
 *
 * This runs on the service thread at the top of every pump pass, before any
 * request fill of that pass (svc_fwd_request requires SVC_FWD_INFLIGHT free,
 * which the work item only releases after publishing done, and the fill's
 * first write is done=false), so a pass that sees done also sees this
 * request's fields, and every finished request is observed before its slot
 * can be reused. Authors the release once (forward-only, full resolver - the
 * same write the hold's failure edge performs), latches gr_swrel_done, and
 * logs the distinguishable GR-STALL line.
 *
 * While a hold is active the hold owns the completion (its failure edge
 * applies the recorded releases AND the QMD word, bounded by the existing
 * hold timeout), so this check stands down for it.
 */

/*
 * r618: synth-fault for a refused/failed GR launch. The r616 experiment
 * (manual grfaultpoke on the live r616b matmul wedge - fill `0/5 high
 * argument ptr(s)`, `GR submit refused: degenerate data set n_data=2
 * (min 16)`, sw release authored, client spun in cudaDeviceSynchronize
 * forever) proved the edge: the channel error-notifier write
 * (status=0xffff + channel event) ends the client's wait with
 * `CUDA_ERROR unspecified launch failure` in seconds. Deliver the same
 * edge automatically on every FAILED forward so a refused launch is an
 * observable error, never an unbounded hang. One-line rollback:
 * gsp_sema_refusal_fault=0.
 */
bool gsp_sema_refusal_fault = true;
module_param_named(sema_refusal_fault, gsp_sema_refusal_fault, bool, 0644);
MODULE_PARM_DESC(sema_refusal_fault,
	"Deliver a synthetic channel error edge on a failed/refused GR forward (default 1; 0 = legacy silent sw release)");

static void svc_gr_fault_synth(struct nv_vgpu_device *vgpu, u32 h_object)
{
	u8 notif[SVC_NOTIFY_SIZE] = {0};
	u16 status = SVC_NOTIFY_ERROR_STATUS;
	u32 info32 = 0x1;	/* generic engine exception, as proven live */
	unsigned long flags;
	struct svc_channel *ch = NULL;
	u64 pa;
	u32 as, eng;
	int i;

	if (!gsp_sema_refusal_fault || !h_object)
		return;
	spin_lock_irqsave(&svc.chan_lock, flags);
	for (i = 0; i < SVC_MAX_CHANNELS; i++) {
		if (svc.chan[i].valid && svc.chan[i].vgpu == vgpu &&
		    svc.chan[i].h_object == h_object &&
		    svc.chan[i].notifier_pa) {
			ch = &svc.chan[i];
			break;
		}
	}
	if (!ch) {
		spin_unlock_irqrestore(&svc.chan_lock, flags);
		return;
	}
	pa = ch->notifier_pa;
	as = ch->notifier_as;
	eng = ch->engine_type;
	ch->notifier_err = true;
	ch->notifier_err_until = jiffies + SVC_NOTIFIER_ERR_HOLD;
	ch->notifier_err_put = ch->put_prev;
	spin_unlock_irqrestore(&svc.chan_lock, flags);

	memcpy(notif + SVC_NOTIFY_INFO32_OFF, &info32, 4);
	{
		u16 info16 = (u16)eng;

		memcpy(notif + SVC_NOTIFY_INFO16_OFF, &info16, 2);
	}
	memcpy(notif + SVC_NOTIFY_STATUS_OFF, &status, 2);
	if (svc_write_ap(vgpu, pa, as, notif, sizeof(notif))) {
		pr_info_ratelimited("vgsp-fault: SYNTH-FAULT notifier write failed ch=0x%x pa=0x%llx as=%u\n",
				    h_object, pa, as);
		return;
	}
	pr_warn("vgsp-fault: SYNTH-FAULT ch=0x%x engine=%u pa=0x%llx status=0x%x except=0x%x (refused forwarded launch -> client-visible error)\n",
		h_object, eng, pa, status, info32);
	gsp_rm_post_channel_event(vgpu, h_object);
}
static void svc_fwd_outcome_check(struct nv_vgpu_device *vgpu)
{
	bool done = smp_load_acquire(&svc_fwd_req.done);
	unsigned long waited;

	if (!svc_fwd_req.gr || svc_fwd_req.vgpu != vgpu ||
	    svc_fwd_req.gr_swrel_done || svc_fwd_hold.active || !done)
		return;
	/*
	 * Complete when the backend failed (the never-completing r219/r222
	 * class) OR when a successful launch's release0 could not target the
	 * guest page, so the engine's completion landed only on the module
	 * semaphore and the client's QMD word is still behind (the same edge
	 * the hold's success path covers for held requests).
	 */
	if (svc_fwd_req.hw_rc == 0 && !svc_fwd_req.gr_rel_unobserved)
		return;
	/*
	 * The outcome is final; latch it first so no later pass, hold edge or
	 * consume tail accounts it again (the release write itself is
	 * forward-only, so even a duplicate could not corrupt the word).
	 */
	svc_fwd_req.gr_swrel_done = true;
	waited = jiffies_to_msecs(jiffies - svc_fwd_req.gr_fill_jiffies);
	if (!svc_fwd_req.gr_rel_va || !svc_fwd_req.gr_rel_payload) {
		pr_warn("vgsp-gr: GR-STALL-backend va=0x%llx waited_ms=%lu action=proceed (launch carries no release record; no word to author)\n",
			svc_fwd_req.gr_push_va, waited);
		return;
	}
	svc_gr_sw_release(vgpu, svc_fwd_req.gr_h_object,
			  svc_fwd_req.gr_rel_va,
			  svc_fwd_req.gr_rel_payload);
	svc.fwd_gr_stall_swrel++;
	if (svc_fwd_req.hw_rc != 0) {
		pr_warn("vgsp-gr: GR-STALL-backend va=0x%llx waited_ms=%lu action=proceed (failed forwarded launch, rc=%d; QMD release authored in software)\n",
			svc_fwd_req.gr_push_va, waited, svc_fwd_req.hw_rc);
		/*
		 * r618: the software release alone completes only launches the
		 * engine actually ran; a refused/failed one left the client in
		 * an unbounded cudaDeviceSynchronize. Deliver the synthetic
		 * engine-error edge (proven live by the r616 grfaultpoke test)
		 * so the failed launch is client-observable.
		 */
		svc_gr_fault_synth(vgpu, svc_fwd_req.gr_h_object);
	} else
		pr_warn("vgsp-gr: GR-STALL-backend va=0x%llx waited_ms=%lu action=proceed (successful launch whose release0 could not target the guest page; QMD release authored in software)\n",
			svc_fwd_req.gr_push_va, waited);
	pr_info("vgsp-gr: GR-COMPLETE-SW h=0x%x push=0x%llx rel=0x%llx pay=0x%x waited_ms=%lu n=%llu (backend outcome without a hold)\n",
		svc_fwd_req.gr_h_object, svc_fwd_req.gr_push_va,
		svc_fwd_req.gr_rel_va, svc_fwd_req.gr_rel_payload, waited,
		svc.fwd_gr_stall_swrel);
}

static bool svc_fwd_hold_expired(void)
{
	if (svc_fwd_req.gr && !smp_load_acquire(&svc_fwd_req.done)) {
		/*
		 * r420: while the backend deliberately holds the in-flight
		 * launch in its bounded WEDGE-QUIET window, the GR deadline
		 * must not fire - expiring here authors the launch's release
		 * word (svc_fwd_hold_gr_release) and applies the recorded
		 * releases before the post-hold copy-out, so the client
		 * verifies stale data (the r419 soak's mid-boot
		 * "matmul fails after time"). Pause instead, bounded by
		 * SVC_FWD_GR_HOLD_PAUSE_MAX_MS from the hold's start; the
		 * pause extends the deadline a full GR window past the last
		 * quiet-hold pass, so the backend's retry/accept can finish
		 * before the fallback would author. Announced once per hold.
		 */
		if (gsp_phys_gr_quiet_hold_active() &&
		    time_before(jiffies, svc_fwd_hold.since +
				msecs_to_jiffies(SVC_FWD_GR_HOLD_PAUSE_MAX_MS))) {
			if (!svc_fwd_hold.pause_logged) {
				svc_fwd_hold.pause_logged = true;
				pr_warn("vgsp-gr: GR-HOLD-PAUSE va=0x%llx (backend wedge-quiet hold active; release authorship deferred under the bounded hold)\n",
					svc_fwd_req.gr_push_va);
			}
			svc_fwd_hold.paused_until = jiffies +
				msecs_to_jiffies(SVC_FWD_GR_HOLD_TIMEOUT_MS);
			return false;
		}
		if (svc_fwd_hold.paused_until &&
		    time_before(jiffies, svc_fwd_hold.paused_until))
			return false;
		return time_after(jiffies, svc_fwd_hold.since +
				  msecs_to_jiffies(SVC_FWD_GR_HOLD_TIMEOUT_MS));
	}
	return time_after(jiffies, svc_fwd_hold.since +
			  msecs_to_jiffies(SVC_FWD_HOLD_TIMEOUT_MS));
}

/* Engage the hold for the current pass's records. */
static void svc_fwd_hold_engage(struct nv_vgpu_device *vgpu,
				const struct svc_channel *ch, u32 entry_idx)
{
	u8 n = svc_fwd_rel_n;

	if (n > SVC_FWD_REL_MAX)
		n = SVC_FWD_REL_MAX;
	memcpy(svc_fwd_hold.rel, svc_fwd_rel, sizeof(svc_fwd_hold.rel));
	svc_fwd_hold.active = true;
	svc_fwd_hold.aborted = false;
	/*
	 * P6b wave 2: snapshot the skipped candidate so its software fallback
	 * can run later from this hold, independently of the per-pass
	 * svc_fwd_cand (which the next decode pass resets).
	 */
	svc_fwd_hold.copy_done = false;
	svc_fwd_hold.cand = svc_fwd_cand;
	svc_fwd_hold.vgpu = vgpu;
	svc_fwd_hold.ch_handle = ch->h_object;
	svc_fwd_hold.engine_type = ch->engine_type;
	svc_fwd_hold.gpfifo_va = ch->gpfifo_va;
	svc_fwd_hold.entry_idx = entry_idx;
	svc_fwd_hold.nrel = n;
	svc_fwd_hold.last_rel_va = svc_rel_va_seen;
	svc_fwd_hold.since = jiffies;
	svc_fwd_hold.relay_armed = svc_fwd_req.relay;
	svc_fwd_hold.relay_index = svc_fwd_req.relay_index;
	svc_fwd_hold.fault_delivered = false;
	/*
	 * r633 diag: the held record set, so a later release-delivery gap
	 * (the streams2 spin class) can be told apart from a hold that
	 * engaged empty / with another entry's records. Bounded.
	 */
	if (svc_grpark_log < 64) {
		svc_grpark_log++;
		pr_info("vgsp-work: hold engage h=0x%x entry=%u nrel=%u va0=0x%llx pay0=%u gr=%d\n",
			ch->h_object, entry_idx, n,
			n ? svc_fwd_hold.rel[0].va : 0ull,
			n ? svc_fwd_hold.rel[0].payload : 0u,
			svc_fwd_req.gr ? 1 : 0);
	}
	/* r420: a fresh hold starts with no WEDGE-QUIET deferral. */
	svc_fwd_hold.paused_until = 0;
	svc_fwd_hold.pause_logged = false;
	svc.fwd_hold_engaged++;
	svc.fwd_rel_pending = n;
}

/* Still present in this pass's channel snapshot? */
static bool svc_fwd_hold_channel_gone(const struct svc_channel *local, int n)
{
	int i;

	for (i = 0; i < n; i++)
		if (local[i].h_object == svc_fwd_hold.ch_handle)
			return false;
	return true;
}

static void svc_fwd_hold_clear(void)
{
	svc_fwd_hold.active = false;
	svc_fwd_hold.aborted = false;
	svc_fwd_hold.copy_done = false;
	memset(&svc_fwd_hold.cand, 0, sizeof(svc_fwd_hold.cand));
	svc_fwd_hold.vgpu = NULL;
	svc_fwd_hold.nrel = 0;
	svc_fwd_hold.relay_armed = false;
	svc_fwd_hold.relay_index = 0;
	svc_fwd_hold.fault_delivered = false;
	svc_fwd_hold.paused_until = 0;
	svc_fwd_hold.pause_logged = false;
	svc.fwd_rel_pending = 0;
}

/* P6c C3: OS_ERROR_LOG fault record function (status-queue function 0x1006). */
#define SVC_FAULT_FUNC_OS_ERROR_LOG	0x1006

/*
 * P6c C3 fault delivery, called only from the relay hold's failure and expire
 * paths (never the channel-vanished or stop-flush paths, which must not write
 * guest memory). Requirements: the C3/replay parameters set, a decoded 0x1006
 * from the work item's timeout drain, a runlistId/chid match against the
 * ladder token-derived ids, and no earlier delivery for this hold. The relayed
 * guest semaphore is re-read first: a word that now carries the payload is a
 * late release, not a fault, and skips delivery. On delivery the channel's
 * error notifier is written (info32=exceptType, info16=Nv2080 engine type,
 * status=0xffff), the notifier_err latch protects it from the pump's
 * completion clear, and the existing channel-event path posts the MSI-X
 * wake-up. Counters: matched/unmatched/delivered/no_event/late_release.
 */
static void svc_fwd_fault_deliver(struct nv_vgpu_device *vgpu,
				  struct svc_channel *ch)
{
	const struct gsp_phys_fault_info *f = &svc_fwd_req.fault;
	struct svc_fwd_rel *rr = NULL;
	u32 want_rl = 0, want_chid = 0, cur = 0;
	u32 engine, info32;
	u16 info16, status = SVC_NOTIFY_ERROR_STATUS;
	u8 notif[SVC_NOTIFY_SIZE] = {0};
	int ret;

	if (!gsp_phys_fault_relay_enabled() || !gsp_phys_relay_enabled())
		return;
	if (svc_fwd_hold.fault_delivered)
		return;
	if (!f->valid || f->function != SVC_FAULT_FUNC_OS_ERROR_LOG)
		return;
	if (!gsp_phys_backend_ladder_channel_ids(&want_rl, &want_chid)) {
		svc.fwd_fault_unmatched++;
		return;
	}
	if (f->runlist_id != want_rl || f->chid != want_chid) {
		svc.fwd_fault_unmatched++;
		if ((svc.fwd_fault_unmatched & 15) == 1)
			pr_info("vgsp-fault: FAULT RELAY refused ch=0x%x hwchid=%u rl=%u want_chid=%u want_rl=%u except=0x%x unmatched=%llu\n",
				ch->h_object, f->chid, f->runlist_id,
				want_chid, want_rl, f->except_type,
				svc.fwd_fault_unmatched);
		return;
	}
	svc.fwd_fault_matched++;
	/*
	 * Late-release recheck: the engine may have authored the release just
	 * after the poll bound, which resolves the wait without a fault. Read
	 * the relayed record's guest word through the software view, exactly
	 * like the relay success edge.
	 */
	if (svc_fwd_hold.relay_armed &&
	    svc_fwd_hold.relay_index < svc_fwd_hold.nrel)
		rr = &svc_fwd_hold.rel[svc_fwd_hold.relay_index];
	if (rr && !svc_sem_read(vgpu, rr->va, &cur) && cur >= rr->payload) {
		svc.fwd_fault_late_release++;
		pr_info("vgsp-fault: FAULT RELAY late release ch=0x%x sem=0x%08x payload=0x%08x late_release=%llu\n",
			ch->h_object, cur, rr->payload,
			svc.fwd_fault_late_release);
		return;
	}
	if (!ch->notifier_pa) {
		svc.fwd_fault_unmatched++;
		return;
	}
	engine = f->engine ? f->engine : ch->engine_type;
	info32 = f->except_type;
	info16 = (u16)engine;
	memcpy(notif + SVC_NOTIFY_INFO32_OFF, &info32, 4);
	memcpy(notif + SVC_NOTIFY_INFO16_OFF, &info16, 2);
	memcpy(notif + SVC_NOTIFY_STATUS_OFF, &status, 2);
	ret = svc_write_ap(vgpu, ch->notifier_pa, ch->notifier_as, notif,
			   sizeof(notif));
	if (ret) {
		pr_err_ratelimited("vgsp-fault: FAULT RELAY notifier write failed ch=0x%x pa=0x%llx as=%u ret=%d\n",
				   ch->h_object, ch->notifier_pa,
				   ch->notifier_as, ret);
		return;
	}
	svc_fwd_hold.fault_delivered = true;
	ch->notifier_err = true;
	ch->notifier_err_until = jiffies + SVC_NOTIFIER_ERR_HOLD;
	ch->notifier_err_put = ch->put_prev;
	svc.fwd_fault_delivered++;
	if ((svc.fwd_fault_delivered & 15) == 1)
		pr_info("vgsp-fault: FAULT RELAY ch=0x%x hwchid=%u rl=%u except=0x%x engine=%u delivered=%llu\n",
			ch->h_object, f->chid, f->runlist_id, f->except_type,
			engine, svc.fwd_fault_delivered);
	/*
	 * C3 hardening: decode the helper's failure at the call site. -ENODEV
	 * is a missing RM context / channel handle; -ENOENT is the helper's
	 * post-attempt path finding no postable event at all (it already
	 * retried every valid registered event as a fallback), so the exact
	 * "no event for this handle" reason is not recoverable from the
	 * return code alone.
	 */
	ret = gsp_rm_post_channel_event(vgpu, ch->h_object);
	if (ret) {
		const char *why;

		if (ret == -ENODEV)
			why = "no-rm-context-or-handle";
		else if (ret == -ENOENT)
			why = "no-postable-event";
		else
			why = "event-post-send-failed";
		svc.fwd_fault_no_event++;
		pr_info("vgsp-fault: FAULT RELAY no event ch=0x%x hwchid=%u rl=%u except=0x%x reason=%s ret=%d no_event=%llu\n",
			ch->h_object, f->chid, f->runlist_id, f->except_type,
			why, ret, svc.fwd_fault_no_event);
	}
}

/*
 * P6b wave 1.5: enforce the 500 ms hold cap on every pump pass for the held
 * channel, before any early `continue` (no GPFIFO, USERD/GP_PUT read failure)
 * can skip the entry loop. The recorded releases are applied through the shim
 * (holds are CE-only), the hold is cleared and the timeout counted; unlike
 * svc_fwd_hold_poll() this writes no GP_GET/tail state, so it is safe on an
 * unpumpable channel. No-op when the hold is not this channel's or has not
 * expired; clearing guarantees it cannot apply twice.
 */
static void svc_fwd_hold_expire_check(struct nv_vgpu_device *vgpu,
				      struct svc_channel *ch)
{
	struct nv_vgpu_device *hv;
	static struct svc_channel shim; /* single-threaded service path; BSS to
					  * keep the 16 KB kernel stack safe
					  * after the channel struct grew */
	bool done;

	if (!READ_ONCE(svc_fwd_hold.active) ||
	    svc_fwd_hold.ch_handle != ch->h_object)
		return;
	if (!svc_fwd_hold_expired())
		return;
	done = smp_load_acquire(&svc_fwd_req.done);
	hv = svc_fwd_hold.vgpu ? svc_fwd_hold.vgpu : vgpu;
	/*
	 * P6c C3: a relayed hold whose work item already published a timeout
	 * gets the decoded engine fault delivered before the software releases
	 * land (the late-release recheck inside the helper protects against a
	 * copy that actually completed just after the poll bound).
	 */
	if (done && svc_fwd_req.hw_rc == -ETIMEDOUT &&
	    svc_fwd_hold.relay_armed)
		svc_fwd_fault_deliver(hv, ch);
	/*
	 * STALLFREE: the unpumpable-channel expiry edge (the entry loop never
	 * ran for this hold). The releases and the QMD completion word are
	 * software-applied below; exactly one line per hold.
	 */
	if (svc_fwd_req.gr)
		pr_warn("vgsp-gr: GR-STALL-fwd-hold va=0x%llx waited_ms=%u action=proceed (hold expired on an unpumpable channel; releases + QMD word software-applied)\n",
			svc_fwd_req.gr_push_va,
			jiffies_to_msecs(jiffies - svc_fwd_hold.since));
	/*
	 * P6b wave 2: a skipped candidate whose hardware copy did not complete
	 * successfully is authored by one software copy here, BEFORE the
	 * recorded releases below. A successful hardware copy needs none.
	 */
	if (!(done && svc_fwd_req.hw_rc == 0))
		svc_fwd_hold_soft_copy(hv);
	if (hv) {
		memset(&shim, 0, sizeof(shim));
		shim.valid = true;
		shim.h_object = svc_fwd_hold.ch_handle;
		shim.engine_type = svc_fwd_hold.engine_type;
		svc_fwd_rel_apply_all(hv, &shim, svc_fwd_hold.rel,
				      svc_fwd_hold.nrel);
		svc_fwd_hold_gr_release(hv, &shim);
	}
	if (!(done && svc_fwd_req.hw_rc == 0))
		svc_fwd_hold_direct_note();
	if (done && svc_fwd_req.hw_rc == 0) {
		svc.fwd_rel_applied++;
	} else {
		svc.fwd_rel_fallback++;
		if (!done)
			svc.fwd_hold_timeouts++;
	}
	/*
	 * P6b/P6c: the timeout path never reaches the relay verification
	 * edge, so a relayed set is software-applied whole (forward-only, so
	 * the engine's write cannot be duplicated).
	 */
	if (svc_fwd_hold.relay_armed)
		svc.fwd_relay_fallback++;
	svc_fwd_hold_clear();
}

/*
 * Poll the held entry (top of the pump's entry loop). Applies the recorded
 * releases once the work item has an outcome or the timeout/abort fires, then
 * mirrors the normal consume tail; returns true when the entry was consumed.
 * When the copy is still in flight it returns false and the entry stays.
 */
static bool svc_fwd_hold_poll(struct nv_vgpu_device *vgpu,
			      struct svc_channel *ch, u32 put)
{
	struct nv_vgpu_device *hv = svc_fwd_hold.vgpu ?
				    svc_fwd_hold.vgpu : vgpu;
	bool done = smp_load_acquire(&svc_fwd_req.done);
	bool expired = svc_fwd_hold_expired();
	bool aborted = READ_ONCE(svc_fwd_hold.aborted);
	u32 idx = svc_fwd_hold.entry_idx;

	if (!done && !expired && !aborted)
		return false;
	if (done && svc_fwd_req.hw_rc == 0) {
		/*
		 * P6c: on the relay success edge, re-read the guest-visible
		 * semaphore through the software view. Only a word that
		 * actually carries the payload lets the one relayed record be
		 * skipped; anything else (unreadable, behind) is a relay
		 * verification failure and the software applies the whole set
		 * (the forward-only apply makes the relayed write idempotent,
		 * so the release is never duplicated or lost).
		 */
		if (svc_fwd_hold.relay_armed &&
		    svc_fwd_hold.relay_index < svc_fwd_hold.nrel) {
			struct svc_fwd_rel *rr =
				&svc_fwd_hold.rel[svc_fwd_hold.relay_index];
			u32 cur = 0;

			if (!svc_sem_read(hv, rr->va, &cur) &&
			    cur >= rr->payload) {
				svc_fwd_rel_apply_all_ex(hv, ch,
							 svc_fwd_hold.rel,
							 svc_fwd_hold.nrel,
							 svc_fwd_hold.relay_index);
				svc.fwd_relay_ok++;
				svc.fwd_relay_skipped_sw++;
				svc.fwd_rel_applied++;
				/*
				 * The hold's post is the single completion
				 * edge for this channel: the pump's per-pass
				 * notifier was suppressed while the relay hold
				 * was active.
				 */
				svc_notify_complete(hv, ch);
			} else {
				svc.fwd_relay_verify_fail++;
				svc.fwd_relay_fallback++;
				svc_fwd_rel_apply_all(hv, ch,
						      svc_fwd_hold.rel,
						      svc_fwd_hold.nrel);
				svc.fwd_rel_applied++;
				if ((svc.fwd_relay_verify_fail & 15) == 1)
					pr_err("vgsp-work: RELAY VERIFY FAILED: guest sem va=0x%llx cur=0x%08x payload=0x%08x; software applied all releases\n",
					       rr->va, cur, rr->payload);
			}
		} else {
			svc_fwd_rel_apply_all(hv, ch, svc_fwd_hold.rel,
					      svc_fwd_hold.nrel);
			svc.fwd_rel_applied++;
		}
	} else {
		/*
		 * P6b wave 2: failure/timeout/abort fallback - author the
		 * skipped data once, then apply the releases exactly as
		 * wave 1.5 does. P6c: a relayed set is applied whole here
		 * (the engine did not deliver it). P6c C3: a timed-out relayed
		 * hold first delivers the decoded engine fault (only for
		 * done && hw_rc == -ETIMEDOUT; abort/cancel paths never write
		 * guest memory).
		 */
		/*
		 * C7 (GAP-2 A1): the false-completion edge - a hold whose
		 * hardware copy failed/timed out still software-applies the
		 * release set here.
		 */
		if (gsp_sema_dbg && svc_hold_fb_log < 64) {
			svc_hold_fb_log++;
			pr_info("sema-diag: hold-fallback h=0x%x gr=%d done=%d hw_rc=%d nrel=%u rel0=0x%llx/%u -> sw apply\n",
				ch->h_object, ch->engine_type == 0 ? 1 : 0,
				done ? 1 : 0, svc_fwd_req.hw_rc,
				(unsigned)svc_fwd_hold.nrel,
				svc_fwd_hold.nrel ?
					svc_fwd_hold.rel[0].va : 0ull,
				svc_fwd_hold.nrel ?
					svc_fwd_hold.rel[0].payload : 0u);
		}
		if (done && svc_fwd_req.hw_rc == -ETIMEDOUT &&
		    svc_fwd_hold.relay_armed)
			svc_fwd_fault_deliver(hv, ch);
		/*
		 * STALLFREE: the bounded failure edge of a held forwarded GR
		 * launch - the releases AND the QMD completion word are
		 * software-applied below, so the client always completes.
		 * Exactly one line per hold (the hold is cleared at the end).
		 */
		if (svc_fwd_req.gr)
			pr_warn("vgsp-gr: GR-STALL-fwd-fail va=0x%llx waited_ms=%u action=proceed (hold resolved on backend failure/expiry; releases + QMD word software-applied)\n",
				svc_fwd_req.gr_push_va,
				jiffies_to_msecs(jiffies -
						 svc_fwd_hold.since));
		svc_fwd_hold_soft_copy(hv);
		if (svc_fwd_hold.relay_armed)
			svc.fwd_relay_fallback++;
		svc_fwd_rel_apply_all(hv, ch, svc_fwd_hold.rel,
				      svc_fwd_hold.nrel);
		svc_fwd_hold_gr_release(hv, ch);
		svc_fwd_hold_direct_note();
		svc.fwd_rel_fallback++;
		if (!done)
			svc.fwd_hold_timeouts++;
	}
	/*
	 * GR launch completion release: on a successful hardware copy the
	 * engine normally authored it; when release0 had no guest page to
	 * observe (module-semaphore fallback) the guest word is still behind,
	 * so author it forward-only here as well. No-op when the word already
	 * carries the payload (success path with a resolved release page).
	 */
	if (done && svc_fwd_req.hw_rc == 0)
		svc_fwd_hold_gr_release(hv, ch);
	/* Mirror the normal consume tail for the held entry. */
	svc_replay_note(ch, idx, put);
	ch->last_get = (idx + 1) % ch->gpfifo_entries;
	ch->rescue_fail = 0;
	ch->defer_since = 0;
	/*
	 * GRFIX FIX1c (r214): do NOT reset the per-launch bound record
	 * here. This consume can belong to a different entry than the held
	 * launch, and resetting on every consume re-armed the bound before
	 * it could pass (r214: 420 re-holds, GRFILL-EXPIRED=0 over 220 s).
	 * The record is keyed by the launch push VA; it resets only on
	 * channel (re)registration or the session diag reset.
	 */
	ch->submissions++;
	svc.gpfifo_entries_done++;
	if (ch->engine_type && ch->expected_sem_payload)
		ch->expected_sem_payload++;
	ch->last_rel_va = svc_fwd_hold.last_rel_va;
	{
		u32 g = ch->last_get;

		svc_write_ap(hv, ch->userd_pa + SVC_USERD_GP_GET,
			     ch->userd_as, &g, sizeof(g));
	}
	svc_fwd_hold_clear();
	return true;
}

/*
 * Is this mdev still on the driver list with an open VFIO device? Decides
 * whether a hold that names it can still be resolved through it: a removed
 * device must never be dereferenced (its struct can be freed before the next
 * pump pass would see the hold). Pointer comparisons only - safe to call
 * with a possibly-stale pointer.
 */
static bool svc_vgpu_open(const struct nv_vgpu_device *vgpu)
{
	struct nv_vgpu_device *d;
	bool open = false;

	if (!vgpu)
		return false;
	mutex_lock(&nv_vgpu_driver.lock);
	list_for_each_entry(d, &nv_vgpu_driver.devices, list) {
		if (d == vgpu && atomic_read(&d->vfio_dev_open_count) > 0) {
			open = true;
			break;
		}
	}
	mutex_unlock(&nv_vgpu_driver.lock);
	return open;
}

/*
 * Channel vanished while a hold was active. Any resolved hold (completed,
 * aborted, failed or expired) applies the recorded releases through a shim
 * channel - holds exist only for CE channels and the vanished channel object
 * is not required. A copy that did not complete successfully is no longer
 * dropped: the releases land through the same bounded, forward-only apply, so
 * a decoded release is never lost to a hardware copy that did not run. The
 * stored engage-time device is preferred over the caller's so the releases
 * never land in a different device's address space.
 */
static void svc_fwd_hold_gone_finish(struct nv_vgpu_device *vgpu)
{
	struct nv_vgpu_device *hv = svc_fwd_hold.vgpu ?
				    svc_fwd_hold.vgpu : vgpu;
	static struct svc_channel shim; /* single-threaded service path; BSS to
					  * keep the 16 KB kernel stack safe
					  * after the channel struct grew */
	bool done = smp_load_acquire(&svc_fwd_req.done);
	bool aborted = READ_ONCE(svc_fwd_hold.aborted);

	if (svc_fwd_hold.vgpu && !svc_vgpu_open(svc_fwd_hold.vgpu)) {
		/*
		 * The owning mdev was removed mid-hold (the mdev cleanup path
		 * already released its session state): its guest can never
		 * observe the releases and dereferencing the device would be a
		 * use-after-free. Drop the hold; the request slot frees for the
		 * next guest.
		 */
		svc.fwd_hold_canceled++;
		svc_fwd_hold_clear();
		return;
	}
	if (!done && !aborted && !svc_fwd_hold_expired())
		return;
	/*
	 * P6b wave 2: author the skipped data once first unless the hardware
	 * copy itself completed successfully.
	 */
	if (!(done && svc_fwd_req.hw_rc == 0))
		svc_fwd_hold_soft_copy(hv);
	if (hv) {
		memset(&shim, 0, sizeof(shim));
		shim.valid = true;
		shim.h_object = svc_fwd_hold.ch_handle;
		shim.engine_type = svc_fwd_hold.engine_type;
		svc_fwd_rel_apply_all(hv, &shim, svc_fwd_hold.rel,
				      svc_fwd_hold.nrel);
	}
	if (done && svc_fwd_req.hw_rc == 0) {
		svc.fwd_rel_applied++;
	} else {
		/*
		 * No successful hardware copy ever engaged (failed,
		 * aborted or the bounded window expired): the recorded
		 * releases were applied directly above, exactly once.
		 */
		svc_fwd_hold_direct_note();
		svc.fwd_rel_fallback++;
		svc.fwd_hold_canceled++;
		if (!done)
			svc.fwd_hold_timeouts++;
	}
	/*
	 * P6c: a vanished channel cannot run the relay verification edge; a
	 * relayed set falls back to the software path (which is exactly-once
	 * against the engine's forward write).
	 */
	if (svc_fwd_hold.relay_armed)
		svc.fwd_relay_fallback++;
	svc_fwd_hold_clear();
}

/* Service-thread stop path: apply whatever is still held, best-effort. */
static void svc_fwd_hold_stop_flush(struct nv_vgpu_device *vgpu)
{
	struct nv_vgpu_device *hv = svc_fwd_hold.vgpu ?
				    svc_fwd_hold.vgpu : vgpu;
	static struct svc_channel shim; /* single-threaded service path; BSS to
					  * keep the 16 KB kernel stack safe
					  * after the channel struct grew */
	bool done;

	if (!svc_fwd_hold.active)
		return;
	/*
	 * A hold whose owning mdev is already gone must never be dereferenced:
	 * drop it (the guest cannot observe the releases anyway).
	 */
	if (svc_fwd_hold.vgpu && !svc_vgpu_open(svc_fwd_hold.vgpu)) {
		svc.fwd_hold_canceled++;
		svc_fwd_hold_clear();
		return;
	}
	done = smp_load_acquire(&svc_fwd_req.done);
	/*
	 * P6b wave 2: the backend is going away; a skipped candidate whose
	 * hardware copy did not complete successfully is authored by one
	 * software copy before the best-effort release apply.
	 */
	if (!(done && svc_fwd_req.hw_rc == 0))
		svc_fwd_hold_soft_copy(hv);
	if (hv) {
		memset(&shim, 0, sizeof(shim));
		shim.valid = true;
		shim.h_object = svc_fwd_hold.ch_handle;
		shim.engine_type = svc_fwd_hold.engine_type;
		svc_fwd_rel_apply_all(hv, &shim, svc_fwd_hold.rel,
				      svc_fwd_hold.nrel);
	}
	if (done && svc_fwd_req.hw_rc == 0) {
		svc.fwd_rel_applied++;
	} else {
		svc_fwd_hold_direct_note();
		svc.fwd_rel_fallback++;
	}
	if (svc_fwd_hold.relay_armed)
		svc.fwd_relay_fallback++;
	svc_fwd_hold_clear();
}

static void svc_gr_req_bridge_fallback(struct nv_vgpu_device *vgpu);

/*
 * GR branch of the forwarding work item (gsp_phys_gr_forward=1 only). The
 * request already resolved every launch page's guest VA->PA on the service
 * thread; here each PA is turned into an HPA (SYS through the guest-RAM
 * backing, VID through the BAR1 shadow), the captured inline bytes are handed
 * to the backend for its Tier-2 shadow pages and the whole launch is
 * submitted through gsp_phys_backend_guest_gr_submit(). On any failure the
 * host CUDA bridge is offered the launch once (the forward -> bridge ->
 * software fallback order), then the pump's hold applies the recorded
 * releases. Runs on the gsp-phys-work item with the same lock discipline as
 * the CE branch.
 */
static void svc_fwd_gr_work(void)
{
	/*
	 * Static: the ordered gsp-phys-work queue runs one item at a time and
	 * the GR page array is ~0.4 KB; keeping it off the stack keeps the
	 * frame under the kernel's warning bound (same reason as the ops array
	 * in svc_decode_stream).
	 */
	static struct gsp_phys_gr_page pages[SVC_GR_PAGES_MAX];
	static struct gsp_phys_gr_data_page data[SVC_GR_DATA_MAX];
	static struct gsp_phys_gr_data_win data_wins[SVC_GR_DATA_WINS_MAX];
	struct gsp_phys_gr_submit gs;
	struct gsp_phys_backend_copy_result cp = { 0 };
	u64 rel_hpa = 0;
	u32 off = 0, i;
	/* GRVAUDIT: aggregated from the data[]-build loop below (first
	 * problem page in ga_va/ga_used/ga_led; 0 while clean). */
	u32 ga_unlanded = 0, ga_ptebad = 0;
	u64 ga_va = 0, ga_used = 0, ga_led = 0;
	int hw_rc;

	memset(&gs, 0, sizeof(gs));
	memset(pages, 0, sizeof(pages));

	for (i = 0; i < svc_fwd_req.gr_n_pages; i++) {
		const struct svc_gr_page *pg = &svc_fwd_req.gr_pages[i];
		u8 kind = (pg->ap == SVC_APERTURE_FB) ?
			  SVC_APERTURE_FB : SVC_APERTURE_SYS;
		u64 hpa = 0;

		if (pg->pa) {
			if (svc_fwd_operand_hpa(svc_fwd_req.vgpu, kind, pg->pa,
						0, SEMA_PAGE_SIZE, &hpa,
						&off) || off) {
				hpa = 0;
				svc.fwd_guest_resolve_fail++;
			}
		}
		pages[i].guest_va = pg->va;
		pages[i].hpa = hpa;
		pages[i].qmd_word = pg->qmd_word;
	}

	if (svc_fwd_req.gr_rel_va &&
	    (svc_fwd_req.gr_rel_flags & SVC_GR_REL_ONE_WORD) &&
	    !(svc_fwd_req.gr_rel_flags & SVC_GR_REL_REDUCTION) &&
	    (svc_fwd_req.gr_rel_flags & SVC_GR_REL_ENABLE)) {
		u32 roff = (u32)(svc_fwd_req.gr_rel_va &
				 (SEMA_PAGE_SIZE - 1));
		u8 rel_kind = (svc_fwd_req.gr_rel_ap == SVC_APERTURE_FB) ?
			      SVC_APERTURE_FB : SVC_APERTURE_SYS;
		bool rel_unobserved = false;

		if (svc_fwd_req.gr_rel_pa &&
		    (svc_fwd_operand_hpa(svc_fwd_req.vgpu, rel_kind,
					 svc_fwd_req.gr_rel_pa, 0,
					 SEMA_PAGE_SIZE, &rel_hpa, &off) ||
		     off))
			rel_hpa = 0;
		/*
		 * Forward-only: a release word already at/ahead of the payload
		 * means the engine would author nothing this launch; point
		 * release0 at the module semaphore instead so the host still
		 * observes completion.
		 *
		 * STALLFREE: when the guest page could not be targeted at all
		 * (unresolved release PA or HPA), the engine's completion will
		 * land only on the module semaphore and the guest QMD word
		 * stays behind - a launch whose client would otherwise wait
		 * forever even on a SUCCESSFUL submit. Record it so the pump's
		 * bounded outcome check authors the word in software (the
		 * same write the hold's success edge performs). A resolved
		 * page whose word is already ahead needs nothing.
		 */
		if (rel_hpa) {
			if (READ_ONCE(*(u32 *)((u8 *)__va(rel_hpa) + roff)) >=
			    svc_fwd_req.gr_rel_payload)
				rel_hpa = 0;
		} else {
			rel_unobserved = true;
		}
		svc_fwd_req.gr_rel_unobserved = rel_unobserved;
		/*
		 * r633 diag: the release0 resolution chain, so a redirect
		 * ("release0 could not target the guest page") names its cause
		 * (rel_pa unresolved at capture vs HPA unresolved here vs the
		 * forward-only zeroing). Bounded.
		 */
		{
			static u32 gr_relhpa_log;

			if (gr_relhpa_log < 32) {
				gr_relhpa_log++;
				pr_info("vgsp-work: gr-rel0 va=0x%llx pa=0x%llx ap=%u hpa=0x%llx off=%u word=%08x pay=%u unobs=%d\n",
					svc_fwd_req.gr_rel_va,
					svc_fwd_req.gr_rel_pa,
					svc_fwd_req.gr_rel_ap, rel_hpa, roff,
					rel_hpa ? READ_ONCE(*(u32 *)((u8 *)__va(rel_hpa) + roff)) : 0,
					svc_fwd_req.gr_rel_payload,
					rel_unobserved ? 1 : 0);
			}
		}
	}

	gs.qmd = svc_fwd_req.gr_qmd;
	gs.qmd_words = SVC_GR_QMD_WORDS;
	gs.qmd_va = svc_fwd_req.gr_qmd_dev_va;
	gs.qmd_hpa = 0;
	if (svc_fwd_req.gr_qmd_pa) {
		u8 qkind = (svc_fwd_req.gr_qmd_ap == SVC_APERTURE_FB) ?
			   SVC_APERTURE_FB : SVC_APERTURE_SYS;
		u64 qhpa = 0;
		u32 qoff = 0;

		if (!svc_fwd_operand_hpa(svc_fwd_req.vgpu, qkind,
					 svc_fwd_req.gr_qmd_pa, 0,
					 SEMA_PAGE_SIZE, &qhpa, &qoff) && !qoff)
			gs.qmd_hpa = qhpa;
	}
	gs.n_data = 0;
	for (i = 0; i < svc_fwd_req.gr_n_data; i++) {
		const struct svc_gr_data *dg = &svc_fwd_req.gr_data[i];
		u8 dkind = (dg->ap == SVC_APERTURE_FB) ?
			   SVC_APERTURE_FB : SVC_APERTURE_SYS;
		u64 dhpa = 0;
		u32 doff = 0;

		if (dg->shadow) {
			/*
			 * r632: the page was served from the VA shadow lane
			 * (no resolver and no landing answered for it). The
			 * shadow page is the page's storage: hand its host
			 * address to the bounce machinery exactly like a
			 * resolved guest page. The copy-in stages the client's
			 * own bytes (H2D'd or zeroed) from it, and the
			 * copy-out writes the engine's results back into it -
			 * the same page the D2H copies read through the
			 * shadow-first rule. Module-owned memory throughout;
			 * no guest page is involved.
			 */
			struct svc_vas_rec *vr = svc_vas_find(dg->va);

			if (!vr || !vr->data)
				continue;
			dhpa = (u64)virt_to_phys(vr->data) &
			       ~(u64)(SEMA_PAGE_SIZE - 1);
			dkind = SVC_APERTURE_SYS;
		} else {
			if (!dg->pa)
				continue;
			if (svc_fwd_operand_hpa(svc_fwd_req.vgpu, dkind,
						dg->pa, 0, SEMA_PAGE_SIZE,
						&dhpa, &doff) || doff)
				continue;
		}
		if (gs.n_data >= SVC_GR_DATA_MAX)
			break;
		data[gs.n_data].va = dg->va;
		data[gs.n_data].hpa = dhpa;
		data[gs.n_data].reloc_va = dg->reloc_va;
		/*
		 * r348 diagnostic: the last 32 high-VA data pages (the output
		 * operands live there) with the exact (gpa, ap) -> hpa the
		 * writeback will use - comparable against the D2H read's
		 * resolution line (sema-bigcopy) for the same VA.
		 */
		if (dg->va >= SVC_VAS_FLOOR &&
		    i + 32 >= svc_fwd_req.gr_n_data)
			pr_info("svc-fwd-hpa: va=0x%llx gpa=0x%llx ap=%u hpa=0x%llx bi=%u\n",
				dg->va, dg->pa, dg->ap, dhpa, i);
		/*
		 * GRVAUDIT (diagnostic only): audit the m180 landing
		 * authority against the PA this submit will put on the wire
		 * for every tracked data page - the data[]/n_data set the
		 * backend's NOWRITE analysis later enumerates. The lookup
		 * runs BEFORE the store underneath re-records this launch's
		 * own landing, so it reads the pre-existing authority:
		 * unlanded = no landing recorded for this VA at submit;
		 * pte_bad  = a landing exists on a different page/aperture
		 * than the PA the submit path computed/used. Pages below
		 * SVC_VAS_FLOOR are outside the ledger's domain (all store
		 * sites gate on the floor) and are not classified.
		 */
		if (dg->va >= SVC_VAS_FLOOR) {
			u64 lpa = 0;
			u32 lap = 0;

			if (svc_ledger_lookup(dg->va, &lpa, &lap)) {
				ga_unlanded++;
				if (!ga_va) {
					ga_va = dg->va;
					ga_used = dg->pa;
					ga_led = 0;
				}
			} else if ((lpa & ~(u64)(SEMA_PAGE_SIZE - 1)) !=
				   (dg->pa & ~(u64)(SEMA_PAGE_SIZE - 1)) ||
				   (u32)lap != (u32)dkind) {
				ga_ptebad++;
				if (!ga_va) {
					ga_va = dg->va;
					ga_used = dg->pa;
					ga_led = lpa;
				}
			}
		}
		/*
		 * r233 READ-DIVERGE-WIT: the engine's read of this VA uses
		 * exactly what the fill resolved (dg->pa: the page whose
		 * content was copied into the bounce). The copy paths (H2D
		 * writes, D2H reads) resolve independently through
		 * svc_op_translate/ledger. For small launches (the probe
		 * class) compare the three for the first recs and flag any
		 * page-level split - the direct witness for a read/write
		 * permutation. Bounded: first 8 recs, 4 lines per launch,
		 * boot budget 128.
		 */
		if (svc_fwd_req.gr_n_data <= 1024u && i < 8u &&
		    svc_readdiv_log < 128u) {
			u64 opa = 0, lpa2 = 0;
			u32 oap = 0, lap2 = 0;
			bool op_miss, have_led;

			op_miss = svc_op_translate(svc_fwd_req.vgpu, dg->va,
						   &opa, &oap) != 0;
			have_led = !svc_ledger_lookup(dg->va, &lpa2, &lap2);
			if (op_miss || (!op_miss &&
					(opa & ~(u64)(SEMA_PAGE_SIZE - 1)) !=
					(dg->pa & ~(u64)(SEMA_PAGE_SIZE - 1))) ||
			    (have_led &&
			     (lpa2 & ~(u64)(SEMA_PAGE_SIZE - 1)) !=
			     (dg->pa & ~(u64)(SEMA_PAGE_SIZE - 1)))) {
				svc_readdiv_log++;
				pr_info("vgsp-gr: READ-DIVERGE-WIT va=0x%llx fill_pa=0x%llx op_pa=0x%llx op_src=%u op_rc=%d ledger_pa=0x%llx%s\n",
					dg->va, dg->pa, opa,
					op_miss ? 0xffffffffu : svc.op_tr_src,
					op_miss ? -ENOENT : 0,
					have_led ? lpa2 : 0,
					op_miss ? " (op-miss)" : "");
			}
		}
		/*
		 * C3 (data class): after the run the backend copies this
		 * page's results back to dg->pa (gsp_phys_booter.c copy-out).
		 * Record that page as the truth for this VA so the guest's
		 * D2H read of an engine-authored output follows the page the
		 * results actually landed on, whatever a later resolver says
		 * (atomics: engine ran, readback read a different page).
		 */
		if (dg->va >= SVC_VAS_FLOOR)
			svc_ledger_store(dg->va, dg->pa, dkind);
		gs.n_data++;
	}
	gs.data = data;
	gs.n_data_wins = svc_fwd_req.gr_n_data_wins;
	for (i = 0; i < svc_fwd_req.gr_n_data_wins; i++) {
		data_wins[i].va_base = svc_fwd_req.gr_data_wins[i].va_base;
		data_wins[i].reloc_base =
			svc_fwd_req.gr_data_wins[i].reloc_base;
	}
	gs.data_wins = data_wins;
	gs.pages = pages;
	gs.n_pages = svc_fwd_req.gr_n_pages;
	gs.inl = (const struct gsp_phys_gr_inline *)svc_fwd_req.gr_inline;
	gs.n_inl = svc_fwd_req.gr_n_inline;
	if (gs.n_inl > GSP_PHYS_GR_MAX_INLINE)
		gs.n_inl = GSP_PHYS_GR_MAX_INLINE;
	gs.rel_hpa = rel_hpa;
	gs.rel_off = (u32)(svc_fwd_req.gr_rel_va & (SEMA_PAGE_SIZE - 1));
	gs.rel_payload = svc_fwd_req.gr_rel_payload;
	/*
	 * r378: carry the release VA so the backend can re-validate the
	 * release-word write targets (zero-on-retry, restore-on-accept)
	 * through gsp_sema_gr_write_guard before they land.
	 */
	gs.rel_va = svc_fwd_req.gr_rel_va;
	gs.sem_hpa = 0;
	gs.sem_off = 0;
	gs.sem_payload = 0;
	gs.push_va = svc_fwd_req.gr_push_va;
	gs.push_len = svc_fwd_req.gr_push_len;
	gs.raw = svc_fwd_req.gr_raw;
	gs.raw_words = svc_fwd_req.gr_push_n;
	gs.raw_qmd_hdr = svc_fwd_req.gr_push_qmd_hdr;
	gs.raw_qmd_end = svc_fwd_req.gr_push_qmd_end;
	gs.h_object = svc_fwd_req.gr_h_object;

	/*
	 * GRVAUDIT: one line per launch (n_data matches the backend
	 * NOWRITE line's req->n_data); nonzero counts always log, an
	 * all-clean audit logs once per 50 launches.
	 */
	svc_grvaudit_launches++;
	if (ga_unlanded || ga_ptebad || !(svc_grvaudit_launches % 50u))
		pr_info("vgsp-gr: GRVAUDIT n_data=%u unlanded=%u pte_bad=%u sample_va=0x%llx pa_used=0x%llx ledger_pa=0x%llx\n",
			gs.n_data, ga_unlanded, ga_ptebad,
			ga_va, ga_used, ga_led);

	hw_rc = gsp_phys_backend_guest_gr_submit(&gs, &cp);
	/*
	 * r420b: the backend redirected the launch's QMD release0 to the
	 * module semaphore (rel_mod=1 or no targetable guest release page), so
	 * the ENGINE never writes the guest's own QMD release word. Treat the
	 * word as unobserved so the bounded outcome check (and the hold's
	 * edges) author it in software on every outcome; without this a
	 * rel_mod=1 launch with no deferred release records is never completed
	 * on the guest word and the client hangs (the r414 saxpy stall).
	 */
	if (cp.qmd_rel_redirected)
		svc_fwd_req.gr_rel_unobserved = true;
	if (!hw_rc) {
		svc.fwd_gr_ok++;
	} else {
		svc.fwd_gr_fallback++;
		if (hw_rc == -ETIMEDOUT) {
			svc.fwd_gr_timeout++;
			if (cp.fault.valid)
				svc.fwd_gr_fault++;
		}
		if ((svc.fwd_gr_fallback & SVC_FWD_LOG_MASK) == 1)
			pr_info("vgsp-work: GR forward failed rc=%d h=0x%x push=0x%llx; falling back to the CUDA bridge (req=%llu ok=%llu fallback=%llu)\n",
				hw_rc, svc_fwd_req.gr_h_object,
				svc_fwd_req.gr_push_va, svc.fwd_gr_req,
				svc.fwd_gr_ok, svc.fwd_gr_fallback);
		svc_gr_req_bridge_fallback(svc_fwd_req.vgpu);
	}

	svc_fwd_req.fault = cp.fault;
	svc_fwd_req.hw_rc = hw_rc;
	/*
	 * done before INFLIGHT: a reuser that acquires the bit can never
	 * overwrite the slot before this outcome is visible.
	 */
	smp_store_release(&svc_fwd_req.done, true);
	clear_bit_unlock(SVC_FWD_INFLIGHT, &svc_fwd_state);
	{
		struct task_struct *task = READ_ONCE(svc.task);

		if (task)
			wake_up_process(task);
	}
}

static void svc_fwd_work_fn(struct work_struct *work)
{
	bool guest = svc_fwd_req.guest;
	u64 src_va = 0, dst_va = 0, sem_va = 0;
	u32 bytes = 0;
	unsigned long start = jiffies;
	int ret;
	int hw_rc = 0;

	/* GR forwarding requests take their own branch and outcome shape. */
	if (svc_fwd_req.gr) {
		svc_fwd_gr_work();
		return;
	}

	/*
	 * P6b wave 1: try the guest hardware copy first when the pump marked
	 * this request guest. P6b wave 1.5: when the request's releases are
	 * held (defer), a guest failure never falls back to the ladder copy -
	 * hw_rc/done tell the pump, which applies the releases itself (on
	 * success or on the bounded fallback). Without defer every wave-1
	 * behavior is unchanged. The request slot is stable here: the
	 * INFLIGHT bit is held and svc_fwd_request refuses a new request
	 * while a hold is active.
	 */
	if (guest) {
		u64 src_hpa = 0, dst_hpa = 0, sem_hpa = 0;
		u32 src_off = 0, dst_off = 0, sem_off = 0;
		struct gsp_phys_backend_copy_result cp = { 0 };
		int src_rc, dst_rc, sem_rc = 0;
		bool resolved;

		src_rc = svc_fwd_operand_hpa(svc_fwd_req.vgpu,
					     svc_fwd_req.src_kind,
					     svc_fwd_req.src_page,
					     svc_fwd_req.src_off,
					     svc_fwd_req.bytes, &src_hpa,
					     &src_off);
		dst_rc = svc_fwd_operand_hpa(svc_fwd_req.vgpu,
					     svc_fwd_req.dst_kind,
					     svc_fwd_req.dst_page,
					     svc_fwd_req.dst_off,
					     svc_fwd_req.bytes, &dst_hpa,
					     &dst_off);
		resolved = !src_rc && !dst_rc;
		/*
		 * P6c: resolve the selected relay target to an HPA with the
		 * same operand resolver. A failure is not fatal - hw_rc is
		 * forced to an error so the hold applies the software
		 * release exactly as wave 1.5 (never lost, never duplicated).
		 */
		if (svc_fwd_req.relay)
			sem_rc = svc_fwd_operand_hpa(svc_fwd_req.vgpu,
						     svc_fwd_req.relay_kind,
						     svc_fwd_req.relay_page,
						     svc_fwd_req.relay_off, 4,
						     &sem_hpa, &sem_off);
		if (resolved) {
			if (svc_fwd_req.relay && !sem_rc) {
				hw_rc = gsp_phys_backend_guest_ce_copy_ex(
					src_hpa, src_off, dst_hpa, dst_off,
					svc_fwd_req.bytes,
					GSP_PHYS_BACKEND_WORK_POLL_MS,
					sem_hpa, sem_off,
					svc_fwd_req.relay_payload, &cp);
				svc_fwd_req.relay_sem = cp.sem_value;
				svc_fwd_req.relay_elapsed_ms = cp.elapsed_ms;
				svc_fwd_req.relay_done = (hw_rc == 0);
				/*
				 * P6c C3: carry the timeout drain's decoded fault
				 * to the hold (published before the done release
				 * below).
				 */
				svc_fwd_req.fault = cp.fault;
			} else if (svc_fwd_req.relay) {
				hw_rc = -EINVAL;
				svc.fwd_relay_resolve_fail++;
				if (svc.fwd_relay_resolve_fail <= 16)
					pr_info("vgsp-work: relay semaphore resolve failed: kind=%u page=0x%llx off=%u rc=%d; software release stays authoritative\n",
						svc_fwd_req.relay_kind,
						svc_fwd_req.relay_page,
						svc_fwd_req.relay_off, sem_rc);
			} else {
				hw_rc = gsp_phys_backend_guest_ce_copy(
					src_hpa, src_off, dst_hpa, dst_off,
					svc_fwd_req.bytes,
					GSP_PHYS_BACKEND_WORK_POLL_MS);
			}
			if (!hw_rc) {
				svc.fwd_guest_ok++;
				if (!svc_fwd_req.defer) {
					clear_bit_unlock(SVC_FWD_INFLIGHT,
							 &svc_fwd_state);
					return;
				}
			}
		} else {
			hw_rc = src_rc ? src_rc : dst_rc;
			svc.fwd_guest_resolve_fail++;
			svc.fwd_guest_resolve_log++;
			if (svc.fwd_guest_resolve_log <= 16)
				pr_info("vgsp-work: guest candidate resolve failed: src kind=%u pa=0x%llx off=%u rc=%d dst kind=%u pa=0x%llx off=%u rc=%d vgpu=%d bytes=%u\n",
					svc_fwd_req.src_kind,
					svc_fwd_req.src_page,
					svc_fwd_req.src_off, src_rc,
					svc_fwd_req.dst_kind,
					svc_fwd_req.dst_page,
					svc_fwd_req.dst_off, dst_rc,
					svc_fwd_req.vgpu ? 1 : 0,
					svc_fwd_req.bytes);
		}
		if (svc_fwd_req.defer) {
			/*
			 * Withheld releases: publish the outcome to the pump
			 * and wake it; the service thread applies the recorded
			 * releases (success or bounded fallback) and mirrors
			 * the normal consume tail.
			 */
			if (hw_rc) {
				svc.fwd_guest_fallback++;
				if ((svc.fwd_guest_fallback & SVC_FWD_LOG_MASK) == 1)
					pr_info("vgsp-work: guest copy failed rc=%d, held releases will be applied by the service (req=%llu ok=%llu fallback=%llu resolve_fail=%llu)\n",
						hw_rc, svc.fwd_guest_req,
						svc.fwd_guest_ok,
						svc.fwd_guest_fallback,
						svc.fwd_guest_resolve_fail);
			}
			svc_fwd_req.hw_rc = hw_rc;
			/*
			 * done before INFLIGHT: a reuser that acquires the bit
			 * can never overwrite the slot before this outcome is
			 * visible.
			 */
			smp_store_release(&svc_fwd_req.done, true);
			clear_bit_unlock(SVC_FWD_INFLIGHT, &svc_fwd_state);
			{
				struct task_struct *task = READ_ONCE(svc.task);

				if (task)
					wake_up_process(task);
			}
			return;
		}
		svc.fwd_guest_fallback++;
		if ((svc.fwd_guest_fallback & SVC_FWD_LOG_MASK) == 1)
			pr_info("vgsp-work: guest copy fell back to the ladder copy (req=%llu ok=%llu fallback=%llu resolve_fail=%llu)\n",
				svc.fwd_guest_req, svc.fwd_guest_ok,
				svc.fwd_guest_fallback,
				svc.fwd_guest_resolve_fail);
	}

	/*
	 * Re-resolve the ladder operands on the work item: the backend may
	 * have gone away between the pump's gate and this run. A false return
	 * means no module buffer is usable; drop without touching anything.
	 */
	if (!gsp_phys_backend_work_operands(&src_va, &dst_va, &sem_va,
					    &bytes)) {
		svc_fwd_dropped++;
		if ((svc_fwd_dropped & SVC_FWD_LOG_MASK) == 1)
			pr_info("vgsp-work: shadow copy dropped before submit (backend not ready) dropped=%llu\n",
				svc_fwd_dropped);
		clear_bit_unlock(SVC_FWD_INFLIGHT, &svc_fwd_state);
		return;
	}

	ret = gsp_phys_backend_ce_copy_submit(src_va, dst_va, sem_va, bytes,
					      GSP_PHYS_BACKEND_WORK_POLL_MS);
	if (!ret)
		pr_info("vgsp-work: REAL CE COPY OK bytes=%u elapsed=%u ms (requests=%llu dropped=%llu)\n",
			bytes, jiffies_to_msecs(jiffies - start),
			svc_fwd_requests, svc_fwd_dropped);
	/* Timeout/refusal counters and their rate-limited logs are in the
	 * submit; the software release has already run either way. */

	clear_bit_unlock(SVC_FWD_INFLIGHT, &svc_fwd_state);
}

static DECLARE_WORK(svc_fwd_work, svc_fwd_work_fn);

/*
 * P6c completion relay: pick the ONE deferred release record this request's
 * hardware copy may author. Only a deferred guest request whose records were
 * armed can relay, and only a record whose record-time resolution succeeded
 * (tgt_ok) qualifies; the push-ending LAUNCH record is preferred (it is the
 * completion edge the guest tracker waits on), else the last eligible record.
 * Fail-open: no eligible record leaves req->relay false and the whole release
 * set stays software-applied. Service-thread only; called with the request
 * slot's INFLIGHT bit held, before queue_work.
 */
static void svc_fwd_relay_select(struct svc_fwd_req *req)
{
	int i;

	req->relay = false;
	req->relay_index = 0;
	req->relay_kind = 0;
	req->relay_page = 0;
	req->relay_off = 0;
	req->relay_payload = 0;

	if (!req->defer || !gsp_phys_relay_enabled())
		return;
	for (i = (int)svc_fwd_rel_n - 1; i >= 0; i--) {
		if (svc_fwd_rel[i].kind == SVC_FWD_REL_LAUNCH &&
		    svc_fwd_rel[i].tgt_ok) {
			req->relay = true;
			req->relay_index = (u8)i;
			req->relay_kind = svc_fwd_rel[i].tgt_kind;
			req->relay_page = svc_fwd_rel[i].tgt_page;
			req->relay_off = svc_fwd_rel[i].tgt_off;
			req->relay_payload = svc_fwd_rel[i].payload;
			svc.fwd_relay_requested++;
			return;
		}
	}
	for (i = (int)svc_fwd_rel_n - 1; i >= 0; i--) {
		if (svc_fwd_rel[i].tgt_ok) {
			req->relay = true;
			req->relay_index = (u8)i;
			req->relay_kind = svc_fwd_rel[i].tgt_kind;
			req->relay_page = svc_fwd_rel[i].tgt_page;
			req->relay_off = svc_fwd_rel[i].tgt_off;
			req->relay_payload = svc_fwd_rel[i].payload;
			svc.fwd_relay_requested++;
			return;
		}
	}
}

/*
 * GR request page collection: append (dedupe) one launch page, resolving its
 * guest VA->PA on the service thread now (the work item only does PA->HPA).
 * An unresolved page keeps pa=0; whether that is fatal is decided by
 * svc_gr_req_fill from its QMD pointer association and the captured inline
 * bytes. Overflow is a failure (fail-closed), not a silent drop.
 */
static const char *svc_gr_src_probe(struct nv_vgpu_device *vgpu, u64 va,
				    u64 *pa_out, u32 *ap_out);
static void svc_gr_page_note(struct nv_vgpu_device *vgpu, u64 va, u32 qmd_word)
{
	u64 page = va & ~(u64)(SEMA_PAGE_SIZE - 1);
	u64 pa = 0;
	u32 ap = 0;
	u32 i;
	/* r372 diagnostic: which branch resolved this launch page. */
	const char *src = "?";

	if (!page)
		return;
	for (i = 0; i < svc_fwd_req.gr_n_pages; i++) {
		if (svc_fwd_req.gr_pages[i].va != page)
			continue;
		if (svc_fwd_req.gr_pages[i].qmd_word == SVC_GR_QMD_WORD_NONE &&
		    qmd_word != SVC_GR_QMD_WORD_NONE)
			svc_fwd_req.gr_pages[i].qmd_word = qmd_word;
		return;
	}
	if (svc_fwd_req.gr_n_pages >= SVC_GR_PAGES_MAX) {
		svc_fwd_req.gr_page_overflow = true;
		return;
	}
	i = svc_fwd_req.gr_n_pages++;
	svc_fwd_req.gr_pages[i].va = page;
	svc_fwd_req.gr_pages[i].qmd_word = qmd_word;
	/*
	 * m181 (relocation/ledger unification): the unified landing table is
	 * the authority for a page a host write already landed on. The CE
	 * inline writes that author these launch pages (param, program,
	 * constant banks, inline destinations) go through
	 * svc_grce_inline_write(), which records its landing. The backend's
	 * QMD relocation reads the page content through pg->pa (win0 shadow
	 * copy) and the m129 mirror patches that same page, so resolving
	 * independently here could hand the engine a stale page whose
	 * pointer values are not this launch's VAs: the relocation then
	 * matches nothing, the engine executes against unrelocated guest VAs
	 * it cannot walk, and the grid aborts silently (zero stores, ack
	 * still delivered) - the cross-session zero-write class - or runs on
	 * the previous client's parameters (the multi-page wrongness).
	 * Resolve once, from the table, and record the independent answer as
	 * stale when it differs.
	 */
	{
		u64 lpa = 0;
		u32 lap = 0;

		/*
		 * r372 pin-wins: a live injected pin is the guest's newest
		 * statement about this VA. If it disagrees with the landing
		 * table, the pin wins and the table is repaired (see the
		 * PIN-REPAIR note in svc_handle_map_add): the old landing was
		 * a freed page, and resolving the launch there wrote engine
		 * output onto memory the guest kernel had reused.
		 */
		{
			u64 ipa = 0;
			int iap = SVC_APERTURE_SYS;

			if (!svc_ipin_lookup(page, &ipa, &iap)) {
				u64 lpa2 = 0;
				u32 lap2 = 0;

				if (svc_ledger_lookup(page, &lpa2, &lap2) ||
				    ((lpa2 & ~(u64)(SEMA_PAGE_SIZE - 1)) !=
				     (ipa & ~(u64)(SEMA_PAGE_SIZE - 1))) ||
				    (u32)lap2 != (u32)iap) {
					svc_ledger_pin_repairs++;
					if (svc_ledger_pin_repairs <= 32)
						pr_info("sema-ledger: PIN-WINS note va=0x%llx ledger=0x%llx/%u pin=0x%llx/%d\n",
							page, lpa2, lap2, ipa, iap);
					svc_ledger_store(page,
							 ipa & ~(u64)(SEMA_PAGE_SIZE - 1),
							 (u32)iap);
				}
				svc_fwd_req.gr_pages[i].pa =
					ipa & ~(u64)(SEMA_PAGE_SIZE - 1);
				svc_fwd_req.gr_pages[i].ap = (u8)iap;
				svc_pin_store(page,
					      ipa & ~(u64)(SEMA_PAGE_SIZE - 1),
					      iap);
				src = "ipin";
				goto note_done;
			}
		}
		if (!svc_ledger_lookup(page, &lpa, &lap)) {
			u64 rpa = 0;
			u32 rap = 0;
			const char *rsrc = svc_gr_src_probe(vgpu, page, &rpa,
							    &rap);

			if (rpa &&
			    ((lpa & ~(u64)(SEMA_PAGE_SIZE - 1)) !=
			       (rpa & ~(u64)(SEMA_PAGE_SIZE - 1)) ||
			     (u32)lap != (u32)rap)) {
				svc_ledger_reloc_diverges++;
				if (svc_ledger_reloc_diverges <= 16)
					pr_info("sema-ledger: RELOC-DIVERGE va=0x%llx ledger_pa=0x%llx %s_pa=0x%llx (ledger wins)\n",
						page,
						lpa & ~(u64)(SEMA_PAGE_SIZE - 1),
						rsrc, rpa &
						~(u64)(SEMA_PAGE_SIZE - 1));
			}
			svc_fwd_req.gr_pages[i].pa =
				lpa & ~(u64)(SEMA_PAGE_SIZE - 1);
			svc_fwd_req.gr_pages[i].ap = (u8)lap;
			/*
			 * Keep the pin table consistent with the authority so
			 * the win0 copy path and later resolves agree (and no
			 * stale self-pin is planted for this VA).
			 */
			svc_pin_store(page, lpa & ~(u64)(SEMA_PAGE_SIZE - 1),
				      (int)lap);
			pa = lpa;
			ap = lap;
			src = "ledger";
			goto note_done;
		}
	}
	if (svc_resolve_va(vgpu, page, &pa, &ap))
		return;
	svc_fwd_req.gr_pages[i].pa = pa & ~(u64)(SEMA_PAGE_SIZE - 1);
	svc_fwd_req.gr_pages[i].ap = (u8)svc_ap_of(ap);
	/*
	 * r370: store the landing table for EVERY launch page, not just the
	 * data-fill spans. An indirect/bank operand (the kernel's output
	 * buffer, qmd_word NONE) was resolved HERE, the engine wrote it via
	 * this hpa, the copy-out wrote it back to this hpa - and the client's
	 * D2H readback then resolved the same VA through the ledger/pin to a
	 * DIFFERENT page (an older landing), read stale zeros and the kernel
	 * looked wrong (victory_reduce sum=0 with the correct sum proven in
	 * the bounce page by OUT-PAGE-WIT). Recording this resolution makes
	 * the readback read exactly the page the engine wrote.
	 */
	svc_ledger_store(page, pa & ~(u64)(SEMA_PAGE_SIZE - 1),
			 (u32)svc_ap_of(ap));
	svc_pin_store(page, pa & ~(u64)(SEMA_PAGE_SIZE - 1),
		      (int)svc_ap_of(ap));
	src = "walk";
note_done:
	/*
	 * r372 diagnostic: the exact (pa, ap) and branch the launch page
	 * resolved through - the value the engine's hpa and the copy-out use.
	 * A D2H readback that lands elsewhere (the sum=0 class) names its
	 * disagreement against these lines.
	 */
	if (svc_gr_pagenote_log < 512) {
		svc_gr_pagenote_log++;
		pr_info("sema-gr: page-note va=0x%llx pa=0x%llx ap=%u src=%s qmd=%u\n",
			page, svc_fwd_req.gr_pages[i].pa,
			svc_fwd_req.gr_pages[i].ap, src, qmd_word);
	}
}

/* Does any captured inline write land in this page? */
static bool svc_gr_page_inline_covers(u64 page)
{
	u32 i;

	for (i = 0; i < svc_gr_cand.n_inline; i++) {
		if ((svc_gr_cand.inline_recs[i].dst_va &
		     ~(u64)(SEMA_PAGE_SIZE - 1)) == page)
			return true;
	}
	return false;
}

/*
 * Copy the current GR capture into the request slot (INFLIGHT is held). Every
 * launch page is collected and resolved; a page with no resolved PA is only
 * acceptable when a QMD pointer pair names it and captured inline bytes cover
 * it (the backend's Tier 2 relocation). Returns 0 or an errno the caller
 * falls back on.
 */
/*
 * m99: discover and resolve the forwarded kernel's guest data pages. The
 * kernel's device pointers live as values inside the param buffer (the QMD
 * word 32 page, c[0x0]); the engine executes the kernel against the guest's
 * real memory, so every data page the kernel touches must be present in the
 * engine's page tree. Scan the param page for plausible device VAs, then
 * resolve the containing 2 MB windows (one window back for negative indexing,
 * up to sixteen forward with an early stop once a window resolves nothing).
 * Resolution only happens on the service thread; the work item turns the
 * guest PAs into HPAs and the backend plants the identity PTEs.
 */
/*
 * B-2 (large-operand data path): the SVC assigns each resolved operand page
 * a reloc VA in the grown boot-planted region (the layout constants live in
 * gsp_phys_booter.h so the two sides cannot drift; gsp_phys_gr_data_region
 * selects grown vs legacy, default grown). The legacy 0x110000 window below
 * the mail page (205 data pages max, 68 per pointer) remains selectable with
 * gsp_phys_gr_data_region=0 for A/B trialing.
 */
#define SVC_GR_DATA_RELOC_BASE		GSP_PHYS_RMCALL_GR_DATA_BOUNCE_VA0
#define SVC_GR_DATA_RELOC_BASE_OLD	0x110000ULL
/*
 * Per candidate pointer, map at most this many pages from the pointer's
 * page onward. With the grown region this is a runaway guard, not a budget:
 * a cold page still stops the run (stop-on-miss below), so a real operand's
 * span is bounded by its extent. History: 64 -> 32 (m120) -> 33 (m140) under
 * the old 100-page cap -> 68 (m150, 256 KB operands under the 205-page
 * window); the old value is kept for the legacy path.
 */
#define SVC_GR_DATA_PAGES_PER_PTR	4096u
#define SVC_GR_DATA_PAGES_PER_PTR_OLD	68u
/*
 * Total operand pages the engine-visible data region can carry; derived from
 * the booter's shared constant (no drift). A cap hit is FAIL-CLOSED: the
 * fill marks the launch stalled for the hold/retry path and returns instead
 * of silently truncating later pointers - a truncated operand must never
 * reach the engine. The legacy value is the pre-B-2 window below the mail
 * page (GSP_PHYS_RMCALL_GR_MAIL_SLOT = 206).
 */
/*
 * fail4: each launch may relocate up to half of the grown region - the
 * other half is the alternate base of a concurrently in-flight launch
 * (see the per-capture base flip in svc_gr_data_fill).
 */
#define SVC_GR_DATA_BOUNCE_MAX		(GSP_PHYS_RMCALL_GR_DATA_BOUNCE_PAGES / 2u)
#define SVC_GR_DATA_BOUNCE_MAX_OLD	205u

static u32 svc_gr_data_log;	/* m142: bounded per-page attribution log */
static u32 svc_gr_src_log;	/* m150: bounded per-candidate source log */
static u32 svc_gr_shadow_fill_log;	/* r632: bounded shadow-serve log */
/*
 * r632 (the red-draw resolution class): caps on SYNTHETIC shadow pages a
 * launch may create for argument candidates whose VAs no resolver answers
 * (the output-buffer class). Existing shadow content (the client's own H2D
 * writes) serves without a quota. The per-candidate cap bounds how far a
 * span may guess past a buffer's true end (the first page past the cap ends
 * the span through the historical drop path); the per-launch cap keeps the
 * bounce window (16384 pages) safe. The real output operands are argument
 * candidates and are collected first.
 */
#define SVC_GR_SHADOW_SYNTH_PER_CAND	1024u
#define SVC_GR_SHADOW_SYNTH_MAX		4096u
static bool svc_gr_data_stalled;	/* m150: high data args unresolved */
/*
 * m156 (R1): the GR request was refused because a forward was already
 * in flight (or a release hold was active) - the launch COULD run later, so
 * the entry must be deferred, not consumed with a fabricated software
 * release. r157 streams2: kernels 2 and 3 were refused-while-busy (kernel 1
 * in flight) and soft-released 36 us later; the client read all zeros.
 */
static bool svc_gr_busy_defer;
static u64 svc_gr_hold_log;	/* m150: bounded GR-hold proof lines */
static u64 svc_gr_drop_log_va;	/* GRFIX: launch whose dropped-page detail
				 * (GRFILL-DROP) was already logged - the
				 * detail prints once per launch episode,
				 * not once per ~100 ms re-decode */

/* m150: re-arm both fill diagnostics for each client session. */
static void svc_gr_diag_reset(void)
{
	svc_gr_data_log = 0;
	svc_gr_src_log = 0;
	svc_gr_drop_log_va = 0;
}

/*
 * m150 (second-client zeros diagnosis): identify, read-only, which trusted
 * source answers a candidate VA at fill time. Mirrors svc_resolve_va's source
 * order without storing anything, so the fill's choice can be attributed in
 * the dmesg record (the second client's data VAs resolve through no source -
 * this names the one that serves the green client and the one missing).
 * Codes: 0 none, 1 ipin, 2 pin, 3 lat, 4 map, 5 published vaspace,
 * 6 discovered directory, 7 vidmem window convention.
 */
static const char *svc_gr_src_probe(struct nv_vgpu_device *vgpu, u64 va,
				    u64 *pa_out, u32 *ap_out)
{
	u64 pa = 0;
	int ap = SVC_APERTURE_SYS;
	u64 wpa;
	int wap;

	if (!svc_ipin_lookup(va, &pa, &ap)) {
		*pa_out = pa;
		*ap_out = svc_ap_of(ap);
		return "ipin";
	}
	if (!svc_pin_lookup(va, &pa, &ap)) {
		*pa_out = pa;
		*ap_out = svc_ap_of(ap);
		return "pin";
	}
	if (!svc_lat_lookup(va, &pa, &ap)) {
		*pa_out = pa;
		*ap_out = svc_ap_of(ap);
		return "lat";
	}
	if (!svc_map_lookup(va, &pa)) {
		*pa_out = pa;
		*ap_out = SVC_APERTURE_SYS;
		return "map";
	}
	wpa = 0;
	wap = SVC_APERTURE_SYS;
	if (!svc_walk_vaspaces(vgpu, va & ~0xfffULL, &wpa, &wap)) {
		*pa_out = wpa + (va & 0xfff);
		*ap_out = svc_ap_of(wap);
		return "vas";
	}
	wpa = 0;
	wap = SVC_APERTURE_SYS;
	if (!svc_walk_discovered(vgpu, va & ~0xfffULL, &wpa, &wap)) {
		*pa_out = wpa + (va & 0xfff);
		*ap_out = svc_ap_of(wap);
		return "disc";
	}
	if (va >= SVC_VIDMEM_VA_BASE &&
	    va - SVC_VIDMEM_VA_BASE + 4 <= svc_fb_shadow_size(vgpu)) {
		*pa_out = va - SVC_VIDMEM_VA_BASE;
		*ap_out = SVC_APERTURE_FB;
		return "win";
	}
	*pa_out = 0;
	*ap_out = 0;
	return "none";
}

/*
 * relfix PART 3: append one attempt to the resolver's diagnostic chain
 * ("name:rc,"). Bounded; the tail is simply dropped once full.
 */
static void svc_gr_reloc_stage_note(struct gsp_sema_gr_reloc *out,
				    const char *name, int rc)
{
	size_t n = strlen(out->stage);

	if (n + 16 >= sizeof(out->stage))
		return;
	scnprintf(out->stage + n, sizeof(out->stage) - n, "%s:%d,", name, rc);
}

/*
 * relfix (agent-A FIX A): rewrite-time GR relocation resolver (see
 * gsp_sema_service.h). Mirrors the per-page source order of the fill
 * (svc_gr_data_fill: svc_ipin_lookup -> svc_resolve_va's trusted chain ->
 * ledger) and of the read-only attribution probe svc_gr_src_probe above,
 * then applies the m180 ledger in the fill's two roles: fallback when
 * nothing above answered (the C1 landing path), and the m171 landing
 * preference for VAs at/above the ledger floor when the ledger disagrees
 * with the resolver (the skip-ahead class where a walk result is stale but
 * the landing is authoritative).
 *
 * Deliberately excluded versus svc_resolve_va: pin_store/lat_store writes,
 * svc_pd_discover and the sliced targeted RAM scan - those mutate
 * service-thread state or can block for seconds, and this runs on the GR
 * work item (process context; the page-table walks take svc.vas_lock only
 * for their publication snapshot and may sleep in vfio_dma_rw, exactly the
 * discipline the walk comment above svc_walk_vaspaces mandates).
 *
 * Every attempt is recorded in out->stage ("name:rc," chain; the resolving
 * source ends in ":0,") for the booter's RELOC-GAP-STAGE diagnostic.
 *
 * Returns 0 with out filled on a successful translation, -ENOENT on a miss
 * (caller must leave the word untouched), or a conversion errno.
 */
int gsp_sema_gr_reloc_resolve(u64 va, struct gsp_sema_gr_reloc *out)
{
	struct nv_vgpu_device *vgpu = svc_fwd_req.vgpu;
	u64 page = va & ~(u64)(SEMA_PAGE_SIZE - 1);
	u64 pa = 0, lpa = 0, hpa = 0;
	int ap = SVC_APERTURE_SYS;
	u32 lap = 0, off = 0;
	bool resolved = false;
	int rc, ret;

	if (!vgpu || !out)
		return -EINVAL;

	out->stage[0] = '\0';
	out->stage_rc = 0;

	rc = svc_ipin_lookup(page, &pa, &ap);
	svc_gr_reloc_stage_note(out, "ipin", rc);
	if (!rc)
		resolved = true;
	if (!resolved) {
		rc = svc_pin_lookup(page, &pa, &ap);
		svc_gr_reloc_stage_note(out, "pin", rc);
		if (!rc)
			resolved = true;
	}
	if (!resolved) {
		rc = svc_lat_lookup(page, &pa, &ap);
		svc_gr_reloc_stage_note(out, "lat", rc);
		if (!rc)
			resolved = true;
	}
	if (!resolved) {
		rc = svc_map_lookup(page, &pa);
		svc_gr_reloc_stage_note(out, "map", rc);
		if (!rc)
			resolved = true;
	}
	if (!resolved) {
		rc = svc_walk_vaspaces(vgpu, page, &pa, &ap);
		svc_gr_reloc_stage_note(out, "vas", rc);
		if (!rc)
			resolved = true;
	}
	if (!resolved) {
		rc = svc_walk_discovered(vgpu, page, &pa, &ap);
		svc_gr_reloc_stage_note(out, "disc", rc);
		if (!rc)
			resolved = true;
	}

	if (!resolved) {
		/* C1 fallback: a landing is a page the client already backed
		 * with content even when every resolver missed (r174). */
		rc = svc_ledger_lookup(page, &lpa, &lap);
		svc_gr_reloc_stage_note(out, "ledger", rc);
		if (rc) {
			out->stage_rc = -ENOENT;
			return -ENOENT;
		}
		pa = lpa;
		ap = (int)lap;
	} else if (page >= SVC_VAS_FLOOR) {
		/* m171: the landing table wins over a disagreeing resolver. */
		if (!svc_ledger_lookup(page, &lpa, &lap) &&
		    ((lpa & ~(u64)(SEMA_PAGE_SIZE - 1)) !=
		       (pa & ~(u64)(SEMA_PAGE_SIZE - 1)) ||
		     (u32)lap != svc_ap_of(ap))) {
			pa = lpa;
			ap = (int)lap;
		}
	}

	ret = svc_fwd_operand_hpa(vgpu,
				  svc_ap_of(ap) == SVC_APERTURE_FB ?
				  SVC_APERTURE_FB : SVC_APERTURE_SYS,
				  pa, 0, SEMA_PAGE_SIZE, &hpa, &off);
	if (ret || off) {
		svc_gr_reloc_stage_note(out, "hpa", ret ? ret : -EFAULT);
		out->stage_rc = ret ? ret : -EFAULT;
		return ret ? ret : -EFAULT;
	}

	out->pa = pa & ~(u64)(SEMA_PAGE_SIZE - 1);
	out->ap = svc_ap_of(ap);
	out->hpa = hpa;
	out->stage_rc = 0;
	return 0;
}

/*
 * r378 write guard, GR backend half (see gsp_sema_service.h). The GR submit
 * resolves every operand page once and the copy-out/release writes run
 * seconds later (the bounded poll, the retire wait, the outcome retries); a
 * guest buffer freed and re-homed inside that window would receive a full
 * page of another buffer's content through the stale HPA - the guest
 * boot-corruption class (slab freelist clobbered by a foreign page write).
 *
 * Authority order mirrors the fill's own choice (r372/r376 pin-wins): a
 * FRESH injected pin is the guest's newest statement, so the guard compares
 * the write target against the pin's page first; only a pin-less VA falls
 * back to the trusted resolver chain. The landing table is deliberately NOT
 * the authority here - our own launches feed it, so it would confirm the
 * target by construction. A miss on every source keeps the historical
 * behaviour (the recorded landing is the write authority), so the guard can
 * only remove provably stale writes. Bounded diagnostic budget.
 */
static u32 svc_wguard_log;	/* r378 WGUARD-SKIP budget (256/boot) */
bool gsp_sema_gr_write_guard(u64 va, u64 hpa, const char *path)
{
	u64 page = va & ~(u64)(SEMA_PAGE_SIZE - 1);
	u64 ipa = 0, cur_hpa = 0;
	int iap = SVC_APERTURE_SYS;
	u32 off = 0;
	int ret;

	if (!va || !hpa)
		return true;
	/*
	 * r632: a VA with a shadow page uses the shadow as its storage (the
	 * copy paths resolve it there before any other source, and the launch
	 * path serves its pages from it). The engine's writeback targets
	 * exactly that page, so a later pin or discovery answer must not skip
	 * the write - skipping it would strand the engine's output in the
	 * bounce while the D2H copies still read the shadow.
	 */
	if (svc_vas_has(va))
		return true;
	if (!svc_ipin_lookup(page, &ipa, &iap)) {
		u32 kind = svc_ap_of(iap) == SVC_APERTURE_FB ?
			   SVC_APERTURE_FB : SVC_APERTURE_SYS;

		ret = svc_fwd_operand_hpa(svc_fwd_req.vgpu, kind,
					  ipa & ~(u64)(SEMA_PAGE_SIZE - 1),
					  0, SEMA_PAGE_SIZE, &cur_hpa, &off);
		if (ret || off)
			return true;	/* pin page unresolvable: keep */
	} else {
		struct gsp_sema_gr_reloc r;

		if (gsp_sema_gr_reloc_resolve(va, &r))
			return true;	/* no current answer: keep */
		cur_hpa = r.hpa;
	}
	if ((cur_hpa & ~(u64)(SEMA_PAGE_SIZE - 1)) ==
	    (hpa & ~(u64)(SEMA_PAGE_SIZE - 1)))
		return true;
	if (svc_wguard_log < 256) {
		svc_wguard_log++;
		pr_warn("vgsp-sema: WGUARD-SKIP path=%s va=0x%llx used=0x%llx now=0x%llx (stale write target)\n",
			path, va, hpa, cur_hpa);
	}
	return false;
}

/*
 * r378 write guard, service half (see gsp_sema_service.h). A fresh injected
 * pin is the guest's newest statement about a VA; a pin that disagrees with
 * the recorded write target means the page was freed/re-homed (the r372/r376
 * pin-wins rule applied at the write instead of only at the resolution). A
 * missing pin keeps the historical behaviour - the recorded landing is then
 * the write authority - so no green path loses its write.
 */
bool gsp_sema_write_guard(u64 va, u64 pa, u32 ap, const char *path)
{
	u64 ipa = 0;
	int iap = SVC_APERTURE_SYS;

	if (!va || !pa || va < SVC_VAS_FLOOR)
		return true;
	if (svc_ipin_lookup(va, &ipa, &iap))
		return true;	/* no fresh pin: nothing newer to obey */
	if ((ipa & ~(u64)(SEMA_PAGE_SIZE - 1)) ==
	    (pa & ~(u64)(SEMA_PAGE_SIZE - 1)) &&
	    svc_ap_of(iap) == svc_ap_of((int)ap))
		return true;
	if (svc_wguard_log < 256) {
		svc_wguard_log++;
		pr_warn("vgsp-sema: WGUARD-SKIP path=%s va=0x%llx used=0x%llx/%u pin=0x%llx/%d (stale write target)\n",
			path, va, pa, ap, ipa, iap);
	}
	return false;
}

/*
 * r391 diagnostic (sum=0 class): the landing-table resolution of a GR data VA
 * plus the first 8 bytes read through it - the exact page the D2H reader's
 * ledger-first branch will use. Printed by the GR copy-out next to the write
 * target, so a launch/readback disagreement is visible in one line.
 */
bool gsp_sema_gr_va_snap(u64 va, u64 *pa, u32 *ap, u64 *val8)
{
	u64 lpa = 0;
	u32 lap = 0;

	if (svc_ledger_lookup(va, &lpa, &lap))
		return false;
	*pa = lpa & ~(u64)(SEMA_PAGE_SIZE - 1);
	*ap = lap;
	*val8 = 0;
	if (!svc_fwd_req.vgpu)
		return true;
	if (lap == SVC_APERTURE_FB) {
		u8 *base = svc_fwd_req.vgpu->bars[1].vaddr;
		size_t size = svc_fb_shadow_size(svc_fwd_req.vgpu);

		if (base && *pa + 8 <= size)
			memcpy(val8, base + *pa, 8);
	} else {
		svc_read(svc_fwd_req.vgpu, *pa, val8, 8);
	}
	return true;
}

/* r391 diagnostic: the shadow base this service resolves through (compare
 * against the CE copy path's own vgpu->bars[1].vaddr in the same run). */
u8 *gsp_sema_gr_shadow_base(void)
{
	return svc_fwd_req.vgpu ? svc_fwd_req.vgpu->bars[1].vaddr : NULL;
}

/*
 * m144 (second-client launch-state divergence): collect device-VA-shaped
 * candidate pointers from the bytes the ENGINE will actually execute.
 *
 * The guest page read through the operand HPA can be STALE across a session
 * boundary: the guest reuses the previous client's physical page for the new
 * client's parameter/bank page, and at scan time that page can still hold the
 * previous client's device VAs (observed r97: the second client's data fill
 * read the first client's VAs, resolved zero pages, relocated nothing, and
 * the engine then executed the kernel against the ORIGINAL unrelocated
 * pointers - the win0 param page kept 0x75552ec00000 instead of 0x110000).
 * The driver ALSO writes the kernel parameter block inline; those bytes are
 * captured fresh from the launch pushbuffer at request time and are overlaid
 * onto the shadow page by the backend. Scan them too (the scan is by value,
 * so the in-page offset of an inline record does not matter) so pointer
 * discovery is independent of guest-page reuse timing.
 */
static void svc_gr_scan_cand(u64 *wins, u32 *n_cand, const u8 *data, u32 bytes)
{
	u32 k;

	for (k = 0; k + 8 <= bytes; k += 8) {
		u64 v = get_unaligned_le64(data + k);
		u64 wv;
		u32 w;

		if (v < 0x10000000ULL || v >= (1ULL << 47) || (v & 3))
			continue;
		wv = v & ~(u64)(SEMA_PAGE_SIZE - 1);
		for (w = 0; w < *n_cand; w++)
			if (wins[w] == wv)
				break;
		if (w == *n_cand && *n_cand < SVC_GR_CAND_MAX)
			wins[(*n_cand)++] = wv;
	}
}

static void svc_gr_scan_inline(u64 *wins, u32 *n_cand, u64 page_va)
{
	u32 j;

	for (j = 0; j < svc_gr_cand.n_inline && j < SVC_GR_INLINE_MAX; j++) {
		const struct svc_gr_inline *inl = &svc_gr_cand.inline_recs[j];

		if ((inl->dst_va & ~(u64)(SEMA_PAGE_SIZE - 1)) != page_va)
			continue;
		svc_gr_scan_cand(wins, n_cand, inl->data, inl->len);
	}
}

/*
 * STALLFREE: identity of the launch currently held/retried on this channel -
 * the capture's push VA when it belongs to this channel (the busy-refusal
 * path never reaches the fill, so the request slot can still hold a previous
 * launch's VA), else the request slot's when it names this channel. The
 * absolute hold bound is keyed to this identity so a pin-batch rewind that
 * replays the entry at a different slot index can never re-arm it.
 */
static u64 svc_gr_launch_va(const struct svc_channel *ch)
{
	if (svc_gr_cand.valid && svc_gr_cand.h_object == ch->h_object)
		return svc_gr_cand.push_va;
	if (svc_fwd_req.gr && svc_fwd_req.gr_h_object == ch->h_object)
		return svc_fwd_req.gr_push_va;
	return 0;
}

/*
 * GRFIX FIX1b (r213): absolute per-launch hold bound. The m150/m156 data
 * hold had no working bound: the 8b058884 deadline was keyed by the GPFIFO
 * slot index, and a pin-batch rewind/replay re-decodes the same launch push
 * at different slots (r213: entry 107 -> 107 -> 99 on one channel, other
 * passes at yet other indices), so "first arm" re-armed on every pass; the
 * launch held for 216+ s (410+ GRFILL-HOLD lines) until the client's 240 s
 * timeout killed it (gr_hold_exp=0). The identity is now the launch push VA:
 * the first hold of a VA arms an ABSOLUTE deadline that nothing moves while
 * the launch is held. Returns true when the bound has passed (caller must
 * let the launch proceed); false leaves the record armed.
 */
static bool svc_gr_hold_bound_expired(struct svc_channel *ch, u64 launch_va)
{
	u32 cap_ms = gsp_phys_gr_hold_max_ms;

	/*
	 * STALLFREE (r213-r215 follow-up): the absolute per-launch bound is
	 * now effective on the default path. Before the write-back fix the
	 * bound's record fields were excluded from the pump snapshot and
	 * zeroed every pass, so this returned false forever and the legacy
	 * m150/m156 hold window (gr_hold_until) was the only expiry - and
	 * that window is keyed to the GPFIFO slot index, which a pin-batch
	 * rewind changes on every replay (the r213 identity bug). Under pin
	 * churn the same launch was therefore re-held indefinitely: r220
	 * held one launch from 155221 to 155417 (196 s, 1631 re-fills of
	 * entry 106) until the guest's 240 s kill. The bound is keyed to the
	 * LAUNCH PUSH VA and nothing re-arms it, so a replayed slot no
	 * longer extends the hold; at the cap the pump falls through to the
	 * historical consume, where STALLFREE authors the QMD completion
	 * release and logs GR-STALL-hold action=proceed. Default cap 3000 ms
	 * (gsp_phys_gr_hold_max_ms) sits above the observed 0.5-2 s pin
	 * latency, so the legitimate pin-late retry still wins.
	 */
	if (!launch_va)
		launch_va = 1;	/* anonymous launch: still absolutely bound */
	if (!cap_ms)
		cap_ms = 3000;
	/*
	 * r368: mirror of the opdef fix - an ACTIVE bound is never re-armed
	 * by a different launch VA. The pump can hold several launches whose
	 * push VAs differ; arming on every VA change moved the deadline
	 * forever (the same identity bug class as the opdef=955/13/0
	 * streams2 wedge). The first hold arms; others ride it; a fresh
	 * bound arms once the previous one has passed.
	 *
	 * r509: the bound must actually REPORT expiry. The historical arming
	 * rule re-armed the deadline on the very call that detected expiry
	 * and then compared against the NEW deadline - so the function could
	 * never return true, and a data-stalled launch whose arguments never
	 * resolved held its entry forever (r508 witness: matmul plus ten
	 * sibling channels in "GR hold ... data args unresolved" with zero
	 * GR-STALL-hold-bound lines for 10+ minutes; the designed
	 * retry-forward + consume never ran). The expiry is now one-shot:
	 * push the deadline, latch gr_hold_bound_hit for the r351 block of
	 * the same pass, return true. A fresh arm clears the latch (and the
	 * once-per-launch retry log).
	 */
	if (!ch->gr_hold_dead_va ||
	    time_after_eq(jiffies, ch->gr_hold_deadline)) {
		ch->gr_hold_dead_va = launch_va;
		ch->gr_hold_dead_since = jiffies;
		ch->gr_hold_deadline = jiffies + msecs_to_jiffies(cap_ms);
		ch->gr_hold_exp_logged = false;
		ch->gr_hold_bound_hit = false;
		return false;
	}
	/*
	 * r420: pause the per-launch consumption bound while the backend
	 * deliberately holds the in-flight launch in its bounded WEDGE-QUIET
	 * window. At the bound the pump falls through to the historical
	 * consume, which authors the capture's QMD completion release in
	 * software (GR-STALL-hold) - but the backend is still going to
	 * submit/accept this very launch after the hold and copy its data
	 * out; authoring now releases the client onto stale data (the r419
	 * mid-boot escape). The quiet hold is a bounded msleep (the
	 * backend's own caps), and the deferral here is bounded by
	 * SVC_GR_QUIET_PAUSE_MAX_MS from the bound's arm time as
	 * defence-in-depth. Rate-limited announcement.
	 */
	if (ch->gr_hold_dead_va && gsp_phys_gr_quiet_hold_active() &&
	    time_before(jiffies, ch->gr_hold_dead_since +
			msecs_to_jiffies(SVC_GR_QUIET_PAUSE_MAX_MS))) {
		ch->gr_hold_deadline = jiffies + msecs_to_jiffies(cap_ms);
		pr_info_ratelimited("vgsp-gr: GR-HOLD-BOUND-PAUSE launch=0x%llx (backend wedge-quiet hold active; consumption bound deferred)\n",
				    launch_va);
		return false;
	}
	if (time_after_eq(jiffies, ch->gr_hold_deadline)) {
		/*
		 * r509: one-shot expiry. Push the deadline so the hold window
		 * restarts for the caller's retry, latch the verdict for the
		 * second call site of this pass (the r351 retry-forward
		 * block), and report expired.
		 */
		ch->gr_hold_deadline = jiffies + msecs_to_jiffies(cap_ms);
		ch->gr_hold_bound_hit = true;
		return true;
	}
	return false;
}

/*
 * r632 (the red-draw resolution class): serve a data page from the VA shadow
 * lane when the resolution chain (ipin > resolver > ledger) misses.
 *
 * The red draw's chain is: a client session whose device VAs no source
 * answers (the FB-aperture directory walk returns rc=-2 for every published
 * VA space, the pin stream delivers no pair, the discovery re-validation
 * fails) - the client's H2D copies then land in the shadow lane (the copy's
 * documented fallback), and the launch fill drops every operand, the hold
 * expires, the data set is degenerate and the refusal faults the client.
 *
 * Serving the page from the shadow instead keeps one story across the whole
 * pipeline: the copy paths already read/write a shadowed VA in the shadow
 * (svc_vas_has is checked before every resolver there), so the fill hands the
 * engine the client's own H2D bytes (or a zeroed page for an output the
 * client never wrote), and the submit build passes the shadow page's host
 * address to the bounce machinery. The engine's writeback lands back in that
 * same page, which is exactly what the D2H copies read. The shadow is
 * module-owned memory: no guest page is ever touched on this path, and the
 * pages are freed with the session like every other shadow page.
 *
 * Existing shadow content serves unconditionally (the client wrote it).
 * A synthetic page (an output buffer no copy has touched) is created only
 * for ANCHORED argument candidates - candidates whose span already has at
 * least one page the resolvers answered - under both a per-candidate cap
 * (the span has no other way to know where the buffer ends - the cap bounds
 * the guess and the first page failing the cap ends the span through the
 * historical drop path) and a per-launch cap (the bounce window must
 * survive). With sema_no_shadow=1 every fallback is refused and the caller
 * keeps its historical -ENOENT/drop path.
 *
 * r633 (the r632 cap validation): the r632 caps were per-FILL-CALL, and the
 * fill re-runs on every retry pass of a held launch - one probe=none junk
 * candidate could therefore mint another 1024 synthetic pages per pass and
 * the 8192-page shadow table filled within seconds (r632 mail: va-shadow
 * 8192/8192 with all pages synthetic, from the two 16 MB guessed spans of
 * candidates no resolver ever answered). Two changes bound this:
 *   - the ANCHOR GATE: synthetic pages exist only to extend a span that
 *     real evidence has already anchored (>= 1 page resolved through
 *     ipin/resolve/ledger). A candidate whose every page is answerless is
 *     the historical drop path - its guessed span is not a buffer;
 *   - the budget is PERSISTED PER LAUNCH EPISODE, keyed by (push VA, span
 *     base), so the caps hold across the episode's passes, not per call.
 * The anchor gate is what keeps the genuinely useful case working: the
 * red-draw chain's H2D-shadowed operand pages serve through the CONTENT
 * path (unconditionally), and a real buffer's unresolved tail is anchored
 * by its resolved head.
 */
#define SVC_GR_SYNTH_EP_SLOTS	16
static struct svc_gr_synth_ep {
	u64 push_va;
	u64 base;	/* span base; 0 = the launch-level total record */
	u32 n;
	/*
	 * r635: the cross-mint counter (launch-level anchor, see
	 * svc_gr_shadow_fill_serve). Tracked separately from n so a cross
	 * mint can never consume the anchored budgets and vice versa.
	 */
	u32 cross;
} svc_gr_synth_ep[SVC_GR_SYNTH_EP_SLOTS];
static u32 svc_gr_synth_ep_pos;

static struct svc_gr_synth_ep *svc_gr_synth_ep_get(u64 push_va, u64 base,
						   bool create)
{
	u32 i, slot = ~0u;

	if (!push_va)
		return NULL;
	for (i = 0; i < SVC_GR_SYNTH_EP_SLOTS; i++) {
		if (svc_gr_synth_ep[i].push_va == push_va &&
		    svc_gr_synth_ep[i].base == base)
			return &svc_gr_synth_ep[i];
		if (slot == ~0u && !svc_gr_synth_ep[i].push_va)
			slot = i;
	}
	if (!create)
		return NULL;
	if (slot == ~0u)
		slot = svc_gr_synth_ep_pos++ % SVC_GR_SYNTH_EP_SLOTS;
	memset(&svc_gr_synth_ep[slot], 0, sizeof(svc_gr_synth_ep[slot]));
	svc_gr_synth_ep[slot].push_va = push_va;
	svc_gr_synth_ep[slot].base = base;
	return &svc_gr_synth_ep[slot];
}

static u32 svc_gr_synth_ep_launch_n(u64 push_va)
{
	struct svc_gr_synth_ep *lep =
		svc_gr_synth_ep_get(push_va, 0, false);

	return lep ? lep->n : 0;
}

static void svc_gr_synth_ep_reset(void)
{
	memset(svc_gr_synth_ep, 0, sizeof(svc_gr_synth_ep));
	svc_gr_synth_ep_pos = 0;
}

/*
 * r635 (host-side operand resolution without the scanner): the r634 red
 * draws measured the remaining shape - a client whose INPUT buffers are
 * shadow-CONTENT served (its own H2D bytes, the copy took the shadow lane)
 * while its OUTPUT buffer (an argument candidate the client never wrote)
 * still failed closed, because the r633 anchor gate only counted a page
 * answered through ipin/resolve/ledger and every page of the output span
 * was answerless. Two additions, both host-side (no scanner/pin needed):
 *
 *  - a CONTENT-served page anchors its span exactly like a trusted answer:
 *    the client's own H2D bytes are first-hand truth, and the output tail
 *    of a contiguous allocation (matmul d_a|d_b|d_c, streams2's buffers)
 *    then mints synthetic pages through the unchanged per-candidate /
 *    per-launch budgets instead of dropping;
 *  - a LAUNCH-LEVEL anchor (cross): once any argument page of the launch
 *    is served from content or trust, an answerless ARG candidate whose
 *    span holds nothing at all (a non-contiguous output allocation) may
 *    still mint a strictly smaller cross-budget page set. This is what
 *    makes output buffers resolvable regardless of candidate order or
 *    allocation placement.
 *
 * Guards kept from r632/r633: only argument candidates mint, budgets are
 * per launch episode, and every synthetic mint additionally respects
 * SVC_GR_SHADOW_TABLE_GUARD - once the shared session shadow table is
 * three-quarters full, no guess may displace the headroom real client
 * content (H2D writes) still needs; content serves unconditionally.
 */
#define SVC_GR_SHADOW_NONE		0
#define SVC_GR_SHADOW_CONTENT		1
#define SVC_GR_SHADOW_SYNTH		2
#define SVC_GR_SHADOW_SYNTH_CROSS	3
/*
 * Cross budgets: the r633 proven caps (1024 per candidate / 4096 per
 * launch). They apply to CONTENT-anchored spans; the flood class they
 * must never re-open (r632: 8192/8192 synthetic pages from answerless
 * junk spans) is excluded by the r635 content gate - a green boot has
 * no written shadow content at all, so the cross mint is off there, and
 * an answerless junk span on a red boot has no head to anchor it.
 */
#define SVC_GR_SHADOW_CROSS_PER_CAND	1024u
#define SVC_GR_SHADOW_CROSS_MAX		4096u
#define SVC_GR_SHADOW_TABLE_GUARD	(SVC_VAS_SLOTS * 3u / 4u)

static int svc_gr_shadow_fill_serve(u64 va, bool is_arg, bool trusted,
				    bool span_content, bool launch_content,
				    u64 push_va, u64 base, bool *real_content)
{
	struct svc_gr_synth_ep *ep = NULL;
	bool have;

	if (real_content)
		*real_content = false;
	if (!svc_vas_can_shadow(va))
		return SVC_GR_SHADOW_NONE;
	have = svc_vas_has(va);
	if (!have) {
		if (!is_arg)
			return SVC_GR_SHADOW_NONE;
		if (trusted) {
			/*
			 * r633 path: a trusted answer (ipin/resolver/ledger)
			 * anchors the span; the large r633 budgets apply.
			 */
			if (svc_vas_n >= SVC_GR_SHADOW_TABLE_GUARD)
				return SVC_GR_SHADOW_NONE;
			ep = svc_gr_synth_ep_get(push_va, base, true);
			if (!ep || ep->n >= SVC_GR_SHADOW_SYNTH_PER_CAND)
				return SVC_GR_SHADOW_NONE;
			if (svc_gr_synth_ep_launch_n(push_va) >=
			    SVC_GR_SHADOW_SYNTH_MAX)
				return SVC_GR_SHADOW_NONE;
		} else if (span_content || launch_content) {
			/*
			 * r635 path: the anchor is the client's own written
			 * content (its H2D took the shadow lane), not a
			 * resolver answer. The cross budgets apply - smaller,
			 * because this serves the output tail of a red-draw
			 * client, not a trusted span.
			 */
			struct svc_gr_synth_ep *lep;

			if (svc_vas_n >= SVC_GR_SHADOW_TABLE_GUARD)
				return SVC_GR_SHADOW_NONE;
			ep = svc_gr_synth_ep_get(push_va, base, true);
			if (ep && ep->cross >= SVC_GR_SHADOW_CROSS_PER_CAND)
				return SVC_GR_SHADOW_NONE;
			lep = svc_gr_synth_ep_get(push_va, 0, false);
			if (lep && lep->cross >= SVC_GR_SHADOW_CROSS_MAX)
				return SVC_GR_SHADOW_NONE;
		} else {
			return SVC_GR_SHADOW_NONE;
		}
	}
	{
		struct svc_vas_rec *r = svc_vas_get(va, true);

		if (!r)
			return SVC_GR_SHADOW_NONE;
		if (have) {
			/*
			 * r635: real_content tells the caller whether these
			 * bytes are the client's own WRITES (anchoring
			 * material) or a synthetic zero page minted by an
			 * earlier pass (servable, but never an anchor - the
			 * guard against the self-feeding mint loop).
			 */
			if (real_content)
				*real_content = r->content != 0;
			if (svc_gr_shadow_fill_log < 32) {
				svc_gr_shadow_fill_log++;
				pr_info("sema-svc: gr data page served from the shadow lane va=0x%llx (content%s)\n",
					va, r->content ? "" : ", synthetic");
			}
			return SVC_GR_SHADOW_CONTENT;
		}
	}
	if (trusted) {
		struct svc_gr_synth_ep *lep =
			svc_gr_synth_ep_get(push_va, 0, true);

		ep->n++;
		if (lep)
			lep->n++;
		if (svc_gr_shadow_fill_log < 32) {
			svc_gr_shadow_fill_log++;
			pr_info("sema-svc: gr data page served from the shadow lane va=0x%llx (synthetic; cand=%u launch=%u)\n",
				va, ep->n,
				svc_gr_synth_ep_launch_n(push_va));
		}
		return SVC_GR_SHADOW_SYNTH;
	}
	{
		struct svc_gr_synth_ep *lep = svc_gr_synth_ep_get(push_va, 0,
								 true);

		if (ep)
			ep->cross++;
		if (lep)
			lep->cross++;
		if (svc_gr_shadow_fill_log < 32) {
			svc_gr_shadow_fill_log++;
			pr_info("sema-svc: gr data page served from the shadow lane va=0x%llx (synthetic cross; cand=%u launch=%u)\n",
				va, ep ? ep->cross : 0, lep ? lep->cross : 0);
		}
	}
	return SVC_GR_SHADOW_SYNTH_CROSS;
}

static void svc_gr_data_fill(struct nv_vgpu_device *vgpu,
			     struct svc_channel *ch)
{
	u64 wins[SVC_GR_CAND_MAX];
	bool is_arg[SVC_GR_CAND_MAX];	/* m150: candidate came from the arg scan */
	/*
	 * r635: launch-level CONTENT anchor for the host-side operand
	 * fallback (see the pre-pass and svc_gr_shadow_fill_serve). Armed
	 * only by the client's own WRITTEN shadow content (H2D bytes that
	 * took the shadow lane) - a resolver/pin/ledger answer is NOT
	 * enough, so a green boot cannot enable the cross mint; consumed
	 * by the cross-mint for answerless argument candidates.
	 */
	bool launch_arg_content = false;
	u32 n_cand;
	u32 off = 0, i, w;
	u8 kind;
	/*
	 * B-2: active data-region geometry. gsp_phys_gr_data_region=1 (the
	 * default) selects the grown 16384-page region planted by the booter
	 * at GSP_PHYS_RMCALL_GR_DATA_BOUNCE_VA0; 0 keeps the legacy 205-page
	 * window below the mail page for A/B trialing.
	 */
	bool region_on = gsp_phys_gr_data_region_value() != 0;
	/*
	 * fail4: two concurrent forwarded launches (streams2's vadd pair)
	 * both relocated their operands from the same base, so the second
	 * launch's copy-in overwrote the first's bounce windows and each
	 * engine read the other's inputs (c1 came out as a2+b2). Alternate
	 * the per-launch base across the grown region's two halves (32 MB
	 * each, above any single launch's span), keyed to the capture push
	 * so a retried launch keeps its half, so concurrent launches
	 * cannot collide.
	 */
	static u64 svc_gr_reloc_half_key;
	static u8 svc_gr_reloc_half;
	u64 reloc_off = 0;

	if (region_on) {
		if (svc_gr_cand.push_va != svc_gr_reloc_half_key) {
			svc_gr_reloc_half_key = svc_gr_cand.push_va;
			svc_gr_reloc_half ^= 1;
		}
		if (svc_gr_reloc_half)
			reloc_off = (u64)(GSP_PHYS_RMCALL_GR_DATA_BOUNCE_PAGES /
					  2u) * SEMA_PAGE_SIZE;
	}
	u64 reloc_base = region_on ?
		SVC_GR_DATA_RELOC_BASE + reloc_off :
		SVC_GR_DATA_RELOC_BASE_OLD;
	u32 per_ptr = region_on ? SVC_GR_DATA_PAGES_PER_PTR :
				  SVC_GR_DATA_PAGES_PER_PTR_OLD;
	u32 bounce_max = region_on ? SVC_GR_DATA_BOUNCE_MAX :
				     SVC_GR_DATA_BOUNCE_MAX_OLD;
	/*
	 * m150: high (user/device-space) argument candidates and how many of
	 * them produced at least one resolved page. None resolving is the
	 * second-client zeros signature: the engine would run the kernel
	 * against unresolved pointers. Such a launch is held for a bounded
	 * retry instead of forwarded (svc_gr_data_stalled).
	 */
	u32 n_arg_hi = 0, n_arg_hi_res = 0;
	/*
	 * GRFIX FIX1 (full-page fail-closed): every page of every tracked
	 * span whose resolution chain (ipin > resolve > ledger) misses is
	 * counted here, first page or mid-span alike. Any drop holds the
	 * launch through the same bounded m150/m156 retry path as the
	 * first-page guard below, so a QMD is never forwarded with a data
	 * pointer left as an unresolvable guest VA (the zero-store class)
	 * and the bounce window is never served stale for this launch.
	 * FIX1b: the hold carries an absolute per-launch bound
	 * (gsp_phys_gr_hold_max_ms) - when it passes the launch proceeds.
	 */
	u32 dropped_pages = 0;
	bool bound_hit = false;	/* GRFIX FIX1c: the absolute bound fired this
				 * pass - the launch proceeds, no hold */
	/*
	 * GRFIX FIX1c (r213): detail for the first (up to 4) dropped pages,
	 * so the cycle records WHICH VAs and which candidate class dropped.
	 * There is no read/write direction anywhere in the candidate or
	 * data[] structures (both are va/pa/reloc_va only), so kind is the
	 * truthful candidate origin: 'a' = argument page (c[0x0] param /
	 * inline), 'b' = const-bank page; idx is the candidate index (the
	 * same index the per-candidate probe lines use).
	 */
	u64 drop_va[4];
	char drop_kind[4];
	u32 drop_idx[4];

	svc_fwd_req.gr_n_data = 0;
	svc_fwd_req.gr_dropped = 0;
	svc_fwd_req.gr_arg_partial = false;
	svc_fwd_req.gr_n_data_wins = 0;
	svc_gr_data_stalled = false;
	memset(is_arg, 0, sizeof(is_arg));
	/*
	 * m100: scan every const-bank page the launch carries (QMD words
	 * 32..47 are the bank LO/HI pairs; the demo's LDG.E base comes from
	 * c[0x4][0x0], not from the c[0x0] param page). Each page's first
	 * 2 KB is scanned for plausible device VAs.
	 */
	n_cand = 0;
	/*
	 * m121: kernel-argument pointers first. The launched kernel's device
	 * pointers live in the param page (qmd_word 32, c[0x0]) at byte
	 * offsets >= 0x150 (m120: mail_kernel out@0x160, msg@0x168; vadd
	 * a/b/c@0x160/0x168/0x170). m120 lost them: 13 candidates, the
	 * driver-internal pointers resolved first consumed the 100-page
	 * bounce cap, and c[0x0][0x168] stayed a guest VA (the first LDG
	 * MMU_NACKed). Collecting the argument area first guarantees those
	 * pages are resolved and their pointer words rewritten.
	 */
	for (i = 0; i < svc_fwd_req.gr_n_pages; i++) {
		const struct svc_gr_page *pp = &svc_fwd_req.gr_pages[i];
		u64 hpa = 0;
		const u8 *page;
		u32 k;

		if (pp->qmd_word != 32u || !pp->pa)
			continue;
		kind = (pp->ap == SVC_APERTURE_FB) ? SVC_APERTURE_FB :
						     SVC_APERTURE_SYS;
		if (svc_fwd_operand_hpa(vgpu, kind, pp->pa, 0,
					SEMA_PAGE_SIZE, &hpa, &off) || off)
			continue;
		page = (const u8 *)__va(hpa);
		if (!page)
			continue;
		for (k = 0x150u / 8u; k < 256; k++) {
			u64 v = get_unaligned_le64(page + k * 8);
			u64 wv;

			if (v < 0x10000000ULL || v >= (1ULL << 47) ||
			    (v & 3))
				continue;
			wv = v & ~(u64)(SEMA_PAGE_SIZE - 1);
			for (w = 0; w < n_cand; w++)
				if (wins[w] == wv)
					break;
			if (w == n_cand && n_cand < ARRAY_SIZE(wins))
				wins[n_cand++] = wv;
		}
		/* m144: also scan the fresh inline-captured parameter block,
		 * so a reused/stale guest page cannot hide the kernel's device
		 * pointers. */
		svc_gr_scan_inline(wins, &n_cand, pp->va);
	}
	/* m150: everything collected so far came from the c[0x0] argument
	 * page (or its inline bytes) - these are the pointers the kernel
	 * actually dereferences. */
	for (w = 0; w < n_cand; w++)
		is_arg[w] = true;
	/*
	 * relfix PART 3 (fill candidate superset): the rewrite scans the WHOLE
	 * authored param page (0x0..0xfff) and re-resolves every
	 * device-VA-shaped word it finds; any word this fill does not collect
	 * resurfaces as a RELOC-GAP (r217: the two words the late path fixed
	 * were param/program descriptor fields below 0x150 / past 0x800 that
	 * the argument scan never looked at). Collect the page remainder here,
	 * AFTER the argument marking, so these page words keep is_arg=false -
	 * the per-argument hold and diagnostic semantics stay exactly as
	 * before. Budget priority is also unchanged: the argument candidates
	 * above are resolved first. Launch-internal pages remain filtered at
	 * resolution time (R3 hygiene below).
	 */
	for (i = 0; i < svc_fwd_req.gr_n_pages; i++) {
		const struct svc_gr_page *pp = &svc_fwd_req.gr_pages[i];
		u64 hpa = 0;
		const u8 *page;
		u32 k;

		if (pp->qmd_word != 32u || !pp->pa)
			continue;
		kind = (pp->ap == SVC_APERTURE_FB) ? SVC_APERTURE_FB :
						     SVC_APERTURE_SYS;
		if (svc_fwd_operand_hpa(vgpu, kind, pp->pa, 0,
					SEMA_PAGE_SIZE, &hpa, &off) || off)
			continue;
		page = (const u8 *)__va(hpa);
		if (!page)
			continue;
		for (k = 0; k < SEMA_PAGE_SIZE / 8; k++) {
			u64 v, wv;

			if (k >= 0x150u / 8u && k < 256u)
				continue;	/* arg region: scanned above */
			v = get_unaligned_le64(page + k * 8);
			if (v < 0x10000000ULL || v >= (1ULL << 47) ||
			    (v & 3))
				continue;
			wv = v & ~(u64)(SEMA_PAGE_SIZE - 1);
			for (w = 0; w < n_cand; w++)
				if (wins[w] == wv)
					break;
			if (w == n_cand && n_cand < ARRAY_SIZE(wins))
				wins[n_cand++] = wv;
		}
	}
	for (i = 0; i < svc_fwd_req.gr_n_pages; i++) {
		const struct svc_gr_page *pp = &svc_fwd_req.gr_pages[i];
		u64 hpa = 0;
		const u8 *page;
		u32 k;

		if (pp->qmd_word < 32 || pp->qmd_word > 47 ||
		    (pp->qmd_word & 1) || !pp->pa)
			continue;
		kind = (pp->ap == SVC_APERTURE_FB) ? SVC_APERTURE_FB :
						     SVC_APERTURE_SYS;
		if (svc_fwd_operand_hpa(vgpu, kind, pp->pa, 0,
					SEMA_PAGE_SIZE, &hpa, &off) || off)
			continue;
		page = (const u8 *)__va(hpa);
		if (!page)
			continue;
		/*
		 * relfix PART 3: whole page, matching the rewrite's scan
		 * range (it walks 0x0..0xfff qword-pairs); the old 0..0x7ff
		 * bound left the second half as permanent RELOC-GAPs.
		 */
		for (k = 0; k < SEMA_PAGE_SIZE / 8; k++) {
			u64 v = get_unaligned_le64(page + k * 8);
			u64 wv;

			if (v < 0x10000000ULL || v >= (1ULL << 47) ||
			    (v & 3))
				continue;
			wv = v & ~(u64)(SEMA_PAGE_SIZE - 1);
			for (w = 0; w < n_cand; w++)
				if (wins[w] == wv)
					break;
			if (w == n_cand && n_cand < ARRAY_SIZE(wins))
				wins[n_cand++] = wv;
		}
		/* m144: bank pages carry their own pointers too; scan the fresh
		 * inline-captured bytes as well (see svc_gr_scan_inline). */
		svc_gr_scan_inline(wins, &n_cand, pp->va);
	}
	/*
	 * r635: the launch-level CONTENT anchor for the host-side fallback,
	 * computed BEFORE the span loop so candidate order cannot decide.
	 * An argument candidate whose span already holds the client's own
	 * WRITTEN shadow bytes (r->content; a synthetic zero page does not
	 * count) marks the launch's operands as host-visible; an answerless
	 * ARG candidate (the output buffer the client never wrote, possibly
	 * not contiguous with the inputs) may then mint a strictly bounded
	 * cross-budget page set instead of failing the whole launch closed.
	 * Only the first SVC_GR_CROSS_ANCHOR_PROBE pages of each span are
	 * consulted - a real H2D'd buffer always has its head written, and
	 * the probe is a pure hash lookup. Trusted answers (pin/walk/ledger)
	 * do NOT arm this: on a green boot the cross mint stays off.
	 */
#define SVC_GR_CROSS_ANCHOR_PROBE	64u
	{
		bool found = false;

		for (w = 0; w < n_cand && !found; w++) {
			u32 p;
			if (!is_arg[w] || wins[w] < 0x40000000000ULL)
				continue;
			for (p = 0; p < SVC_GR_CROSS_ANCHOR_PROBE; p++) {
				if (svc_vas_has_content(wins[w] +
						(u64)p * SEMA_PAGE_SIZE)) {
					found = true;
					break;
				}
			}
		}
		launch_arg_content = found;
	}
	/* m110/B-2: one contiguous run of pages per candidate pointer,
	 * relocated into the active engine-visible data region (grown region
	 * 0x0a000000+ with gsp_phys_gr_data_region=1 - the default - or the
	 * legacy 0x110000 window; both are boot-planted, never-rewritten PTE
	 * ranges the commit-time snapshot preserves). */
	for (w = 0; w < n_cand; w++) {
		u64 base = wins[w];
		u32 p;
		u32 before = svc_fwd_req.gr_n_data;
		bool cand_anchored = false;	/* r633: >= 1 page of this span
						 * resolved through a trusted
						 * source (ipin/resolve/ledger);
						 * the r633 large synthetic
						 * budgets only apply here */
		bool cand_content = false;	/* r635: >= 1 page of this span
						 * holds the client's own
						 * WRITTEN shadow bytes; the
						 * cross budgets extend it */
		bool first_unresolved = false;	/* m170: span's first page failed */
		u64 pba = 0;
		u32 pba_ap = 0;
		u32 span;
		const char *pba_src = "?";

		/*
		 * Window budget discipline (large buffers): only real device
		 * operands (high, cudaMalloc-shaped VAs) get the full per-pointer
		 * span. Low-VA candidates (the launch's own QMD/release/reloc
		 * pointers) need a single page at most, and the launch's QMD VA
		 * is not a kernel operand at all - relocating a full span for it
		 * starved the operands that follow and blew the old window cap
		 * (r141: a 256 KB operand resolved 0 pages because the QMD and
		 * param candidates consumed the window).
		 */
		if ((base & ~(u64)(SEMA_PAGE_SIZE - 1)) ==
		    (svc_fwd_req.gr_qmd_dev_va & ~(u64)(SEMA_PAGE_SIZE - 1)))
			continue;
		/*
		 * R3 hygiene (large-buffer budget discipline): the launch's own
		 * param/bank pages (the qmd_word 32..47 gr_pages entries) and
		 * the param VA are driver bookkeeping, not kernel operands - the
		 * observed fills resolved a full 68-page span for the param page
		 * in every launch and starved the real operands under the old
		 * window. Skip them as data candidates; they are
		 * shadowed/rewritten through gr_pages/Tier 2, not this path.
		 * P6: the QMD program pair (word 48/49) is launch-internal in
		 * exactly the same way and is skipped with them.
		 */
		if (svc_fwd_req.gr_param_va &&
		    (base & ~(u64)(SEMA_PAGE_SIZE - 1)) ==
		    (svc_fwd_req.gr_param_va & ~(u64)(SEMA_PAGE_SIZE - 1)))
			continue;
		{
			bool launch_internal = false;

			for (i = 0; i < svc_fwd_req.gr_n_pages; i++) {
				const struct svc_gr_page *pp =
					&svc_fwd_req.gr_pages[i];

				if (pp->qmd_word >= 32u &&
				    pp->qmd_word <= 49u &&
				    (base & ~(u64)(SEMA_PAGE_SIZE - 1)) ==
				    (pp->va & ~(u64)(SEMA_PAGE_SIZE - 1))) {
					launch_internal = true;
					break;
				}
			}
			if (launch_internal)
				continue;
		}
		span = (base >= 0x40000000000ULL) ? per_ptr : 1u;

		if (is_arg[w] && base >= 0x40000000000ULL)
			n_arg_hi++;

		/* m150: name the source that answers this candidate at fill
		 * time (read-only probe before the real resolution). */
		if (svc_gr_src_log < 24) {
			svc_gr_src_log++;
			pba_src = svc_gr_src_probe(vgpu, base, &pba, &pba_ap);
			pr_info("vgsp-sema: svc-gr cand[%u]%s base=0x%llx probe=%s pa=0x%llx ap=%u pd_found=%u ipin_n=%u\n",
				w, is_arg[w] ? " arg" : "", base,
				pba_src, pba, pba_ap,
				svc_pd_found, svc.ipin_n);
		}

		for (p = 0; p < span; p++) {
			u64 va = wins[w] + (u64)p * SEMA_PAGE_SIZE;
			u64 pa = 0;
			u32 ap = 0, x;
			struct svc_gr_data *rec;
			bool shadow_serve = false;
			int serve = SVC_GR_SHADOW_NONE;
			bool real_content = false;	/* r635 */

			if (va >= (1ULL << 47))
				break;
			for (x = 0; x < svc_fwd_req.gr_n_data; x++)
				if (svc_fwd_req.gr_data[x].va == va)
					break;
			if (x < svc_fwd_req.gr_n_data)
				continue;	/* already mapped */
			/*
			 * m142: guest-truth injected pins first, the same order
			 * the pool resolver uses (svc_pool_pa_resolve). The
			 * learned/scanned sources can hold a stale page for a
			 * VA a previous client mapped (the dual-PA class proven
			 * on the pool semaphore, r88); a bounce built from the
			 * wrong page silently runs the kernel on zeros while
			 * every launch still reports OK.
			 */
			{
				u64 ipa = 0;
				int iap = SVC_APERTURE_SYS;

				if (!svc_ipin_lookup(va, &ipa, &iap)) {
					pa = ipa;
					ap = (u32)iap;
					cand_anchored = true;
				} else if (svc_resolve_va(vgpu, va, &pa, &ap)) {
					/*
					 * C1 (stall/data class): the page may
					 * still be readable - the ledger holds
					 * the landing page of the H2D that
					 * wrote it even when every resolver
					 * misses (r174 cand[] probe=none, 0
					 * pages, bad=65536). Use it before
					 * declaring the page dead; only a page
					 * with no ledger entry can truncate
					 * the span.
					 */
					u64 lpa = 0;
					u32 lap = 0;

					if (!svc_ledger_lookup(va, &lpa, &lap)) {
						pa = lpa;
						ap = lap;
						cand_anchored = true;
					} else if ((serve = svc_gr_shadow_fill_serve(
							    va, is_arg[w],
							    cand_anchored,
							    cand_content,
							    launch_arg_content,
							    svc_gr_cand.push_va,
							    wins[w],
							    &real_content)) !=
						   SVC_GR_SHADOW_NONE) {
						/*
						 * r632/r633: no resolver, no
						 * landing - serve the page
						 * from the shadow lane
						 * instead of dropping it.
						 * Existing H2D shadow
						 * content serves always; a
						 * SYNTHETIC page only when
						 * the span is anchored by a
						 * resolved page and the
						 * per-episode budgets hold.
						 * The rec is created with
						 * pa=0 + shadow=1 below;
						 * the submit build hands
						 * the shadow page to the
						 * bounce machinery. Never
						 * breaks the span: a
						 * shadow-served page is a
						 * resolved page.
						 */
						shadow_serve = true;
						/*
						 * r635: REAL content (the
						 * client's own written H2D
						 * bytes, r->content) anchors
						 * the span for the cross
						 * budgets and arms the
						 * launch-level content
						 * anchor. A synthetic zero
						 * page served from an
						 * earlier pass is NOT an
						 * anchor (the self-feeding
						 * mint guard).
						 */
						if (serve ==
						    SVC_GR_SHADOW_CONTENT &&
						    real_content) {
							cand_content = true;
							if (is_arg[w])
								launch_arg_content =
									true;
						}
					} else {
						/*
						 * m170 (R4a): the very first
						 * page of this span failed to
						 * resolve - the fail-closed
						 * trigger below distinguishes
						 * it from the benign "0 new
						 * pages" of a span whose
						 * pages were already mapped.
						 *
						 * GRFIX FIX1: every failed
						 * page counts (first or mid-
						 * span) for the launch-level
						 * hold; the span still stops
						 * here exactly as before.
						 * FIX1c: capture the first 4
						 * (VA + candidate origin +
						 * candidate index) for the
						 * GRFILL-DROP detail.
						 */
						if (p == 0 &&
						    svc_fwd_req.gr_n_data == before)
							first_unresolved = true;
						/*
						 * COPYAUDIT (2026-10-18): a
						 * span cut after at least one
						 * authored page is the
						 * completeness hazard - the
						 * rewritten base pointer is
						 * still handed to the engine,
						 * whose base+offset reads then
						 * run past the authored pages
						 * into later operands' bounce
						 * pages. Make the truncation
						 * loud (want is a lower bound:
						 * the guest asked for >= p+1
						 * pages; done is the authored
						 * page count before the cut).
						 */
						if (p > 0)
							pr_info_ratelimited("vgsp: COPY-TRUNC va=0x%llx want>=0x%llx done=0x%llx path=gr-fill-span\n",
								wins[w],
								((u64)p + 1) << 12,
								(u64)p << 12);
						/*
						 * r377 pin-demand: name every
						 * unresolved operand page as a
						 * stalled VA. The userspace pin
						 * stream watches dmesg for this
						 * exact line and pushes the VA
						 * to the in-guest scanner's
						 * demand file, so the page gets
						 * pinned and the bounded launch
						 * hold (gsp_phys_gr_fill_hold)
						 * resumes on real data instead
						 * of waiting out its bound (the
						 * r345 wedge: held forever
						 * because nobody demanded the
						 * page).
						 */
						svc_log_stalled_va(va);
						if (is_arg[w])
							svc_fwd_req.gr_arg_partial = true;
						if (dropped_pages < 4) {
							drop_va[dropped_pages] = va;
							drop_kind[dropped_pages] =
								is_arg[w] ? 'a' : 'b';
							drop_idx[dropped_pages] = w;
						}
						dropped_pages++;
						break;
					}
				} else {
					/* r633: the trusted resolver answered
					 * this page - the span is anchored
					 * (the r633 large budgets apply;
					 * the r635 cross anchor stays
					 * content-only). */
					cand_anchored = true;
				}
			}
			/*
			 * m171 (AGENT-F R2): prefer the write/read ledger's
			 * landing page for this operand VA when it disagrees
			 * with the resolution - the kernel then reads exactly
			 * the page a large H2D wrote (r174: write landed on
			 * pa X while the fill read a stale page Y). Compare
			 * aperture-aware (a SYS page and an FB page with the
			 * same numeric address are not the same page).
			 */
			if (va >= SVC_VAS_FLOOR) {
				u64 lpa = 0;
				u32 lap = 0;
				u64 ipa = 0;
				int iap = SVC_APERTURE_SYS;

				/*
				 * r372 pin-wins: when a live pin exists it is the
				 * newest truth; the landing table may name a page
				 * the guest has since freed (VA reuse across
				 * clients). Keep the pin and repair the table.
				 * Only a pin-less VA still follows the table.
				 */
				if (!svc_ipin_lookup(va, &ipa, &iap)) {
					pa = ipa;
					ap = (u32)iap;
					if (!svc_ledger_lookup(va, &lpa, &lap) &&
					    (((lpa & ~(u64)(SEMA_PAGE_SIZE - 1)) !=
					      (ipa & ~(u64)(SEMA_PAGE_SIZE - 1))) ||
					     (u32)lap != (u32)iap)) {
						svc_ledger_pin_repairs++;
						if (svc_ledger_pin_repairs <= 32)
							pr_info("sema-ledger: PIN-WINS fill va=0x%llx ledger=0x%llx/%u pin=0x%llx/%d\n",
								va,
								lpa & ~(u64)(SEMA_PAGE_SIZE - 1),
								lap, ipa, iap);
						svc_ledger_store(va,
								 ipa & ~(u64)(SEMA_PAGE_SIZE - 1),
								 (u32)iap);
					}
				} else if (!svc_ledger_lookup(va, &lpa, &lap) &&
				    ((lpa & ~(u64)(SEMA_PAGE_SIZE - 1)) !=
				       (pa & ~(u64)(SEMA_PAGE_SIZE - 1)) ||
				     (u32)lap != (u32)ap)) {
					svc_ledger_diverges++;
					if (svc_ledger_diverges <= 32)
						pr_info("sema-ledger: DIVERGE fill va=0x%llx wrote=0x%llx read=0x%llx\n",
							va, lpa, pa);
					pa = lpa;
					ap = lap;
				}
			}
			if (svc_fwd_req.gr_n_data >= bounce_max) {
				/*
				 * B-2 fail-closed cap: the active region is
				 * full and later pointers would be silently
				 * dropped (the old CAP-HIT return forwarded
				 * a truncated operand set). Mark the launch
				 * stalled so svc_gr_request holds/retries it
				 * via the existing bounded hold instead of
				 * forwarding incomplete data.
				 */
				svc_gr_data_stalled = true;
				pr_err("vgsp-sema: svc-gr data fill: %u candidate ptrs, %u pages resolved (reloc 0x%llx+) CAP-HIT: region full, launch held fail-closed (no silent truncation)\n",
					n_cand, svc_fwd_req.gr_n_data,
					reloc_base);
				return;
			}
			rec = &svc_fwd_req.gr_data[svc_fwd_req.gr_n_data];
			rec->va = va;
			rec->pa = shadow_serve ? 0 :
				  (pa & ~(u64)(SEMA_PAGE_SIZE - 1));
			rec->reloc_va = reloc_base +
					((u64)svc_fwd_req.gr_n_data << 12);
			rec->ap = shadow_serve ? SVC_APERTURE_SYS :
						 (u8)svc_ap_of(ap);
			rec->shadow = shadow_serve ? 1 : 0;
			svc_fwd_req.gr_n_data++;
			/*
			 * r349: record the launch's own resolution as the
			 * ledger's landing authority for this VA. The read
			 * path's m171 read-after-write rule follows the
			 * ledger when it disagrees with the live translation,
			 * and the engine writeback below writes exactly this
			 * (pa, ap). Without the store the ledger kept a stale
			 * page for engine-written outputs (victory_reduce:
			 * the launch wrote FB 0x7c00000 while the ledger
			 * said SYS 0x7c00000; the D2H read followed the
			 * ledger and returned zeros while the correct sum
			 * sat on the written page).
			 *
			 * r632: a shadow-served rec has no guest page to
			 * record - the shadow is its storage, and the copy
			 * paths already prefer the shadow for these VAs.
			 */
			if (!shadow_serve && va >= SVC_VAS_FLOOR)
				svc_ledger_store(va, rec->pa, rec->ap);
			/*
			 * m142: bounded per-page attribution log. A wrong data
			 * page is invisible in the aggregate counters; these
			 * lines let a post-mortem compare the chosen PA against
			 * the guest's own mapping.
			 */
			if (svc_gr_data_log < 192) {
				svc_gr_data_log++;
				pr_info("vgsp-sema: svc-gr data page va=0x%llx -> pa=0x%llx ap=%u%s\n",
					va, rec->pa, rec->ap,
					shadow_serve ? " (shadow lane)" : "");
			}
		}
		(void)base;
		if (is_arg[w] && base >= 0x40000000000ULL &&
		    svc_fwd_req.gr_n_data > before)
			n_arg_hi_res++;
		pr_info("vgsp-sema: svc-gr candidate[%u] base=0x%llx -> %u new pages (total %u)\n",
			w, base, svc_fwd_req.gr_n_data - before,
			svc_fwd_req.gr_n_data);
		if (is_arg[w] && svc_fwd_req.gr_n_data == before &&
		    first_unresolved) {
			/*
			 * m170 (AGENT-F R4a): a high argument pointer whose
			 * FIRST page resolved nothing at fill time is the
			 * partial-operand signature - the launch would forward
			 * with stale/zero data for that operand (r174: matmul
			 * cand[2]/[3] probe=none, 0 pages, bad=65536; the
			 * other operands resolved via pins). Fail closed: mark
			 * the launch stalled so the m150 hold keeps the entry
			 * and retries the fill while the pins land (bounded,
			 * then forwards anyway - never a hang, never silent
			 * truncation).
			 */
			svc_gr_data_stalled = true;
			pr_err_ratelimited("vgsp-sema: svc-gr data fill: arg base=0x%llx resolved 0 pages; launch held fail-closed\n",
					   base);
		}
		/*
		 * m150: an argument pointer that resolves zero pages is the
		 * second-client zeros signature; record the walk result per
		 * published vaspace (pdb/entries/ap + rc) so the post-mortem
		 * shows whether the client's user VA space directory is
		 * published at fill time and whether the walk reaches it.
		 */
		if (is_arg[w] && svc_fwd_req.gr_n_data == before &&
		    svc_gr_src_log < 64) {
			int vi;
			/* r614 diag: the r613b red-boot post-mortem could not
			 * tell which registered pdb would have answered an
			 * unresolved arg base (the 240-byte buffer truncated
			 * the walk list at three entries, and only the red
			 * boot's misses were ever printed). A larger buffer
			 * with a clamped append keeps every registered
			 * VASpace's walk verdict visible. */
			char vb[512];
			int o = 0;

			svc_gr_src_log++;
			for (vi = 0; vi < SVC_MAX_VASPACES; vi++) {
				u64 wa = 0;
				int wap = SVC_APERTURE_SYS;
				int wrc;

				if (!svc.vas[vi].valid)
					continue;
				wrc = svc_gmmu_walk(vgpu, svc.vas[vi].pdb,
						    svc.vas[vi].entries, base,
						    svc.vas[vi].ap, &wa, &wap,
						    gsp_sema_walk_trace != 0);
				if (o < (int)sizeof(vb) - 1)
					o += snprintf(vb + o, sizeof(vb) - o,
						      " vas[%d] pdb=0x%llx ent=%u ap=%d rc=%d pa=0x%llx",
						      vi, svc.vas[vi].pdb,
						      svc.vas[vi].entries,
						      svc.vas[vi].ap, wrc, wa);
			}
			pr_info("vgsp-sema: svc-gr arg-miss base=0x%llx probe=%s n_cand=%u pd_found=%u ipin_n=%u disc=0x%llx/%d%s\n",
				base, pba_src, n_cand, svc_pd_found,
				svc.ipin_n, svc_pd_base, svc_pd_ap, vb);
		}
	}
	/*
	 * m170 revert: the per-argument fail-closed signal is kept as
	 * DIAGNOSTIC only (the held fail-closed line above identifies the
	 * exact unresolved operand); the historical aggregate rule held only
	 * a launch with NO resolvable high argument, because a fresh client's
	 * launch stream carries BENIGN 0-page candidates (junk pointer words
	 * that never translate) and persisting the per-arg flag held mail's
	 * first launch forever (r176).
	 *
	 * GRFIX FIX1: the stall is now page-count based - ANY page in a
	 * tracked span that failed resolution (or any tracked data VA whose
	 * resolution returned nothing) holds the launch, so a QMD can never
	 * be forwarded with a data pointer left as an unresolvable guest VA
	 * and no bounce page is ever served stale for this launch. The
	 * response is the unchanged bounded m150/m156 hold (leave the GPFIFO
	 * entry unconsumed, retry the fill while the pins land); the pump
	 * side now carries a hard wall-clock bound (gr_hold_deadline) so a
	 * word that never resolves can no longer re-arm the window forever:
	 * at the bound the entry is consumed with the historical software
	 * release - bounded, never a hang, never a silent stale-operand
	 * submission.
	 */
	svc_gr_data_stalled = (dropped_pages > 0) ||
			      (n_arg_hi > 0 && n_arg_hi_res == 0);
	svc_fwd_req.gr_dropped = dropped_pages;
	/*
	 * GRFIX FIX1e (r215): gsp_phys_gr_fill_hold is the master gate.
	 * Default 0 = LOG-ONLY: the fill NEVER holds on dropped pages - the
	 * stalled verdict keeps only the historical pre-8b058884 aggregate
	 * rule (all high argument pointers unresolved) and the HOLD/EXPIRED
	 * machinery below is skipped entirely; the launch takes the forward
	 * path immediately. When 1 the page-count hold applies, bounded by
	 * the per-launch absolute deadline below.
	 *
	 * GRFIX FIX1c/FIX1d (live only with fill_hold=1): the decision point
	 * is self-enforcing - the absolute per-launch bound is consulted at
	 * the only place the stalled verdict is produced, before the
	 * GRFILL-HOLD line can be emitted. When the bound passes the launch
	 * PROCEEDS via the historical forward path. The benign class
	 * (probe=none / walk rc=-2) is indistinguishable at fill time from a
	 * page whose pin has not landed yet, so a "never hold" predicate
	 * would also disable the pin-late retry; the bound is the only
	 * guard. NOTE (r213-r215): the bound never fired in the live cycles
	 * because these per-channel record fields are not in the
	 * svc_pump_channels snapshot write-back list (see the GRFIX NOTE
	 * there) and were zeroed on every pass - which is why the gate now
	 * defaults to 0.
	 */
	if (!gsp_phys_gr_fill_hold) {
		svc_gr_data_stalled = (n_arg_hi > 0 && n_arg_hi_res == 0);
	} else if (svc_gr_data_stalled && ch &&
		   svc_gr_hold_bound_expired(ch, svc_fwd_req.gr_push_va)) {
		svc.fwd_gr_hold_exp++;
		bound_hit = true;
		if (!ch->gr_hold_exp_logged) {
			ch->gr_hold_exp_logged = true;
			pr_info("vgsp-gr: GRFILL-EXPIRED launch=0x%llx dropped=%u waited_ms=%u\n",
				svc_fwd_req.gr_push_va, dropped_pages,
				jiffies_to_msecs(jiffies -
						 ch->gr_hold_dead_since));
		}
		svc_gr_data_stalled = false;	/* proceed: forward */
	}
	if (dropped_pages > 0) {
		if (gsp_phys_gr_fill_hold && !bound_hit)
			pr_info_ratelimited("vgsp-gr: GRFILL-HOLD launch=0x%llx dropped=%u kept=%u\n",
				svc_fwd_req.gr_push_va, dropped_pages,
				svc_fwd_req.gr_n_data);
		/*
		 * GRFIX FIX1c: name the dropped pages once per launch
		 * episode (the fill re-runs every pass for a held launch;
		 * the marker makes the detail a first-pass-only record).
		 * kind 'a' = argument-page candidate, 'b' = bank candidate;
		 * idx = candidate index (same indexing as the probe lines).
		 */
		if (svc_gr_drop_log_va != svc_fwd_req.gr_push_va) {
			u32 dl;

			svc_gr_drop_log_va = svc_fwd_req.gr_push_va;
			for (dl = 0; dl < 4 && dl < dropped_pages; dl++) {
				/*
				 * r585: DEMAND the dropped pages through the
				 * pin channel. The host pin stream parses the
				 * "stalled VA #N: 0x..." lines (svc_log_stalled_va)
				 * and pushes each VA to the guest scanner within
				 * ~3 s, whose pin then lands inside the launch's
				 * bounded argument-defer window - the r584 matmul
				 * draw dropped 18 staging pages that were NEVER
				 * demanded (the GRFILL-DROP line format is
				 * invisible to the host's demand regex), the r543
				 * defer window expired, and the r564 degenerate
				 * refusal SW-completed a launch that wrote
				 * nothing (MATMUL bad=65536 csum=0). One demand
				 * per page per boot (svc_log_stalled_va dedups);
				 * one episode per launch push VA (the marker
				 * above).
				 */
				svc_log_stalled_va(drop_va[dl]);
				pr_info("vgsp-gr: GRFILL-DROP va=0x%llx kind=%c idx=%u\n",
					drop_va[dl], drop_kind[dl],
					drop_idx[dl]);
			}
		}
	}
	if (svc_gr_data_stalled)
		pr_info("vgsp-sema: svc-gr data fill: %u candidate ptrs, %u pages resolved; %u high argument ptr(s), %u resolved; %u dropped page(s) -> launch held for a bounded retry\n",
			n_cand, svc_fwd_req.gr_n_data, n_arg_hi, n_arg_hi_res,
			dropped_pages);
	else if (bound_hit)
		pr_info_ratelimited("vgsp-sema: svc-gr data fill: %u candidate ptrs, %u pages resolved; %u dropped page(s); hold bound expired -> launch proceeds\n",
			n_cand, svc_fwd_req.gr_n_data, dropped_pages);
	else if (dropped_pages > 0 && !gsp_phys_gr_fill_hold)
		pr_info_ratelimited("vgsp-sema: svc-gr data fill: %u candidate ptrs, %u pages resolved; %u dropped page(s); fill hold disabled (log-only) -> launch proceeds\n",
			n_cand, svc_fwd_req.gr_n_data, dropped_pages);
	else
		pr_info("vgsp-sema: svc-gr data fill: %u candidate ptrs, %u pages resolved (reloc 0x%llx+)\n",
			n_cand, svc_fwd_req.gr_n_data, reloc_base);
}

static int svc_gr_req_fill(struct nv_vgpu_device *vgpu,
			   const struct svc_channel *ch)
{
	u32 i;

	svc_fwd_req.done = false;
	svc_fwd_req.hw_rc = 0;
	memset(&svc_fwd_req.fault, 0, sizeof(svc_fwd_req.fault));
	svc_fwd_req.guest = false;
	svc_fwd_req.gr = true;
	svc_fwd_req.gr_bridge_done = false;
	/* STALLFREE: fresh request - re-arm the software-completion latch and
	 * stamp the fill time for the GR-STALL waited_ms accounting. */
	svc_fwd_req.gr_swrel_done = false;
	svc_fwd_req.gr_rel_unobserved = false;
	svc_fwd_req.gr_fill_jiffies = jiffies;
	svc_fwd_req.defer = true;
	svc_fwd_req.relay = false;
	svc_fwd_req.relay_index = 0;
	svc_fwd_req.vgpu = vgpu;
	svc_fwd_req.gr_h_object = ch->h_object;
	svc_fwd_req.gr_push_va = svc_gr_cand.push_va;
	svc_fwd_req.gr_push_len = svc_gr_cand.push_len;
	svc_fwd_req.gr_push_n = svc_gr_cand.push_n;
	svc_fwd_req.gr_push_qmd_hdr = svc_gr_cand.push_qmd_hdr;
	svc_fwd_req.gr_push_qmd_end = svc_gr_cand.push_qmd_end;
	memcpy(svc_fwd_req.gr_raw, svc_gr_cand.raw,
	       sizeof(svc_fwd_req.gr_raw));
	svc_fwd_req.gr_qmd_dev_va = svc_gr_cand.qmd_dev_va;
	/*
	 * Resolve the QMD buffer page now, on the service thread. A miss
	 * leaves gr_qmd_pa 0 and the backend keeps the module scratch page as
	 * the inline-QMD destination (fail-open; the launch can still run).
	 */
	svc_fwd_req.gr_qmd_pa = 0;
	svc_fwd_req.gr_qmd_ap = SVC_APERTURE_SYS;
	if (svc_gr_cand.qmd_dev_va) {
		u64 qpa = 0;
		u32 qap = SVC_APERTURE_SYS;

		if (!svc_resolve_va(vgpu, svc_gr_cand.qmd_dev_va, &qpa, &qap)) {
			svc_fwd_req.gr_qmd_pa =
				qpa & ~(u64)(SEMA_PAGE_SIZE - 1);
			svc_fwd_req.gr_qmd_ap = (u8)svc_ap_of(qap);
		}
	}
	svc_fwd_req.gr_rel_flags = svc_gr_cand.rel_flags;
	svc_fwd_req.gr_rel_va = svc_gr_cand.rel_va;
	svc_fwd_req.gr_rel_payload = svc_gr_cand.rel_payload;
	/*
	 * Resolve the release0 VA to a guest PA now, on the service thread
	 * (the work item only does PA->HPA). A GR completion counter resolves
	 * through the injected pin / structural derivation exactly like the
	 * counter machinery; anything else through the trusted resolver. A
	 * miss leaves gr_rel_pa 0 and release0 falls back to the module
	 * semaphore (host-observed completion, release still software-applied
	 * by the hold).
	 */
	svc_fwd_req.gr_rel_pa = 0;
	svc_fwd_req.gr_rel_ap = SVC_APERTURE_SYS;
	if (svc_gr_cand.rel_va) {
		u64 pa = 0;
		u32 ap = SVC_APERTURE_SYS;
		bool ok = false;

		if (svc_counter_va(svc_gr_cand.rel_va)) {
			if (!svc_ipin_lookup(svc_gr_cand.rel_va, &pa, &ap) &&
			    ap == SVC_APERTURE_SYS)
				ok = true;
			else if (gsp_sema_counter_derive &&
				 !svc_counter_derive(vgpu, svc_gr_cand.rel_va,
						     &pa))
				ok = true;
		} else if (!svc_resolve_va(vgpu, svc_gr_cand.rel_va, &pa,
					   &ap)) {
			ok = true;
		}
		if (ok) {
			svc_fwd_req.gr_rel_pa =
				pa & ~(u64)(SEMA_PAGE_SIZE - 1);
			svc_fwd_req.gr_rel_ap = (u8)svc_ap_of(ap);
		}
	}
	svc_fwd_req.gr_prog_va = svc_gr_cand.prog_va;
	svc_fwd_req.gr_param_va = svc_gr_cand.param_va;
	svc_fwd_req.gr_param_size = svc_gr_cand.param_size;
	memcpy(svc_fwd_req.gr_qmd, svc_gr_cand.qmd,
	       sizeof(svc_fwd_req.gr_qmd));
	svc_fwd_req.gr_n_inline = svc_gr_cand.n_inline;
	if (svc_fwd_req.gr_n_inline > SVC_GR_INLINE_MAX)
		svc_fwd_req.gr_n_inline = SVC_GR_INLINE_MAX;
	memcpy(svc_fwd_req.gr_inline, svc_gr_cand.inline_recs,
	       sizeof(svc_fwd_req.gr_inline));
	svc_fwd_req.gr_n_pages = 0;
	svc_fwd_req.gr_page_overflow = false;

	if (svc_gr_cand.param_va)
		svc_gr_page_note(vgpu, svc_gr_cand.param_va, 32);
	if (svc_gr_cand.prog_va)
		svc_gr_page_note(vgpu, svc_gr_cand.prog_va, 48);
	for (i = 0; i < svc_gr_cand.n_pointer; i++)
		svc_gr_page_note(vgpu, svc_gr_cand.pointer_va[i],
				 svc_gr_cand.pointer_word[i]);
	for (i = 0; i < svc_gr_cand.n_inline; i++)
		svc_gr_page_note(vgpu, svc_gr_cand.inline_recs[i].dst_va,
				 SVC_GR_QMD_WORD_NONE);
	if (svc_fwd_req.gr_page_overflow || !svc_fwd_req.gr_n_pages)
		return -E2BIG;
	for (i = 0; i < svc_fwd_req.gr_n_pages; i++) {
		const struct svc_gr_page *pg = &svc_fwd_req.gr_pages[i];

		if (pg->pa)
			continue;
		if (pg->qmd_word == SVC_GR_QMD_WORD_NONE)
			return -ENOENT;
		if (!svc_gr_page_inline_covers(pg->va))
			return -ENOENT;
	}
	/*
	 * GRFIX FIX1c: the fill hosts the self-enforcing decision point and
	 * therefore needs the channel's per-launch bound record. The const
	 * view exists for the read-only gates; the channel is the pump's
	 * mutable live bookkeeping object and this runs on the same
	 * service thread.
	 */
	svc_gr_data_fill(vgpu, (struct svc_channel *)ch);
	return 0;
}

/*
 * Exactly-once CUDA bridge fallback from the request copy (work item or a
 * failed queue): hand the captured launch to the bridge when enabled. The
 * latch is per request slot and the slot is single-inflight.
 */
static void svc_gr_req_bridge_fallback(struct nv_vgpu_device *vgpu)
{
	u32 n;

	if (!svc_fwd_req.gr || svc_fwd_req.gr_bridge_done)
		return;
	svc_fwd_req.gr_bridge_done = true;
	if (!gsp_cuda_bridge_enabled())
		return;
	n = svc_fwd_req.gr_n_inline;
	if (n > GSP_BRIDGE_INLINE_MAX)
		n = GSP_BRIDGE_INLINE_MAX;
	gsp_cuda_bridge_launch(vgpu, svc_fwd_req.gr_h_object,
			       svc_fwd_req.gr_qmd, svc_fwd_req.gr_qmd_dev_va,
			       svc_fwd_req.gr_push_va,
			       (const struct gsp_bridge_inline *)
				       svc_fwd_req.gr_inline, n);
	svc.fwd_gr_bridge++;
}

/*
 * GR request path (gsp_phys_gr_forward=1 only), called by svc_fwd_request()
 * for engine_type==0 channels. Queues one physical submission when the GR
 * backend is ready; otherwise consumes the capture through the bridge
 * fallback. Reuses the CE INFLIGHT/paused/hold exclusion so GR and CE
 * forwarding can never overlap; the caller engages the release hold on a
 * true return. Service-thread only.
 */
static void svc_handle_map_add(void);

/*
 * r543: one bounded deferral per push VA for a partially-resolved argument
 * set (see svc_fwd_req.gr_arg_partial). The latch keeps a genuine junk
 * pointer word from adding a retry window to every launch: the first time a
 * push is seen with a partial argument set it is deferred (pins land within
 * ~1-2 s in the healthy case); the same push VA seen again inside the
 * window proceeds through the historical forward. A re-used ring slot after
 * the window gets its own deferral.
 *
 * r548: the latch is a bounded per-VA table, not a single slot. A client
 * with TWO in-flight launches (victory_saxpy r547: push VAs A and B
 * alternating re-decodes) made the single slot ping-pong: every call saw
 * "a different VA than last time" and deferred again - both launches
 * deferred forever, the client's cudaDeviceSynchronize never completed
 * (held launches, zero GR LAUNCH lines, zero GR-COMPLETE). The table gives
 * each VA exactly one deferral inside the window; the second sighting of
 * any VA proceeds (bounded, cannot hang), interleaved launches included.
 */
#define SVC_GR_ARG_DEFER_MS	30000u
/*
 * r554: 64, not 8. The latch must remember every launch push VA of the
 * current client (the UVM pool allocates ~8-10 channels and each command
 * buffer reuses two launch push slots, so >8 distinct VAs are in rotation);
 * with 8 slots each new VA evicted another and the "one deferral per VA"
 * guarantee thrashed - r553 soak: victory_reduce re-deferred the same push
 * VA (0x20043be64) every pass for 430 s ("partial argument set: 7-8 pages
 * unresolved") and never forwarded. 64 covers a full client with margin;
 * the table is per-boot tiny (64 * 16 B).
 */
#define SVC_GR_ARG_DEFER_SLOTS	64
static u64 svc_gr_arg_defer_va[SVC_GR_ARG_DEFER_SLOTS];
static unsigned long svc_gr_arg_defer_j[SVC_GR_ARG_DEFER_SLOTS];
static u32 svc_gr_arg_defer_pos;

static bool svc_gr_arg_defer_ok(u64 push_va)
{
	u32 i;

	for (i = 0; i < SVC_GR_ARG_DEFER_SLOTS; i++) {
		if (svc_gr_arg_defer_va[i] == push_va &&
		    time_before(jiffies, svc_gr_arg_defer_j[i] +
				msecs_to_jiffies(SVC_GR_ARG_DEFER_MS)))
			return false;	/* deferred once already: forward */
	}
	i = svc_gr_arg_defer_pos++ % SVC_GR_ARG_DEFER_SLOTS;
	svc_gr_arg_defer_va[i] = push_va;
	svc_gr_arg_defer_j[i] = jiffies;
	return true;
}

/*
 * r556: the ABSOLUTE per-launch deferral cap. Every defer path (r541
 * dstpend, r543 partial args, m150 data-stalled hold, busy-defer re-holds)
 * is individually bounded, but the bounds interact and re-arm across
 * re-decode passes; the r553/r555 boots show clients still walking these
 * loops for 400+ s (victory_reduce 430 s, victory_saxpy 254 s at write
 * time, work_guard deferred climbing by the thousand). This is the single
 * backstop that makes "a launch can never be deferred for more than
 * SVC_GR_DEFER_CAP_MS" true regardless of which guard keeps winning: the
 * first sighting of a push VA arms an absolute deadline; once it passes,
 * svc_gr_defer_expired() returns true and every defer site forwards
 * best-effort. 15 s is well above the 0.5-2 s pin latency the deferrals
 * exist to cover and well below every client-side timeout (>= 60 s).
 */
#define SVC_GR_DEFER_CAP_MS	15000u
static u64 svc_gr_defer_cap_va[SVC_GR_ARG_DEFER_SLOTS];
static unsigned long svc_gr_defer_cap_j[SVC_GR_ARG_DEFER_SLOTS];
static u32 svc_gr_defer_cap_pos;

static bool svc_gr_defer_expired(u64 push_va)
{
	u32 i;

	if (!push_va)
		return false;
	for (i = 0; i < SVC_GR_ARG_DEFER_SLOTS; i++) {
		if (svc_gr_defer_cap_va[i] == push_va)
			return !time_before(jiffies, svc_gr_defer_cap_j[i] +
					    msecs_to_jiffies(SVC_GR_DEFER_CAP_MS));
	}
	i = svc_gr_defer_cap_pos++ % SVC_GR_ARG_DEFER_SLOTS;
	svc_gr_defer_cap_va[i] = push_va;
	svc_gr_defer_cap_j[i] = jiffies;
	return false;
}

/*
 * r604: the r543 arg-defer latch and the r556 absolute defer cap are keyed
 * by push VA ALONE, and the UVM pool reuses the same launch push VAs for
 * every client of a boot - the exact lifetime bug the session flush already
 * fixes for the r565 exactly-once memories (svc_gr_cap_hist, svc_gr_seen,
 * svc_inline_once: "matches on the VA ALONE ... a previous client's
 * capture could classify a later client's fresh launch"). Carried across
 * sessions, the r556 stamp arms once - at the previous client's first
 * sighting - so a new client's first decision for a reused VA already reads
 * defer_expired()=true: every partial-argument defer fails closed (r586
 * path), the engine never launches, the QMD release is authored in
 * software, and the client reads stale/zero buffers. Witnessed r603 family
 * boot: the first mail client (fresh VAs 0x20043be94/0x20043c364) deferred
 * and launched (`GUEST GR LAUNCH OK`), while every later mail client (VAs
 * 0x20043beac/0x20043c37c reused from earlier boot runs) saw defer_exp=1
 * at its FIRST decision and `GR forward REFUSED at defer cap ... argument
 * pages still unresolved` for both launches; its "green" was the previous
 * client's results still sitting in the reused device pages.
 *
 * Reset both tables with the session: within a session the original
 * bounds stand unchanged (one deferred sighting per VA in the arg window,
 * one absolute 15 s cap per VA lifetime); a new session starts with fresh
 * push generations and must not inherit either stamp.
 */
static void svc_gr_defer_reset(void)
{
	memset(svc_gr_arg_defer_va, 0, sizeof(svc_gr_arg_defer_va));
	memset(svc_gr_arg_defer_j, 0, sizeof(svc_gr_arg_defer_j));
	svc_gr_arg_defer_pos = 0;
	memset(svc_gr_defer_cap_va, 0, sizeof(svc_gr_defer_cap_va));
	memset(svc_gr_defer_cap_j, 0, sizeof(svc_gr_defer_cap_j));
	svc_gr_defer_cap_pos = 0;
}

/*
 * r548: is a forward still OWED for this push VA - a captured, never
 * offered candidate sitting in the candidate ring? The r547 saxpy stall:
 * both launches were deferred by the r541/r543 guards, the candidate ring
 * held them as unoffered, and the later passes re-decoded the entries as
 * REPLAYS (LAUNCH-SKIP; already captured=1). The replay consume then
 * dropped the entries without forwarding them and without authoring any
 * completion (no GR LAUNCH, no GR-COMPLETE-SW) - the client's
 * cudaDeviceSynchronize waited forever while the pump re-walked the ring.
 * The pump's no-capture hold must therefore also fire for a replay whose
 * forward is owed, forcing one fresh capture + request per bounded window.
 */
static bool svc_gr_cand_push_owed(u64 push_va)
{
	u32 i;

	if (!push_va)
		return false;
	for (i = 0; i < SVC_GR_CAND_RING; i++)
		if (svc_gr_cand_ring[i].valid &&
		    !svc_gr_cand_ring[i].offered &&
		    svc_gr_cand_ring[i].push_va == push_va)
			return true;
	return false;
}

/*
 * r548: last-resort resolution of an owed forward when the bounded
 * no-capture hold expires without the launch ever being submitted - the
 * client's completion word must not be left to a launch that never ran.
 * Author the candidate's QMD release in software (forward-only) and mark
 * the candidate consumed so a later pass can never forward it late onto
 * refilled buffers (the r59 double-run class). Returns true when a pending
 * candidate for this channel+push VA was resolved.
 */
static bool svc_gr_owed_resolve(struct nv_vgpu_device *vgpu,
				const struct svc_channel *ch, u64 push_va)
{
	u32 i;

	if (!push_va)
		return false;
	for (i = 0; i < SVC_GR_CAND_RING; i++) {
		struct svc_gr_cand_rec *c = &svc_gr_cand_ring[i];

		if (!c->valid || c->offered ||
		    c->push_va != push_va ||
		    c->h_object != ch->h_object)
			continue;
		svc_gr_sw_release(vgpu, ch->h_object, c->rel_va,
				  c->rel_payload);
		c->offered = true;
		svc.gr_owed_resolved++;
		return true;
	}
	return false;
}

/*
 * r541: does any of the filled launch's data pages carry an unexecuted
 * device write (see svc_dstpend_note)? Runs on the service thread right
 * after the fill, so svc_fwd_req.gr_data holds this launch's records.
 */
static bool svc_gr_dstpend_overlap(void)
{
	u32 i;

	for (i = 0; i < svc_fwd_req.gr_n_data; i++)
		if (svc_dstpend_hit(svc_fwd_req.gr_data[i].va))
			return true;
	return false;
}

/*
 * r568: a CE channel entry with a withheld release is a device write that
 * has NOT executed yet. A GR launch must not read any of the client's
 * device pages while such a write is pending. The page-level dstpend guard
 * cannot cover this when the launch's argument base was dropped
 * (GRFILL-DROP): the launch's data set then does not contain the buffer's
 * pages, so the overlap check is blind to them - the r571 mail VADD read b
 * 1.5 s before the b H2D executed (copy-in 319818.68, b copy 319820.16) and
 * computed c = a + 0. Gate the launch on the coarser but complete
 * condition: any active opdef slot whose channel is a CE channel means at
 * least one copy/fill is unexecuted. Bounded by the same busy-defer +
 * absolute 15 s cap machinery as every other guard, so a genuinely stuck
 * copy delays a launch by the cap and no more. GR channels are excluded
 * (a launch's own withheld release must not defer itself).
 */
static bool svc_copy_pending(void)
{
	unsigned long flags;
	bool pending = false;
	u32 i, c;

	for (i = 0; i < SVC_OPDEF_SLOTS && !pending; i++) {
		struct svc_opdef_ent *e = &svc_opdef[i];

		if (!e->active || !e->n)
			continue;
		spin_lock_irqsave(&svc.chan_lock, flags);
		for (c = 0; c < SVC_MAX_CHANNELS; c++)
			if (svc.chan[c].valid &&
			    svc.chan[c].vgpu == e->vgpu &&
			    svc.chan[c].h_object == e->h_object) {
				if (svc.chan[c].engine_type)
					pending = true;
				break;
			}
		spin_unlock_irqrestore(&svc.chan_lock, flags);
	}
	return pending;
}

/*
 * r590: this pass's channel snapshot, so the CE watermark guard can read the
 * pump's CURRENT consumption position (local.last_get) instead of the live
 * table's previous-pass merge. The pump is single-threaded and walks CE
 * channels before GR ones, so a GR decision always sees every CE channel's
 * consumed position for this pass.
 */
static struct svc_channel *svc_pass_local;
static u32 svc_pass_local_n;

/*
 * r590: does any ring of this device still hold entries this pass's pump has
 * not consumed? Reads the ring's live GP_PUT from its own USERD and compares
 * it (modulo the ring size) with the snapshot's last_get. A mismatch means
 * the client submitted copies/fills the pump has not decoded yet - exactly
 * the stream-order backlog the r541/r568 guards cannot see.
 *
 * r607 (r606 red-draw capture, final form of r590b): the engine_type==0
 * filter skipped the channel the guard exists for. The driver's H2D
 * relocation copies ride a COMPUTE-class channel (h=0x5c000059, eng=0 -
 * the r595 finding), and the captured red draw shows the launch forwarding
 * while that channel held three published, unconsumed entries behind an
 * opdef operand hold:
 *   362177.927 GR-DEC push=0x20043c394 dropped=9 partial=1 dstpend=0
 *              copypend=0 ceback=0
 *   362178.001 peek-backlog h=0x5c000059 eng=0 put=95 last=92
 *   362182.145 peek-backlog h=0x5c000059 eng=0 put=95 last=92
 *   362182.556 GR LAUNCH submitted (forwarded at the one-shot arg-defer
 *              retry)  -> VADD bad=32735 csum=8139264 (c = a + 0)
 *   362182.882 ce-soft-copy va=d_b executed, 326 ms AFTER the forward
 * The chain was held by `sema-pend: hold h=0x5c000059 idx=90 ... (operand
 * pending)`; the wait group (0x20480fff0 pay=84) passed every pass, so the
 * only blindness was the class filter - ceback=0 while the copy channel
 * was three entries behind. Consider every other channel of the device;
 * the launching channel itself is excluded (its own ring legitimately runs
 * ahead with future entries). r590's validated part is unchanged: same
 * pass snapshot, same bounded busy-defer, historical forward at the
 * absolute cap (this guard itself never refuses; the r586 fail-closed
 * path is a separate branch that fires only when argument pages never
 * resolve). r595's GR-class ops admission has since cut the hold
 * resolution to 0.5-4.7 s (the captured 4.7 s), well inside the 15 s cap.
 *
 * Channels whose USERD is unreadable are skipped (their work cannot be
 * ordered by this mechanism anyway).
 *
 * r611: only channels that carry transfer ops are considered (ever_ops).
 * The r607 blanket "every other ring" caught sibling GR LAUNCH channels
 * whose rings hold the client's own future launches: streams2's two stream
 * channels (h=0x5c00001f/23) each deferred on the other's published entry
 * for the full 15 s cap, then the r586 fail-closed refused both kernels
 * (measured r610c: every streams2 launch REFUSED, bad=65534). A launch
 * channel decodes no ops (measured r606/r609/r610c: ops appear only on the
 * 0x5c000059 copy family and the CE ranks), so the flag separates them
 * cleanly while keeping the r606 red-draw copy channel in scope.
 */
static bool svc_ce_stream_backlog(struct nv_vgpu_device *vgpu,
				  const struct svc_channel *self)
{
	u32 k;

	if (!svc_pass_local || !svc_pass_local_n)
		return false;
	for (k = 0; k < svc_pass_local_n; k++) {
		const struct svc_channel *c = &svc_pass_local[k];
		u32 put = 0;

		if (!c->valid || (vgpu && c->vgpu != vgpu))
			continue;
		if (self && c->h_object == self->h_object)
			continue;
		if (!c->ever_ops)
			continue;
		if (!c->gpfifo_entries || !c->userd_pa)
			continue;
		if (svc_read_ap(vgpu ? vgpu : c->vgpu,
				c->userd_pa + SVC_USERD_GP_PUT,
				c->userd_as, &put, sizeof(put)))
			continue;
		put %= c->gpfifo_entries;
		if (put != ((u32)c->last_get % c->gpfifo_entries))
			return true;
	}
	return false;
}

/*
 * r598 diag: the driver's ring WRITE pointer, not the GPFIFO put. The r568
 * draw needs the copy entries that are already written into the ring but
 * whose GP_PUT has not been published yet. When the put says the ring is
 * drained, peek at the slots immediately after the consumption position and
 * log their {va,len} plus whether the slot already executed that exact
 * entry. Bounded per launch, gated by gsp_phys_gr_peek.
 */
u32 gsp_phys_gr_peek;

static void svc_gr_peek_lookahead(struct nv_vgpu_device *vgpu,
				  const struct svc_channel *self)
{
	u32 k, logged = 0, backlog_logged = 0;

	if (!gsp_phys_gr_peek || !svc_pass_local)
		return;
	/*
	 * r604 diag: 8 was too small. svc_pass_local carries the six CE ranks
	 * (engine_type 11/12/13) FIRST and the GR-class channels after, so the
	 * cap was always spent before the copy-carrying GR-class channels
	 * (0x5c000059 family - the r595 finding: "the driver's relocation /
	 * H2D copies live on a compute channel") could be logged. Session 48
	 * concluded "the copy channel's lookahead read empty" from captures
	 * where that channel was never in the logged set at all. 24 covers
	 * every drained channel of a live client with margin; the lookahead
	 * depth 6 covers the copy behind the launch's own small pushes.
	 *
	 * r604: also name every channel the drained-only filter SKIPS because
	 * its live GP_PUT reads ahead of the pass consumption position. Those
	 * are exactly the channels the r590 CE watermark watches - but that
	 * guard skips engine_type==0, so a published backlog on a GR-class
	 * copy channel is invisible to every existing guard; the capture must
	 * show it so a red decision can be attributed to write-ahead (put ==
	 * last, entries logged below) vs published-backlog (put != last,
	 * logged here) without guessing.
	 */
	for (k = 0; k < svc_pass_local_n && logged < 24; k++) {
		const struct svc_channel *c = &svc_pass_local[k];
		u32 put = 0, j;

		if (!c->valid || c->h_object == self->h_object ||
		    !c->gpfifo_va || !c->gpfifo_entries || !c->userd_pa)
			continue;
		if (svc_read_ap(vgpu, c->userd_pa + SVC_USERD_GP_PUT,
				c->userd_as, &put, sizeof(put)))
			continue;
		put %= c->gpfifo_entries;
		if (put != ((u32)c->last_get % c->gpfifo_entries)) {
			/* real published backlog */
			if (backlog_logged < 12) {
				backlog_logged++;
				pr_info("vgsp-gr: peek-backlog h=0x%x eng=%u put=%u last=%u\n",
					c->h_object, c->engine_type, put,
					(u32)c->last_get);
			}
			continue;
		}
		pr_info("vgsp-gr: peek h=0x%x eng=%u put=%u last=%u\n",
			c->h_object, c->engine_type, put, (u32)c->last_get);
		for (j = 1; j <= 6; j++) {
			u32 idx = ((u32)c->last_get + j) % c->gpfifo_entries;
			u8 ent[SVC_GPFIFO_ENTRY_SIZE];
			u32 e0, e1, len;
			u64 va;

			if (svc_read_va(vgpu,
					c->gpfifo_va +
					(u64)idx * SVC_GPFIFO_ENTRY_SIZE,
					ent, sizeof(ent)))
				break;
			memcpy(&e0, ent, 4);
			memcpy(&e1, ent + 4, 4);
			va = ((u64)(e1 & 0xff) << 32) |
			     (u64)(e0 & 0xfffffffc);
			len = ((e1 >> 10) & 0x1fffff) << 2;
			if (!va || !len || len > SVC_PUSH_MAX)
				break;
			pr_info("vgsp-gr: peek   +%u idx=%u va=0x%llx len=%u ident_match=%d\n",
				j, idx, va, len,
				c->slot_ops_ident[idx] ==
					((u64)e0 | ((u64)e1 << 32)));
		}
		logged++;
	}
}

/*
 * r576 DIAG: the GR launch-decision witness (gsp_phys_gr_dec_log=N budget
 * per boot). Logged from svc_gr_request right after the fill, for launches
 * whose fill saw dropped pages / a partial argument set or whose decision
 * point carries a dstpend/copy-pending verdict - i.e. exactly the draws the
 * r566/r567/r568 guards can defer or (on their blind spots) forward. The
 * data-page list is the operand evidence: each VA -> guest PA the engine
 * will read; a wrong-but-valid PA here (vs the page the client's H2D wrote
 * for the same VA) is the failure mechanism the readback lottery draws.
 */
unsigned gsp_phys_gr_dec_log_max;
static unsigned svc_gr_dec_log;

static void svc_gr_dec_dump(const struct svc_channel *ch)
{
	bool dstpend, copypend, ceback;
	u32 i, n = 0;

	if (svc_gr_dec_log >= gsp_phys_gr_dec_log_max)
		return;
	svc_gr_dec_log++;

	dstpend = svc_gr_dstpend_overlap();
	copypend = svc_copy_pending();
	ceback = svc_ce_stream_backlog(NULL, ch);

	pr_info("vgsp-gr: GR-DEC h=0x%x push=0x%llx n_data=%u dropped=%u partial=%d stalled=%d dstpend=%d copypend=%d ceback=%d defer_exp=%d\n",
		ch->h_object, svc_gr_cand.push_va, svc_fwd_req.gr_n_data,
		svc_fwd_req.gr_dropped,
		svc_fwd_req.gr_arg_partial ? 1 : 0,
		svc_gr_data_stalled ? 1 : 0,
		dstpend ? 1 : 0, copypend ? 1 : 0,
		ceback ? 1 : 0,
		svc_gr_defer_expired(svc_gr_cand.push_va) ? 1 : 0);

	/*
	 * r577: raised from 32 to 256 pages - the mail VADD's fill carried
	 * n_data=969 pages and the red-draw divergence (a wrong-but-similar
	 * input page) can sit beyond the first 32 pages.
	 */
	for (i = 0; i < svc_fwd_req.gr_n_data && i < 256; i++)
		pr_info("vgsp-gr: GR-DEC data[%u] va=0x%llx pa=0x%llx ap=%u reloc=0x%llx\n",
			i, svc_fwd_req.gr_data[i].va,
			svc_fwd_req.gr_data[i].pa, svc_fwd_req.gr_data[i].ap,
			svc_fwd_req.gr_data[i].reloc_va);

	for (i = 0, n = 0; i < svc_dstpend_n && n < 16; i++) {
		if (!svc_dstpend[i].va_page)
			continue;
		n++;
		pr_info("vgsp-gr: GR-DEC dstpend va=0x%llx age_ms=%u\n",
			svc_dstpend[i].va_page,
			jiffies_to_msecs(jiffies - svc_dstpend[i].since));
	}

	for (i = 0, n = 0; i < SVC_OPDEF_SLOTS && n < 8; i++) {
		if (!svc_opdef[i].active || !svc_opdef[i].n)
			continue;
		n++;
		pr_info("vgsp-gr: GR-DEC opdef h=0x%x entry=%u n=%u age_ms=%u\n",
			svc_opdef[i].h_object, svc_opdef[i].entry_idx,
			svc_opdef[i].n,
			jiffies_to_msecs(jiffies - svc_opdef[i].since));
	}
}

static bool svc_gr_request(struct nv_vgpu_device *vgpu,
			   const struct svc_channel *ch)
{
	int rc;

	/* m156: never let a previous call's busy verdict leak into an early
	 * (candidate-mismatch) return; only the busy paths below set it. */
	svc_gr_busy_defer = false;
	/*
	 * The candidate is per-channel: a capture left unconsumed by an
	 * earlier pass (e.g. the entry was held before its request) must never
	 * be queued against a different channel's handle by that channel's
	 * own end-of-pass request call. fail4: with several reserved ring
	 * slots, select THIS channel's oldest unconsumed candidate first.
	 */
	if (gsp_phys_gr_forward_enabled()) {
		u32 ri;

		for (ri = 0; ri < SVC_GR_CAND_RING; ri++) {
			u32 rp = (svc_gr_cand_pos + ri) % SVC_GR_CAND_RING;

			if (svc_gr_cand_ring[rp].valid &&
			    !svc_gr_cand_ring[rp].offered &&
			    svc_gr_cand_ring[rp].h_object == ch->h_object) {
				svc_gr_cand_pos = rp;
				break;
			}
		}
	}
	if (!gsp_phys_gr_forward_enabled() || !svc_gr_cand.valid ||
	    svc_gr_cand.h_object != ch->h_object)
		return false;
	svc_gr_data_stalled = false;	/* m150: only the fill sets this */
	svc.fwd_gr_req++;
	if (!gsp_phys_backend_gr_ready() || !gsp_phys_guest_mem_enabled()) {
		svc.fwd_gr_refused++;
		svc.fwd_gr_fallback++;
		svc_gr_bridge_fallback(vgpu);
		return false;
	}
	/*
	 * Never reuse the request slot while a hold is active; the held
	 * request's done/hw_rc are still being read. The capture falls back.
	 */
	if (svc_fwd_hold.active) {
		svc.fwd_gr_refused++;
		svc.fwd_gr_fallback++;
		/*
		 * m159: with the bridge disabled the capture is not consumed:
		 * the candidate survives for the caller's bounded
		 * wait+retry (the launch can still run once the active
		 * forward resolves). With the bridge enabled the fallback
		 * owns the work and consumes the candidate as before.
		 */
		if (!gsp_cuda_bridge_enabled()) {
			svc_gr_busy_defer = true;
			return false;
		}
		svc_gr_bridge_fallback(vgpu);
		return false;
	}
	mutex_lock(&svc_fwd_lock);
	if (svc_fwd_paused ||
	    test_and_set_bit_lock(SVC_FWD_INFLIGHT, &svc_fwd_state)) {
		mutex_unlock(&svc_fwd_lock);
		svc.fwd_gr_refused++;
		svc.fwd_gr_fallback++;
		if (!gsp_cuda_bridge_enabled()) {
			svc_gr_busy_defer = true;
			return false;
		}
		svc_gr_bridge_fallback(vgpu);
		return false;
	}
	/*
	 * m143: drain the host injection queue before resolving the launch's
	 * pages. The watcher's pins for the client's a/b/c buffers can land
	 * between the service loop's map_add drain and this capture; the fill
	 * then misses them, nothing is relocated, and the win0 param page the
	 * SM reads keeps the driver's original guest VAs (the second client's
	 * all-zero results, rk1: candidate[0..2] -> 0 new pages). Draining
	 * here closes that window; svc_handle_map_add() runs on this same
	 * service thread, so there is no race with the loop's own drain.
	 */
	svc_handle_map_add();
	rc = svc_gr_req_fill(vgpu, ch);
	if (rc) {
		clear_bit_unlock(SVC_FWD_INFLIGHT, &svc_fwd_state);
		mutex_unlock(&svc_fwd_lock);
		svc.fwd_gr_refused++;
		svc.fwd_gr_fallback++;
		if ((svc.fwd_gr_fallback & SVC_FWD_LOG_MASK) == 1)
			pr_info("vgsp-work: GR forward request refused rc=%d h=0x%x push=0x%llx; bridge fallback\n",
				rc, ch->h_object, svc_gr_cand.push_va);
		svc_gr_bridge_fallback(vgpu);
		return false;
	}
	/*
	 * r576 DIAG: witness the decision inputs of the draws the guards
	 * care about (see svc_gr_dec_dump).
	 */
	if (gsp_phys_gr_dec_log_max &&
	    (svc_fwd_req.gr_dropped > 0 || svc_fwd_req.gr_arg_partial ||
	     svc_gr_data_stalled || svc_gr_dstpend_overlap() ||
	     svc_copy_pending() || svc_ce_stream_backlog(vgpu, ch)))
		svc_gr_dec_dump(ch);
	/*
	 * r541: launch-ordering guard. The fill's data pages are what the
	 * engine will read; if any of them is the target of a device copy
	 * that decoded but has NOT executed yet (svc_dstpend_note - the
	 * smiley/streams2 class: the client's memcpy completed on its
	 * release while the H2D op was still held, and the launch read the
	 * PREVIOUS page), do not forward: return the busy-defer verdict so
	 * the pump holds the entry through its bounded retry window and
	 * re-captures once the copy has run (or the dstpend window expired,
	 * which restores the historical forward). Bounded by the same
	 * busy-defer + gr_hold machinery as every other busy refusal, so it
	 * can never hang the launch.
	 */
	if (svc_gr_dstpend_overlap()) {
		if (!svc_gr_defer_expired(svc_gr_cand.push_va)) {
			clear_bit_unlock(SVC_FWD_INFLIGHT, &svc_fwd_state);
			mutex_unlock(&svc_fwd_lock);
			svc_gr_busy_defer = true;
			svc.fwd_gr_refused++;
			svc.fwd_gr_dstpend++;
			if (svc.fwd_gr_dstpend_log < 32) {
				svc.fwd_gr_dstpend_log++;
				pr_info("vgsp-work: GR forward deferred h=0x%x push=0x%llx (data page has an unexecuted device write; bounded retry)\n",
					ch->h_object, svc_gr_cand.push_va);
			}
			return false;
		}
		/*
		 * r583: the absolute defer cap expired while a data page still
		 * overlaps a pending device write (r581 saxpy live: GR-DEC
		 * dstpend=1 defer_exp=1 -> forwarded anyway -> bad=524121
		 * with dstpend ages 9.5-85 s). Never forward a KNOWN-stale
		 * operand: fail-closed - author the candidate's QMD
		 * completion in software (forward-only, latched so the
		 * consume tail cannot author it twice) and refuse the
		 * engine launch. The client completes; the engine stays
		 * away from a page whose writer never ran. Witnessed.
		 */
		svc.fwd_gr_refused++;
		svc.fwd_gr_closed++;
		if (svc_gr_cand.rel_va) {
			svc_gr_sw_release(vgpu, ch->h_object,
					  svc_gr_cand.rel_va,
					  svc_gr_cand.rel_payload);
			svc_gr_cand.rel_done = true;
		}
		/*
		 * r633: deliver the parked push-level release records too - a
		 * fail-closed refusal still completes the client's tracking
		 * word (forward-only; a record already applied is skipped).
		 */
		{
			static struct svc_fwd_rel parked[SVC_FWD_REL_MAX];
			u8 parked_n = 0;

			if (svc_grpark_get(vgpu, ch->h_object,
					   svc_gr_cand.push_va, parked,
					   &parked_n)) {
				svc_fwd_rel_apply_all(vgpu, ch, parked,
						      parked_n);
				svc_grpark_drop(vgpu, ch->h_object,
						svc_gr_cand.push_va);
			}
		}
		svc_gr_cand.offered = true;
		svc_gr_cand.valid = false;
		if (svc.fwd_gr_closed_log < 32) {
			svc.fwd_gr_closed_log++;
			pr_warn("vgsp-work: GR forward REFUSED at defer cap h=0x%x push=0x%llx (data page still has an unexecuted device write; fail-closed, QMD release authored in software)\n",
				ch->h_object, svc_gr_cand.push_va);
		}
		clear_bit_unlock(SVC_FWD_INFLIGHT, &svc_fwd_state);
		mutex_unlock(&svc_fwd_lock);
		return false;	/* no busy-defer: the pump consumes; the
				 * candidate is owned and sw-completed */
	}
	/*
	 * r590: the CE submission watermark. A launch must not be forwarded
	 * while a CE ring still holds entries the pump has not consumed yet:
	 * those are the client's stream-ordered copies, and an entry the
	 * pump has not decoded cannot be seen by the r541 dstpend guard
	 * (decoded copies only) nor by the r568 opdef gate (decoded holds
	 * only). The r589 mail VADD drew exactly this: the h_b H2D entries
	 * sat behind a translation-held CE entry, the pump's last read of the
	 * ring's GP_PUT was 92 while the guest had already submitted 95, the
	 * GR channel was processed later in the same pass and the launch was
	 * forwarded with the b page still zero (c = a + 0).
	 *
	 * The watermark is read LIVE (USERD GP_PUT) against THIS pass's
	 * consumption position (the pump runs CE channels before GR ones, so
	 * local.last_get already includes everything this pass consumed).
	 * r588's proxy failed because it compared the live table's stale
	 * last_get against a put sampled in a different epoch; both sides of
	 * this comparison come from the same channel and the same pass.
	 *
	 * Bounded by the normal busy-defer window; at the absolute cap the
	 * historical forward stands (witnessed) - the guard delays a launch,
	 * it never refuses one, so it cannot recreate r588's mail refusal.
	 */
	svc_gr_peek_lookahead(vgpu, ch);
	if (svc_ce_stream_backlog(vgpu, ch)) {
		if (!svc_gr_defer_expired(svc_gr_cand.push_va)) {
			clear_bit_unlock(SVC_FWD_INFLIGHT, &svc_fwd_state);
			mutex_unlock(&svc_fwd_lock);
			svc_gr_busy_defer = true;
			svc.fwd_gr_refused++;
			svc.fwd_gr_dstpend++;
			if (svc.fwd_gr_dstpend_log < 32) {
				svc.fwd_gr_dstpend_log++;
				pr_info("vgsp-work: GR forward deferred h=0x%x push=0x%llx (CE ring has unconsumed entries; stream-order watermark)\n",
					ch->h_object, svc_gr_cand.push_va);
			}
			return false;
		}
		svc.fwd_gr_cewm_cap++;
		if (svc.fwd_gr_cewm_log < 32) {
			svc.fwd_gr_cewm_log++;
			pr_warn("vgsp-work: GR forward at defer cap h=0x%x push=0x%llx (CE ring still has unconsumed entries; historical forward)\n",
				ch->h_object, svc_gr_cand.push_va);
		}
	}
	/*
	 * r568: the coarse companion gate - any unexecuted CE write at all
	 * (see svc_copy_pending). Covers the dropped-argument-base case the
	 * page-level guard cannot see (the r571 mail b-copy).
	 */
	if (svc_copy_pending() &&
	    (svc_fwd_req.gr_arg_partial || svc_fwd_req.gr_dropped > 0) &&
	    !svc_gr_defer_expired(svc_gr_cand.push_va)) {
		clear_bit_unlock(SVC_FWD_INFLIGHT, &svc_fwd_state);
		mutex_unlock(&svc_fwd_lock);
		svc_gr_busy_defer = true;
		svc.fwd_gr_refused++;
		svc.fwd_gr_dstpend++;
		if (svc.fwd_gr_dstpend_log < 32) {
			svc.fwd_gr_dstpend_log++;
			pr_info("vgsp-work: GR forward deferred h=0x%x push=0x%llx (a CE write is unexecuted; bounded retry)\n",
				ch->h_object, svc_gr_cand.push_va);
		}
		return false;
	}
	/*
	 * r543: a partially-resolved ARGUMENT set must not forward either -
	 * the engine would run with a stale/zero operand (the r542 matmul
	 * wedge: 2 of 13 high arg bases resolved 0 pages, the fill proceeded
	 * "fill hold disabled (log-only)", the engine fetched the QMD and
	 * wrote nothing: NOWRITE-AMBIGUOUS fe_esr=0x80000000, client read
	 * zeros). Defer once per push VA through the bounded busy-defer
	 * retry so the pins can land; the latch (svc_gr_arg_defer_ok) keeps
	 * a genuinely junk pointer word from paying the window on every
	 * launch. After the retry the historical forward stands - the guard
	 * delays, it cannot hang.
	 */
	if (svc_fwd_req.gr_arg_partial && !svc_gr_data_stalled &&
	    !svc_gr_defer_expired(svc_gr_cand.push_va) &&
	    svc_gr_arg_defer_ok(svc_gr_cand.push_va)) {
		clear_bit_unlock(SVC_FWD_INFLIGHT, &svc_fwd_state);
		mutex_unlock(&svc_fwd_lock);
		svc_gr_busy_defer = true;
		svc.fwd_gr_refused++;
		svc.fwd_gr_argdefer++;
		if (svc.fwd_gr_argdefer_log < 32) {
			svc.fwd_gr_argdefer_log++;
			pr_info("vgsp-work: GR forward deferred h=0x%x push=0x%llx (partial argument set: %u page(s) unresolved; bounded retry)\n",
				ch->h_object, svc_gr_cand.push_va,
				svc_fwd_req.gr_dropped);
		}
		return false;
	}
	/*
	 * r586: the defer cap expired with argument pages still unresolved -
	 * fail-closed like the r583 dstpend cap. The historical path
	 * forwarded the launch with the partial set and the engine read
	 * stale/zero operands (r585 boot saxpy: n_data=969 dropped=7
	 * partial=1 -> forwarded at the cap -> bad=1047527 csum=130523290;
	 * r584 matmul: n_data=2 dropped=18 -> r564 degenerate refusal ->
	 * no-write). Refuse the forward, author the completion in software,
	 * consume; the dropped pages were already demanded through the pin
	 * channel (r585) so the retry path had its chance first.
	 *
	 * r612: refuse only a DEGENERATE fill - one whose dropped set is at
	 * least as large as the resolved set (r584's 2 resolved / 18
	 * dropped). A launch with a full resolved window (969 resolved /
	 * 9 dropped) whose unresolved candidates are still unresolved at
	 * the absolute cap has them stalled in EVERY source for the whole
	 * window; they are the param page's decoy/foreign pointers (the
	 * r611 streams2 first-client capture: candidates 0x783299000000 /
	 * 0x783297000000, `stalled VA` from the first fill, no pin, no
	 * walk, no ledger, never resolving in the run) - waiting longer
	 * cannot help, and refusing converts a launch whose real operands
	 * all resolved into a guaranteed no-write client failure (streams2
	 * bad=65534). At the cap the copy-related guards (dstpend, CE
	 * watermark) have already cleared or the refusal branches above
	 * win first, so a non-degenerate fill forwards historically,
	 * loudly witnessed.
	 */
	if (svc_fwd_req.gr_arg_partial && !svc_gr_data_stalled &&
	    svc_gr_defer_expired(svc_gr_cand.push_va) &&
	    svc_fwd_req.gr_n_data < svc_fwd_req.gr_dropped) {
		svc.fwd_gr_refused++;
		svc.fwd_gr_closed++;
		if (svc_gr_cand.rel_va) {
			svc_gr_sw_release(vgpu, ch->h_object,
					  svc_gr_cand.rel_va,
					  svc_gr_cand.rel_payload);
			svc_gr_cand.rel_done = true;
		}
		/* r633: deliver the parked push-level release records too. */
		{
			static struct svc_fwd_rel parked[SVC_FWD_REL_MAX];
			u8 parked_n = 0;

			if (svc_grpark_get(vgpu, ch->h_object,
					   svc_gr_cand.push_va, parked,
					   &parked_n)) {
				svc_fwd_rel_apply_all(vgpu, ch, parked,
						      parked_n);
				svc_grpark_drop(vgpu, ch->h_object,
						svc_gr_cand.push_va);
			}
		}
		svc_gr_cand.offered = true;
		svc_gr_cand.valid = false;
		if (svc.fwd_gr_closed_log < 32) {
			svc.fwd_gr_closed_log++;
			pr_warn("vgsp-work: GR forward REFUSED at defer cap h=0x%x push=0x%llx (argument pages still unresolved: %u; fail-closed, QMD release authored in software)\n",
				ch->h_object, svc_gr_cand.push_va,
				svc_fwd_req.gr_dropped);
		}
		clear_bit_unlock(SVC_FWD_INFLIGHT, &svc_fwd_state);
		mutex_unlock(&svc_fwd_lock);
		return false;	/* no busy-defer: the pump consumes; the
				 * candidate is owned and sw-completed */
	}
	/*
	 * r612: see the refusal note above - a non-degenerate fill at the cap
	 * forwards historically (witnessed once per budget slot).
	 */
	if (svc_fwd_req.gr_arg_partial && !svc_gr_data_stalled &&
	    svc_gr_defer_expired(svc_gr_cand.push_va)) {
		svc.fwd_gr_argfw++;
		if (svc.fwd_gr_argfw_log < 32) {
			svc.fwd_gr_argfw_log++;
			pr_info("vgsp-work: GR forward at defer cap h=0x%x push=0x%llx (partial argument set: %u dropped of %u resolved; stalled candidates never resolve, forwarding historically)\n",
				ch->h_object, svc_gr_cand.push_va,
				svc_fwd_req.gr_dropped,
				svc_fwd_req.gr_n_data);
		}
	}
	/*
	 * m150: the fill found high argument pointers that no source can
	 * translate (the second-client zeros class). Do NOT forward a launch
	 * whose kernel would dereference unresolved pointers: leave the
	 * candidate unconsumed and return false so the pump holds the entry
	 * and retries it on later passes (svc_gr_data_stalled), bounded by
	 * the channel's gr_hold window at the call site. Once the window
	 * expires the entry is consumed exactly as before.
	 */
	if (svc_gr_data_stalled && gsp_phys_gr_fill_hold) {
		u64 lva = svc_fwd_req.gr_push_va;
		/*
		 * The channel is the pump's mutable live bookkeeping object
		 * (the const view exists for the read-only gates); these
		 * record fields are the same ones the pump's hold writes,
		 * on this same service thread.
		 */
		struct svc_channel *mch = (struct svc_channel *)ch;

		/*
		 * GRFIX FIX1b (r213): the ABSOLUTE per-launch bound. The
		 * first hold of this push VA arms a fixed deadline
		 * (svc_gr_hold_bound_expired) that nothing re-arms; once it
		 * passes, the launch PROCEEDS exactly as the pre-8b058884
		 * path - the candidate is consumed below and forwarded
		 * best-effort - so the guest is never blocked by a page that
		 * never resolves. r213: a slot-keyed deadline was re-armed
		 * on every re-decode (the same launch is replayed at
		 * different GPFIFO slots after rewinds) and held one launch
		 * for 216+ s until the client's 240 s timeout killed it.
		 * GRFIX FIX1e: gated by gsp_phys_gr_fill_hold (default 0) -
		 * with the gate off the fill never stalls on drops, so this
		 * block only ever sees the historical aggregate stall.
		 */
		if (svc_gr_hold_bound_expired(mch, lva)) {
			svc.fwd_gr_hold_exp++;
			if (!mch->gr_hold_exp_logged) {
				mch->gr_hold_exp_logged = true;
				pr_info("vgsp-gr: GRFILL-EXPIRED launch=0x%llx dropped=%u waited_ms=%u\n",
					lva, svc_fwd_req.gr_dropped,
					jiffies_to_msecs(jiffies -
							 mch->gr_hold_dead_since));
			}
			svc_gr_data_stalled = false;	/* proceed: forward */
			if (svc_gr_retry_log < 64) {
				svc_gr_retry_log++;
				pr_info("vgsp-gr: GRFILL-PROCEED launch=0x%llx (bound expired; forwarding best-effort)\n",
					lva);
			}
		}
	}
	if (svc_gr_data_stalled &&
	    !svc_gr_defer_expired(svc_gr_cand.push_va)) {
		clear_bit_unlock(SVC_FWD_INFLIGHT, &svc_fwd_state);
		mutex_unlock(&svc_fwd_lock);
		svc.fwd_gr_refused++;
		svc.fwd_gr_defer++;
		if ((svc.fwd_gr_defer & SVC_FWD_LOG_MASK) == 1)
			pr_info("vgsp-work: GR launch held (data args unresolved) h=0x%x push=0x%llx defer=%llu\n",
				ch->h_object, svc_gr_cand.push_va,
				svc.fwd_gr_defer);
		return false;	/* candidate kept: the pump retries the entry */
	}
	/*
	 * r633: this launch may have been held in an earlier pass whose decode
	 * recorded its push-level release records - records that are per-decode
	 * state and were parked at the hold's break. Restore them now so the
	 * caller's hold-engage holds THIS push's records (a queued launch from
	 * the capture ring is not accompanied by a re-decode, so the current
	 * svc_fwd_rel[] can be empty or belong to another entry; the r632 mail
	 * hang: the vadd push's tracking release never landed and the client
	 * spun in cudaDeviceSynchronize).
	 */
	{
		static struct svc_fwd_rel parked[SVC_FWD_REL_MAX];
		u8 parked_n = 0;

		if (svc_grpark_get(vgpu, ch->h_object,
				   svc_gr_cand.push_va, parked, &parked_n)) {
			if (parked_n > SVC_FWD_REL_MAX)
				parked_n = SVC_FWD_REL_MAX;
			memcpy(svc_fwd_rel, parked, sizeof(svc_fwd_rel));
			svc_fwd_rel_n = parked_n;
			svc_fwd_defer_armed = true;
			svc_grpark_drop(vgpu, ch->h_object,
					svc_gr_cand.push_va);
			if (svc_grpark_log < 32) {
				svc_grpark_log++;
				pr_info("vgsp-work: GR parked releases restored h=0x%x push=0x%llx n=%u va0=0x%llx pay0=%u\n",
					ch->h_object, svc_gr_cand.push_va,
					parked_n, parked[0].va,
					parked[0].payload);
			}
		}
	}
	/*
	 * The candidate is consumed: the request copy owns it from here, so a
	 * later capture/replay cannot re-offer it and the bridge is only
	 * reached through the request's own latch.
	 */
	svc_gr_cand.offered = true;
	svc_gr_cand.valid = false;
	svc_fwd_requests++;
	if (!svc_fwd_wq) {
		svc_fwd_wq = alloc_ordered_workqueue("gsp-phys-work", 0);
		if (!svc_fwd_wq) {
			clear_bit_unlock(SVC_FWD_INFLIGHT, &svc_fwd_state);
			svc_fwd_dropped++;
			mutex_unlock(&svc_fwd_lock);
			svc_gr_req_bridge_fallback(vgpu);
			return false;
		}
	}
	if (!queue_work(svc_fwd_wq, &svc_fwd_work)) {
		clear_bit_unlock(SVC_FWD_INFLIGHT, &svc_fwd_state);
		svc_fwd_dropped++;
		mutex_unlock(&svc_fwd_lock);
		svc_gr_req_bridge_fallback(vgpu);
		return false;
	}
	mutex_unlock(&svc_fwd_lock);
	return true;
}

/*
 * Called only from the service thread (the pump). Returns true when a guest
 * (hardware-copy) request was queued; the caller then decides whether to hold
 * the entry for its deferred releases. All wave-1 gates are unchanged.
 */
static bool svc_fwd_request(struct nv_vgpu_device *vgpu,
			    const struct svc_channel *ch)
{
	if (!ch->engine_type)
		return svc_gr_request(vgpu, ch);
	if (!gsp_phys_work_forward_enabled())
		return false;
	/* Classify this decode pass's candidate for the run summary. */
	svc_fwd_cand_note();
	if (!gsp_phys_backend_work_ready()) {
		svc_fwd_dropped++;
		if ((svc_fwd_dropped & SVC_FWD_LOG_MASK) == 1)
			pr_info("vgsp-work: shadow request dropped (backend not ready) dropped=%llu\n",
				svc_fwd_dropped);
		return false;
	}
	/*
	 * P6b wave 1.5: never reuse the request slot while a hold is active -
	 * the held request's done/hw_rc are still being read. The caller
	 * applies this pass's recorded releases inline instead.
	 */
	if (svc_fwd_hold.active) {
		svc_fwd_dropped++;
		if ((svc_fwd_dropped & SVC_FWD_LOG_MASK) == 1)
			pr_info("vgsp-work: shadow request dropped (release hold active) dropped=%llu\n",
				svc_fwd_dropped);
		return false;
	}
	mutex_lock(&svc_fwd_lock);
	if (svc_fwd_paused) {
		mutex_unlock(&svc_fwd_lock);
		svc_fwd_dropped++;
		if ((svc_fwd_dropped & SVC_FWD_LOG_MASK) == 1)
			pr_info("vgsp-work: shadow request dropped (forwarding paused for release) dropped=%llu\n",
				svc_fwd_dropped);
		return false;
	}
	if (test_and_set_bit_lock(SVC_FWD_INFLIGHT, &svc_fwd_state)) {
		mutex_unlock(&svc_fwd_lock);
		svc_fwd_dropped++;
		if ((svc_fwd_dropped & SVC_FWD_LOG_MASK) == 1)
			pr_info("vgsp-work: shadow request dropped (one in flight) dropped=%llu\n",
				svc_fwd_dropped);
		return false;
	}
	/*
	 * Fill the request slot before queueing (INFLIGHT is held, so no
	 * other writer can race it). A captured candidate runs on the guest
	 * path only when gsp_phys_guest_mem=1; otherwise, and with no
	 * candidate, the request stays the unchanged ladder shadow. defer is
	 * snapshotted here (the release records are per-decode-pass state
	 * that the next pass resets): only a guest request whose push
	 * deferred releases is held.
	 */
	svc_fwd_req.done = false;
	svc_fwd_req.hw_rc = 0;
	memset(&svc_fwd_req.fault, 0, sizeof(svc_fwd_req.fault));
	/*
	 * A CE request must clear the GR mode bit: a prior GR request leaves
	 * gr=true in the shared slot, and svc_fwd_work_fn dispatches on it, so
	 * without this a CE request would run the stale GR branch (and the
	 * return value below would report a queue that never happened).
	 */
	svc_fwd_req.gr = false;
	svc_fwd_req.gr_bridge_done = false;
	svc_fwd_req.guest = svc_fwd_cand.valid &&
			    gsp_phys_guest_mem_enabled();
	svc_fwd_req.defer = svc_fwd_req.guest && svc_fwd_defer_armed &&
			    svc_fwd_rel_n > 0;
	/*
	 * P6c: choose the one relayed record for this request (if any). The
	 * selection is reset with the rest of the slot every time the releases
	 * do not qualify, so a later pass can never replay a stale pick.
	 */
	svc_fwd_relay_select(&svc_fwd_req);
	if (svc_fwd_req.guest) {
		svc_fwd_req.vgpu = vgpu;
		svc_fwd_req.src_kind = svc_fwd_cand.src_kind;
		svc_fwd_req.dst_kind = svc_fwd_cand.dst_kind;
		svc_fwd_req.src_page = svc_fwd_cand.src_page;
		svc_fwd_req.dst_page = svc_fwd_cand.dst_page;
		svc_fwd_req.src_off = svc_fwd_cand.src_off;
		svc_fwd_req.dst_off = svc_fwd_cand.dst_off;
		svc_fwd_req.bytes = svc_fwd_cand.bytes;
		svc.fwd_guest_req++;
	} else {
		svc_fwd_req.vgpu = NULL;
		svc_fwd_req.src_kind = 0;
		svc_fwd_req.dst_kind = 0;
		svc_fwd_req.src_page = 0;
		svc_fwd_req.dst_page = 0;
		svc_fwd_req.src_off = 0;
		svc_fwd_req.dst_off = 0;
		svc_fwd_req.bytes = 0;
	}
	svc_fwd_requests++;
	if (!svc_fwd_wq) {
		/*
		 * Lazy, on the service thread only: no workqueue exists at all
		 * while the parameter is off.
		 */
		svc_fwd_wq = alloc_ordered_workqueue("gsp-phys-work", 0);
		if (!svc_fwd_wq) {
			clear_bit_unlock(SVC_FWD_INFLIGHT, &svc_fwd_state);
			svc_fwd_dropped++;
			mutex_unlock(&svc_fwd_lock);
			return false;
		}
	}
	if (!queue_work(svc_fwd_wq, &svc_fwd_work)) {
		clear_bit_unlock(SVC_FWD_INFLIGHT, &svc_fwd_state);
		svc_fwd_dropped++;
		mutex_unlock(&svc_fwd_lock);
		return false;
	}
	mutex_unlock(&svc_fwd_lock);
	return svc_fwd_req.guest || svc_fwd_req.gr;
}

/*
 * Backend release lifetime hooks (see gsp_sema_service.h): quiesce pauses new
 * requests under svc_fwd_lock and waits for the in-flight one; the work item
 * never takes that lock, so the wait cannot deadlock and is bounded by the
 * submit's 200 ms poll cap.
 */
void gsp_sema_service_work_quiesce(void)
{
	bool canceled;

	mutex_lock(&svc_fwd_lock);
	svc_fwd_paused = true;
	canceled = cancel_work_sync(&svc_fwd_work);
	/*
	 * A work item canceled before it ran never clears INFLIGHT nor
	 * publishes its outcome: do both here so the bit is never stranded
	 * and a held entry resolves through the abort path instead of
	 * waiting out its timeout.
	 */
	if (canceled) {
		clear_bit_unlock(SVC_FWD_INFLIGHT, &svc_fwd_state);
		svc_fwd_req.hw_rc = -ECANCELED;
		smp_store_release(&svc_fwd_req.done, true);
	}
	if (READ_ONCE(svc_fwd_hold.active))
		WRITE_ONCE(svc_fwd_hold.aborted, true);
	mutex_unlock(&svc_fwd_lock);
}

void gsp_sema_service_work_resume(void)
{
	mutex_lock(&svc_fwd_lock);
	svc_fwd_paused = false;
	mutex_unlock(&svc_fwd_lock);
}

/*
 * P6b wave-1 guest-forwarding counters for the gsp-phys-state work_guest
 * line (see gsp_sema_service.h). Plain reads: the service thread and the
 * work item are the only writers and the values are monotonic.
 */
void gsp_sema_service_fwd_guest_stats(u64 *req, u64 *fallback, u64 *ok)
{
	if (req)
		*req = svc.fwd_guest_req;
	if (fallback)
		*fallback = svc.fwd_guest_fallback;
	if (ok)
		*ok = svc.fwd_guest_ok;
}

/*
 * P6b wave-1 candidate accounting (see gsp_sema_service.h): per-request
 * classification of the captured operand mix plus guest-work resolution
 * failures. Same plain-read discipline as the stats above.
 */
void gsp_sema_service_fwd_cand_stats(u64 *none, u64 *sys_sys, u64 *mixed,
				     u64 *vid_vid, u64 *resolve_fail)
{
	if (none)
		*none = svc.fwd_cand_none;
	if (sys_sys)
		*sys_sys = svc.fwd_cand_sys_sys;
	if (mixed)
		*mixed = svc.fwd_cand_mixed;
	if (vid_vid)
		*vid_vid = svc.fwd_cand_vid_vid;
	if (resolve_fail)
		*resolve_fail = svc.fwd_guest_resolve_fail;
}

/*
 * P6b wave-1.5/wave-2 deferred-release and copy counters for the
 * gsp-phys-state work_guard line (see gsp_sema_service.h). Same plain-read
 * discipline as the wave-1 stats above.
 */
void gsp_sema_service_fwd_hold_stats(u64 *copy_skipped, u64 *copy_soft,
				     u64 *copy_fail, u64 *deferred,
				     u64 *applied, u64 *fallback,
				     u64 *pending, u64 *overflow,
				     u64 *engaged, u64 *timeouts,
				     u64 *canceled)
{
	if (copy_skipped)
		*copy_skipped = svc.fwd_copy_skipped;
	if (copy_soft)
		*copy_soft = svc.fwd_copy_soft;
	if (copy_fail)
		*copy_fail = svc.fwd_copy_fail;
	if (deferred)
		*deferred = svc.fwd_rel_deferred;
	if (applied)
		*applied = svc.fwd_rel_applied;
	if (fallback)
		*fallback = svc.fwd_rel_fallback;
	if (pending)
		*pending = svc.fwd_rel_pending;
	if (overflow)
		*overflow = svc.fwd_rel_overflow;
	if (engaged)
		*engaged = svc.fwd_hold_engaged;
	if (timeouts)
		*timeouts = svc.fwd_hold_timeouts;
	if (canceled)
		*canceled = svc.fwd_hold_canceled;
}

/*
 * P6c completion-relay counters (see gsp_sema_service.h). Same plain-read
 * discipline as the wave-1/1.5 stats above.
 */
void gsp_sema_service_fwd_relay_stats(u64 *requested, u64 *ok, u64 *fallback,
				      u64 *skipped_sw, u64 *verify_fail,
				      u64 *resolve_fail)
{
	if (requested)
		*requested = svc.fwd_relay_requested;
	if (ok)
		*ok = svc.fwd_relay_ok;
	if (fallback)
		*fallback = svc.fwd_relay_fallback;
	if (skipped_sw)
		*skipped_sw = svc.fwd_relay_skipped_sw;
	if (verify_fail)
		*verify_fail = svc.fwd_relay_verify_fail;
	if (resolve_fail)
		*resolve_fail = svc.fwd_relay_resolve_fail;
}

/*
 * P6c C3 fault-delivery counters (see gsp_sema_service.h). Same plain-read
 * discipline as the wave-1/1.5/relay stats above.
 */
void gsp_sema_service_fwd_fault_stats(u64 *matched, u64 *unmatched,
				      u64 *delivered, u64 *no_event,
				      u64 *late_release)
{
	if (matched)
		*matched = svc.fwd_fault_matched;
	if (unmatched)
		*unmatched = svc.fwd_fault_unmatched;
	if (delivered)
		*delivered = svc.fwd_fault_delivered;
	if (no_event)
		*no_event = svc.fwd_fault_no_event;
	if (late_release)
		*late_release = svc.fwd_fault_late_release;
}

/*
 * GR forwarding counters for the gsp-phys-state work_gr line (see
 * gsp_sema_service.h). Same plain-read discipline as the stats above.
 */
void gsp_sema_service_fwd_gr_stats(u64 *req, u64 *ok, u64 *fallback,
				   u64 *refused, u64 *timeout, u64 *fault)
{
	if (req)
		*req = svc.fwd_gr_req;
	if (ok)
		*ok = svc.fwd_gr_ok;
	if (fallback)
		*fallback = svc.fwd_gr_fallback;
	if (refused)
		*refused = svc.fwd_gr_refused;
	if (timeout)
		*timeout = svc.fwd_gr_timeout;
	if (fault)
		*fault = svc.fwd_gr_fault;
}

/*
 * P6c: true while this channel owns an active RELAY hold. The pump's
 * per-pass notifier is suppressed for such a channel so the hold's verified
 * success edge (or the next pass after a failure resolution) is the single
 * completion post rather than a premature one before the guest release lands.
 */
static bool svc_fwd_relay_hold_active(struct nv_vgpu_device *vgpu,
				      const struct svc_channel *ch)
{
	return svc_fwd_hold.active && svc_fwd_hold.relay_armed &&
	       svc_fwd_hold.vgpu == vgpu &&
	       svc_fwd_hold.ch_handle == ch->h_object;
}

/*
 * A push VA whose primary translation did not parse may have been displaced
 * by a conflicting injection - the same race the pool-release fan-out
 * handles (two host tools inject the same VA page with different PAs and the
 * later store wins the table). Try the recorded displaced pair once; content
 * plausibility is the arbiter like every other push read.
 */
static bool svc_push_read_displaced(struct nv_vgpu_device *vgpu, u32 h,
				    u64 va, u8 *buf, u32 len)
{
	u64 pa = 0;
	int ap = 0;

	if (svc_ipin_alt_lookup(va, &pa, &ap))
		return false;
	if (svc_read_ap(vgpu, pa, svc_ap_of(ap), buf, len))
		return false;
	if (!svc_method_stream_plausible(buf, len))
		return false;
	svc_pushalt_hits++;
	if (gsp_sema_dbg && svc_pushalt_log < 32) {
		svc_pushalt_log++;
		pr_info("sema-pushalt: h=0x%x va=0x%llx pa=0x%llx\n",
			h, va, pa);
	}
	return true;
}

/*
 * Per-entry outcome probe (ISSUE-0002, r31+): names the exit the pump takes
 * for a CE entry when no release was applied. Shared per-session budget with
 * the entry-read log (svc.gpfifo_entry_log, reset by the session flush) so
 * the read lines and their outcomes interleave in order.
 */
static void svc_entry_outcome(const char *what, const struct svc_channel *ch,
			      u64 idx, u64 va, u32 len)
{
	if (!gsp_sema_dbg || svc.gpfifo_entry_log >= 16384)
		return;
	svc.gpfifo_entry_log++;
	pr_info("sema-entry: %s h=0x%x idx=%llu va=0x%llx len=%u want=%u exp=%u unread=%d\n",
		what, ch->h_object, idx, va, len, ch->entry_want,
		ch->expected_sem_payload, ch->unread_until ? 1 : 0);
}

/*
 * ISSUE-0002 (r47 diag): deferred scan of the emulated vidmem for the LIVE
 * CE USERD block of a channel whose ring-derived layout probe never turned
 * coherent. Reads the FB backing directly (same thread as the pump), logs
 * the layout probe result, the ring's entry0, and the first coherent
 * put/get blocks with put >= 2 (the live block after the client's follow-up
 * push; stale blocks are frozen at 1/1 or the previous session's values).
 * Bounded per session; diagnostic only.
 */
static void svc_userd_sweep(struct nv_vgpu_device *vgpu, struct svc_channel *ch,
			    u64 ring_pa, int ring_ap, int rrc)
{
	u8 *fb = (u8 *)vgpu->bars[1].vaddr;
	u32 p = 0, g = 0, off, hi = 0, lo = 0;
	int rc = -1;

	if (!gsp_sema_dbg || !fb || !ch->gpfifo_entries || ch->ce_index >= 32)
		return;
	if (svc_userd_sweep_log >= 90)
		return;
	svc_userd_sweep_log++;

	if (ring_pa)
		rc = svc_userd_probe(vgpu, ring_pa + 0x10000, ring_ap,
				     ch->gpfifo_entries, &p, &g);
	pr_info("sema-userd-sweep: h=0x%x rank=%u n=%u rrc=%d rpa=0x%llx rap=%d rc=%d p=%u g=%u\n",
		ch->h_object, ch->ce_index, svc_userd_sweep_n[ch->ce_index],
		rrc, ring_pa, ring_ap, rc, p, g);
	if (ring_pa) {
		u8 e[8];
		u32 e0 = 0, e1 = 0;

		if (!svc_read_ap(vgpu, ring_pa, ring_ap, e, sizeof(e))) {
			memcpy(&e0, e, 4);
			memcpy(&e1, e + 4, 4);
		}
		pr_info("sema-userd-sweep: h=0x%x e0=0x%x e1=0x%x\n",
			ch->h_object, e0, e1);
	}
	for (off = 0x80000; off + 8 <= svc_fb_shadow_size(vgpu) && off < 0x200000;
	     off += 0x1000) {
		u32 w0, w1;

		memcpy(&w0, fb + off, 4);
		memcpy(&w1, fb + off + 4, 4);
		if (!w0 || w0 > ch->gpfifo_entries || w1 > w0)
			continue;
		if (w0 >= 2) {
			if (hi < 4)
				pr_info("sema-userd-sweep: h=0x%x hit2 off=0x%x w0=%u w1=%u\n",
					ch->h_object, off, w0, w1);
			hi++;
		} else {
			lo++;
		}
	}
	pr_info("sema-userd-sweep: h=0x%x done hi=%u lo=%u\n",
		ch->h_object, hi, lo);
}

/*
 * STALLFREE r225: stale-epoch / stale-replay wedge watchdog.
 *
 * r225 evidence (witness-r225b.log): after a client was killed mid-run, a
 * fresh client's GR channel (0x5c000059) was registered with a RESIDUAL
 * USERD put=101 left by the dead session. Its fresh session wrote no put
 * (it was stuck at ctx-init, polling MC_SERVICE_INTERRUPTS once a second),
 * so the m181 fresh-put-drop recovery - which requires put < put_prev -
 * never fired, and the host-side completion-counter publish stayed
 * withheld (gr_pub_armed false). Meanwhile the pin-batch rewind
 * (svc_handle_map_add, SVC_PIN_REWIND=8) kept yanking last_get from 101
 * back to 93 on every injection batch, so the entry loop re-walked slots
 * 93..100 forever: 8 stale entries per batch, all decoding to nothing
 * (rel=0, no capture) and consuming with zero delivery. The whole stall
 * window shows zero captures, zero GR requests and therefore zero
 * GR-STALL lines - the launch never reached the bounded submit path
 * because the session epoch itself was wedged.
 *
 * Two signatures are detected, both keyed to NO FORWARD PROGRESS for
 * SVC_GR_STALE_WEDGE_MS (the (last_get, put) pair unchanged across the
 * window):
 *
 *  1. stale-epoch: a GR channel that still carries a residual put
 *     (put > 1 at this pass, publish withheld) and whose ring the host
 *     believes is fully consumed (last_get == put) - the fresh session
 *     never proved its switch with a put drop. The host applies the
 *     m181 recovery on a TIMEOUT instead: arm the counter publish and
 *     void the withheld publish state (no last_get rewind - a timeout is
 *     not proof the ring is the dead session's; the proven m181 rewind
 *     stays reserved for its put-drop signature). This is the recovery
 *     the killed-client rerun needs.
 *
 *  2. stale-replay: last_get pinned behind put while put == get (the
 *     producer has nothing pending) AND the loop consumed entries during
 *     the window (submissions moved) - i.e. the rewind is re-opening an
 *     already-consumed window faster than the loop closes it. The window
 *     is dropped (last_get = put) and the pin-batch rewind is put on a
 *     cooldown (wd_rewind_off_until) so the futile retry cannot pin the
 *     pump; the rewind budget returns later and a translation that lands
 *     can still retry (bounded duty cycle).
 *
 * Nothing here can fire on a green channel: a fresh channel has put <= 1
 * (signature 1) or consumes its first entries within milliseconds
 * (submissions > 0); signature 2 additionally requires BOTH a stalled
 * (last_get, put) pair for 3 s with no pending producer work AND consumed
 * entries during that window, which only the rewind re-opening of a
 * consumed window produces.
 */
#define SVC_GR_STALE_WEDGE_MS	3000u
static void svc_gr_stale_wedge_check(struct nv_vgpu_device *vgpu,
				     struct svc_channel *ch, u32 put, u32 get)
{
	bool residual, replay;
	const char *reason = "";
	unsigned long waited;

	if (ch->engine_type || !ch->gpfifo_entries)
		return;
	/* New work (put advanced) clears the replay cooldown immediately. */
	if (ch->wd_rewind_off_until && ch->wd_put != put)
		ch->wd_rewind_off_until = 0;
	if (ch->wd_since &&
	    (ch->wd_put != put || ch->wd_last_get != ch->last_get))
		ch->wd_since = 0;	/* progress (or a new position): re-arm */
	residual = (!ch->gr_pub_armed && put > 1 && ch->last_get == put);
	replay = (ch->last_get != put && put == get &&
		  ch->wd_since && ch->submissions != ch->wd_sub);
	if (!residual && !replay) {
		ch->wd_since = 0;
		ch->wd_put = put;
		ch->wd_last_get = ch->last_get;
		return;
	}
	if (!ch->wd_since) {
		ch->wd_since = jiffies;
		ch->wd_put = put;
		ch->wd_last_get = ch->last_get;
		ch->wd_sub = ch->submissions;
		return;
	}
	if (time_before(jiffies, ch->wd_since +
			msecs_to_jiffies(SVC_GR_STALE_WEDGE_MS)))
		return;
	waited = jiffies_to_msecs(jiffies - ch->wd_since);
	if (residual) {
		/*
		 * m181 recovery on timeout: the fresh session never dropped
		 * the residual put, so prove the epoch switch here. Arm the
		 * publish (the withheld completion counter was the plausible
		 * ctx-init wait - r225's client polled service-interrupts 1/s
		 * with no host edge) and void any publish state the stale
		 * pass advanced, exactly like m181; the guest word itself is
		 * only zeroed when the host authored it. No last_get rewind:
		 * a timeout is not proof that the ring is the dead session's
		 * (re-walking it could re-capture a stale launch), so the
		 * proven m181 rewind stays reserved for its put-drop
		 * signature; the client's own first put write will trigger it.
		 */
		ch->gr_pub_armed = true;
		if (ch->counter_last) {
			u64 upa = ch->release_pa ? ch->release_pa :
						   ch->counter_pa;
			u32 zero = 0;

			/*
			 * r311: zero only a word authored by a DEAD
			 * generation. Zeroing a word this live session
			 * authored makes the client's UVM observe a
			 * downward jump (its tracker then never completes)
			 * while the publish re-advances it - the r311
			 * vector_add wedge (pub-adv/zero cycles, client
			 * polling cur=0 forever).
			 */
			if (ch->counter_gen == svc_sess_gen) {
				if (gsp_sema_dbg && svc.pend_dbg_log < 1024) {
					svc.pend_dbg_log++;
					pr_info("sema-diag: stale-recover-zero-skip h=0x%x upa=0x%llx last=%u (authored by live gen)\n",
						ch->h_object, upa,
						ch->counter_last);
				}
				ch->counter_last = 0;
			} else if (upa) {
				int zrc;

				/*
				 * r378: the zero is authored from a PA
				 * learned earlier (release_va -> release_pa);
				 * re-validate it before the 4-byte write
				 * lands so a freed/re-homed slot is never
				 * zeroed through the stale page.
				 */
				if (!gsp_sema_write_guard(ch->release_va,
							  upa,
							  SVC_APERTURE_SYS,
							  "stale-recover-zero"))
					zrc = -ESTALE;
				else
					zrc = svc_write_ap(vgpu, upa,
							   SVC_APERTURE_SYS,
							   &zero, sizeof(zero));
				if (gsp_sema_dbg && svc.pend_dbg_log < 1024) {
					svc.pend_dbg_log++;
					pr_info("sema-diag: stale-recover-zero h=0x%x upa=0x%llx last=%u zrc=%d\n",
						ch->h_object, upa,
						ch->counter_last, zrc);
				}
			}
			ch->counter_last = 0;
		}
		reason = "stale-epoch";
	} else {
		/* Drop the rewind-reopened consumed window; cool the rewind. */
		ch->last_get = put;
		ch->wd_rewind_off_until = jiffies +
			msecs_to_jiffies(8u * SVC_GR_STALE_WEDGE_MS);
		reason = "stale-replay";
	}
	ch->wd_since = 0;
	ch->wd_put = put;
	ch->wd_last_get = ch->last_get;
	svc.gr_stale_wedge++;
	pr_warn_ratelimited("vgsp-gr: GR-STALL-stale-wedge h=0x%x va=0x%llx last=%u put=%u get=%u sub=%llu waited_ms=%u action=recover reason=%s\n",
			    ch->h_object, ch->gpfifo_va, (u32)ch->last_get,
			    put, get, ch->submissions, waited, reason);
}

static void svc_pump_channels(struct nv_vgpu_device *vgpu)
{
	/* Only ever called from the service thread. */
	static struct svc_channel local[SVC_MAX_CHANNELS];
	/*
	 * Fixed GR counter pool total (see SVC_GR_COUNTER_TOTAL). The live
	 * count grows as the client registers channels, so it must not be
	 * used to derive counter slots: an early pass with a partial count
	 * poisons every later rank's slot.
	 */
	unsigned long flags;
	int i, k, n = 0, n_gr = 0;
	bool stalled = false;

	spin_lock_irqsave(&svc.chan_lock, flags);
	/*
	 * r507o stream-order: walk the CE channels BEFORE the GR channels.
	 * The client's stream order places its H2D copies before the kernel
	 * that consumes them, but the channels register in handle order (the
	 * RM's GR channel early, the copy-ce channels later), and a pass that
	 * decoded the launch before the CE channel's entries ran let the
	 * forward workqueue execute the launch's copy-in against pre-copy
	 * data (r480-sep: copy-in 115 ms before its stream's H2D soft
	 * copies; r481 proved no host semaphore links the two, so the
	 * emulation must enforce stream order itself). The CE copies execute
	 * on this same service thread, so consuming the CE entries first
	 * fixes the inversion directly - no cross-channel hold, no latency
	 * tax. Stable partition; relative order within each class preserved.
	 */
	for (i = 0; i < SVC_MAX_CHANNELS; i++) {
		if (svc.chan[i].valid && svc.chan[i].vgpu == vgpu &&
		    svc.chan[i].engine_type)
			local[n++] = svc.chan[i];
	}
	/*
	 * r605 stream-order, the eng==0 half of the r507o fix. The same
	 * argument that made CE channels walk before GR ones applies WITHIN
	 * the GR class: the driver's relocation/H2D copies ride a
	 * later-registered compute-class channel (h=0x5c000059 family,
	 * eng=0 - the r595 finding), while the launch channel registers
	 * early (0x5c000019). The stable partition walked the launch first,
	 * so at a launch decision the copy channel's PUBLISHED backlog was
	 * unconsumed and invisible to every guard: the r590 watermark skips
	 * engine_type==0, and the r541/r568 gates only see DECODED copies.
	 * r604 capture (fresh boot, peek armed): at the vadd's second
	 * decision `peek-backlog h=0x5c000059 eng=0 put=95 last=94` - the
	 * b-copy entry was already in the ring with GP_PUT ahead of the
	 * pump, executed 8 ms after the decision and 320 ms before the
	 * launch's copy-in, and the run was green only because the
	 * partial-argument defer had stretched the window; pins landing one
	 * pass earlier would have forwarded against the pre-copy page
	 * (c = a + 0, the r568 red draw). Newest-registered first
	 * (descending h_object) walks the copy / push-library channels
	 * before the compute channels, so every launch decision sees the
	 * copy ring consumed to its live write pointer (GP_PUT): the
	 * write-pointer drain, by ordering. No deferral, no cap
	 * interaction, no speculative execution - the pump still consumes
	 * each entry exactly once through its normal per-slot identity
	 * bookkeeping (slot_ops_ident/done/complete/hash), so nothing needs
	 * mirroring. A client whose compute channel registers last simply
	 * keeps the historical order (no worse).
	 */
	{
		u32 prev_h = 0xffffffffu;
		int picked;

		for (picked = 0; picked < SVC_MAX_CHANNELS; picked++) {
			int best = -1;
			u32 best_h = 0;

			for (i = 0; i < SVC_MAX_CHANNELS; i++) {
				struct svc_channel *c = &svc.chan[i];

				if (!c->valid || c->vgpu != vgpu ||
				    c->engine_type)
					continue;
				if (c->h_object >= prev_h)
					continue;
				if (best < 0 || c->h_object > best_h) {
					best = i;
					best_h = c->h_object;
				}
			}
			if (best < 0)
				break;
			local[n++] = svc.chan[best];
			prev_h = best_h;
		}
	}
	spin_unlock_irqrestore(&svc.chan_lock, flags);

	n_gr = SVC_GR_COUNTER_TOTAL;

	/*
	 * STALLFREE: complete a failed forwarded GR launch no hold owns (see
	 * svc_fwd_outcome_check). Runs before this pass's channel loop, so a
	 * finished request is always observed before any fill can reuse its
	 * slot.
	 */
	svc_fwd_outcome_check(vgpu);

	/*
	 * H1 last resort: one self-gated content-discovery pass for the GR
	 * ctx-init rings before this pass's channel loop. The pins it
	 * installs (ring VA + push VA pages, both validated from content and
	 * the USERD) are picked up by svc_gr_ring_autopin's existing pin
	 * branch and then by the pump, exactly like a watcher pin - the
	 * difference is that the content is guest truth and needs no
	 * userspace pipeline.
	 */
	svc_gr_content_discover(vgpu);

	/*
	 * P6b wave 1.5: a hold whose channel is absent from this pass's
	 * snapshot - or belongs to another device than the one being pumped -
	 * cannot be resolved through the entry loop. Once the work item has an
	 * outcome (or the timeout fires) resolve it through the same finish
	 * path, which applies the recorded releases against the hold's own
	 * device, then release the request slot for new requests.
	 */
	if (svc_fwd_hold.active &&
	    (svc_fwd_hold.vgpu != vgpu ||
	     svc_fwd_hold_channel_gone(local, n)))
		svc_fwd_hold_gone_finish(vgpu);

	/*
	 * ISSUE-0002 (r62): an op-hold slot whose channel is not in this
	 * pass's snapshot belongs to a vanished channel; its waiter is gone,
	 * so drop the set instead of resolving it later.
	 */
	svc_opdef_drop_gone(vgpu, local, n);

	/*
	 * r590: publish this pass's snapshot for the CE submission-watermark
	 * guard (svc_ce_stream_backlog). CE channels were copied first, so a
	 * GR launch's decision sees the pass-current consumed positions.
	 */
	svc_pass_local = local;
	svc_pass_local_n = (u32)n;

	for (i = 0; i < n; i++) {
		struct svc_channel *ch = &local[i];
		u64 ring_pa = 0;
		int ring_ap = SVC_APERTURE_SYS;
		int rrc;
		u32 put = 0, get = 0, guard = 0;
		u32 get_before;
		u32 put_prev_wit;
		u64 applied_before;
		bool held = false;

		/*
		 * Safety net: a GR channel's completion-counter slot must be
		 * registered - and any release decoded before the slot was
		 * known flushed - even when this pass cannot read the ring or
		 * USERD and one of the early-outs below skips the publish at
		 * the end of the pass. Without it a release recorded while
		 * push decode stayed broken never lands and the client's
		 * userspace tracker polls forever. Idempotent and cheap: once
		 * the slot is registered only the pending-payload check
		 * remains.
		 */
		if (!ch->engine_type) {
			u32 pput = 0;

			svc_counter_autoreg(vgpu, ch, n_gr);
			svc_counter_flush_pending(vgpu, ch);
			/*
			 * FORENSICS-grv5 E1 (pub-mirror) was removed: SA-GATE
			 * (FORENSICS-grv7-gate) proved the forced write into
			 * the guest's counter word broke the guest's own
			 * state machine before ctx-init - mirror builds
			 * produced zero GR ring entries on every boot while
			 * non-mirror builds pushed (grv5 165; green 392/400).
			 * Never write a guest-visible word the guest did not
			 * ask for; read-only diagnostics (pub-info, gr-get-back)
			 * stay dbg-gated.
			 */
			/*
			 * H3 (FORENSICS-v2): the end-of-pass publish below is
			 * unreachable on the passes that early-`continue`
			 * before it (USERD not resolvable, GP_PUT unreadable)
			 * even though the counter slot is registered and the
			 * client's tracker waits on it - v2 had pub_calls=0
			 * with 20/20 slots registered and the GR ctx-init
			 * releases unread. Publish here, next to the safety
			 * net, from the registered USERD when it is readable.
			 * The value is a real GPFIFO put read from the
			 * channel's own control block, never a guess, and the
			 * target is the proof-gated slot registration
			 * (injected pin, or the read-back-validated derive of
			 * svc_counter_autoreg). Skip while a relay hold owns
			 * the channel, exactly like the end-of-pass call.
			 */
			if ((ch->release_pa || ch->counter_pa) &&
			    ch->userd_pa &&
			    !(svc_fwd_hold.active &&
			      svc_fwd_hold.vgpu == vgpu &&
			      svc_fwd_hold.ch_handle == ch->h_object) &&
			    !svc_read_ap(vgpu,
					 ch->userd_pa + SVC_USERD_GP_PUT,
					 ch->userd_as, &pput, sizeof(pput)))
				svc_counter_publish(vgpu, ch, pput);
		}

		/*
		 * P6c: while a relay hold owns this channel, the hold's
		 * verified success edge is the single completion post; skip
		 * the per-pass notifier so it cannot fire before the guest
		 * release is authored.
		 */
		if (!svc_fwd_relay_hold_active(vgpu, ch))
			svc_notify_complete(vgpu, ch);

		/*
		 * P6b wave 1.5: enforce the hold cap on EVERY pass for the held
		 * channel, before the no-GPFIFO / USERD / GP_PUT early
		 * `continue`s below can skip the entry loop. The check is a
		 * no-op unless this channel owns an expired hold.
		 */
		if (svc_fwd_hold.active && svc_fwd_hold.vgpu == vgpu)
			svc_fwd_hold_expire_check(vgpu, ch);

		if (!ch->gpfifo_va || !ch->gpfifo_entries)
			continue;

		svc_ring_autopin(vgpu, ch);

		rrc = svc_lookup(vgpu, ch->gpfifo_va, &ring_pa, &ring_ap);

		if (!rrc)
			svc_pb_pair(vgpu, ch);

		/*
		 * ISSUE-0002 (r47 diag): run the deferred CE USERD sweep for a
		 * channel whose layout probe never accepted. The second sweep
		 * is armed here, 27 s after the first, so it lands after the
		 * client's follow-up pushes.
		 */
		if (ch->engine_type && ch->ce_index < 32 && !ch->userd_ok &&
		    svc_userd_sweep_at[ch->ce_index] &&
		    time_after_eq(jiffies,
				  (unsigned long)svc_userd_sweep_at[ch->ce_index])) {
			svc_userd_sweep_at[ch->ce_index] = 0;
			svc_userd_sweep(vgpu, ch, rrc ? 0 : ring_pa,
					rrc ? -1 : ring_ap, rrc);
			svc_userd_sweep_n[ch->ce_index]++;
			if (svc_userd_sweep_n[ch->ce_index] < 2)
				svc_userd_sweep_at[ch->ce_index] =
					jiffies + 27 * HZ;
		}

		if (!ch->userd_ok) {
			if (svc_chan_userd(vgpu, ch, rrc ? 0 : ring_pa,
					   rrc ? -1 : ring_ap, &put, &get,
					   rrc)) {
				/*
				 * The channel's work cannot be run (USERD not
				 * found): its pushes stay pending, so the release
				 * it carries will never be applied by the pump.
				 * Treat as stalled so the content sweep looks for
				 * the releases in RAM.
				 */
				stalled = true;
				continue;
			}
		} else {
			if (svc_read_ap(vgpu, ch->userd_pa + SVC_USERD_GP_PUT,
					ch->userd_as, &put, sizeof(put)))
				continue;
			(void)svc_read_ap(vgpu,
					  ch->userd_pa + SVC_USERD_GP_GET,
					  ch->userd_as, &get, sizeof(get));
		}

		/*
		 * ISSUE-0002 diag: put snapshots for CE channels, bounded per
		 * session. The throttle is indexed by rank (the channel struct
		 * iterated here is a local copy, so a per-channel stamp never
		 * persisted and the first channel's burst spent the whole
		 * budget - r54 had no rank2 line at all). Cap raised to 160 so
		 * a third-session rank2 keeps logging through its stall.
		 */
		if (gsp_sema_dbg && ch->engine_type && ch->ce_index < 32 &&
		    svc_chan_put_log < 160 &&
		    time_after(jiffies, svc_put_log_at[ch->ce_index])) {
			svc_put_log_at[ch->ce_index] = jiffies + HZ;
			svc_chan_put_log++;
			pr_info("sema-put: h=0x%x rank=%u uok=%d upa=0x%llx uas=%u put=%u get=%u last=%u prev=%u fresh=%d\n",
				ch->h_object, ch->ce_index, ch->userd_ok,
				ch->userd_pa, ch->userd_as, put, get,
				(u32)ch->last_get, ch->put_prev,
				ch->userd_wait_fresh ? 1 : 0);
		}

		/*
		 * P6c C3: a latched fault notifier is released when the guest
		 * submits more work (GPFIFO put advanced past the value at
		 * delivery), alongside the guest-ack read in
		 * svc_notify_complete().
		 */
		if (ch->notifier_err && put != ch->notifier_err_put)
			ch->notifier_err = false;

		if (!ch->logged) {
			pr_info("sema-chan: h=0x%x eng=%u cid=%u gpfifo=0x%llx ent=%u userd=0x%llx as=%u put=%u get=%u ring rc=%d pa=0x%llx ap=%d\n",
				ch->h_object, ch->engine_type, ch->cid,
				ch->gpfifo_va,
				ch->gpfifo_entries, ch->userd_pa, ch->userd_as,
				put, get, rrc, ring_pa, ring_ap);
			ch->logged = true;
		}

		/*
		 * mm2: a GR channel whose USERD already reads PUT <= 1 cannot
		 * hold a stale consumed prefix, so its publishes (the catch-up
		 * for releases missing from consumed entries) are safe to
		 * enable immediately - this is the pristine first-boot ring.
		 * Channels discovered with a residual put stay unarmed until
		 * the fresh-put-drop rewind proves the session switch, so the
		 * residual put can never reach the fresh client's completion
		 * word (see gr_pub_armed and svc_counter_publish).
		 */
		if (!ch->engine_type && !ch->gr_pub_armed && put <= 1 &&
		    !ch->userd_wait_fresh)
			ch->gr_pub_armed = true;

		/* Initialize expected semaphore payload from the pool (if mapped). */
		svc_init_expected_payload(vgpu, ch);

		if (put >= ch->gpfifo_entries)
			put %= ch->gpfifo_entries;

		/*
		 * A wrapped put means every slot may hold a new entry: clear
		 * the per-epoch consumed marks so recycled slots are
		 * processed (a rewind replay of the previous epoch must not
		 * suppress them).
		 */
		if (put < ch->put_prev) {
			/*
			 * ISSUE-0002 (r48): the layout USERD was accepted with
			 * residual entries (PUT >= 2, userd_wait_fresh); the
			 * guest's fresh counter reset now dropped PUT below
			 * put_prev. Resync last_get to slot 0 so the live
			 * first push is processed instead of skipped (the
			 * guest's push sequence restarts at slot 0). A later
			 * wrap on an established channel is unaffected: the
			 * flag is cleared by this first resync.
			 */
			if (ch->userd_wait_fresh) {
				ch->last_get = 0;
				ch->userd_wait_fresh = false;
			} else if (ch->engine_type && ch->gpfifo_entries &&
				   ch->last_get > put &&
				   ch->submissions < ch->gpfifo_entries / 2) {
				/*
				 * ISSUE-0002 (r73): a SECOND (or later) drop
				 * while the channel is still fresh. The
				 * discovery-time put was residual (the previous
				 * session's counter, e.g. 67) and the pump had
				 * already consumed the live entries 0..k; the
				 * guest's counter then settled at a value below
				 * the pump's read position (r73 rank2: put=1
				 * with last_get=2 after the r48 resync). The
				 * loop condition last_get != put then marches
				 * forward through ~1023 slots the producer has
				 * not written in this epoch, holding each
				 * unreadable stale entry for the full CE grace
				 * (one fake release per 8 s) - the client
				 * appears wedged. Never stay ahead of the
				 * producer: rewind to its position. A genuine
				 * ring wrap cannot be fresh (it needs a full
				 * ring of submissions), so this cannot skip a
				 * live entry.
				 */
				pr_info_ratelimited("sema-chan: fresh put drop h=0x%x rank=%u put=%u last=%u -> rewind\n",
					ch->h_object, ch->ce_index, put,
					(u32)ch->last_get);
				ch->last_get = put;
			} else if (!ch->engine_type && ch->gpfifo_entries &&
				   ch->last_get > put &&
				   ch->submissions < ch->gpfifo_entries / 2) {
				/*
				 * m181 (r203 GR ctx-init stall): a GR channel's
				 * ring/USERD live in fixed VRAM slots
				 * (fb 0x140000 + rank*0x3000) that keep the
				 * PREVIOUS session's final state across the
				 * session flush (m176 reset learned counter
				 * state but not the ring-consumption
				 * bookkeeping). A new session's first pump
				 * pass therefore sees the residual put (e.g.
				 * 107 = the last session's final GP_PUT) and
				 * consumes the stale ring up to it, advancing
				 * last_get before the client has written its
				 * own entries. The client's fresh put then
				 * drops below put_prev, and without this
				 * rewind last_get stays ahead of the producer:
				 * the live ctx-init entries are never decoded,
				 * their REPORT_SEM releases are never applied
				 * (the completion word freezes at the first
				 * stale-decoded payload), and the client's
				 * ctx-init wait polls forever - r203 rank 0
				 * hung exactly so in multikernel / streams2 /
				 * victory_mail / smiley whenever the prior
				 * session had reached a high put (the sessions
				 * after a hung one, whose final put is 1,
				 * proceeded - a perfect alternation). Rewind
				 * to slot 0 like the r48 resync: a fresh
				 * session restarts its push sequence at slot
				 * 0, and re-decoding slot 0 is idempotent
				 * (the stale pass could only have authored the
				 * same payload, and the forward-only apply
				 * drops a duplicate). A genuine wrap cannot be
				 * this fresh (submissions guard), mirroring
				 * the r73 CE rewind.
				 */
				pr_info_ratelimited("sema-chan: fresh put drop (GR) h=0x%x rank=%u put=%u last=%u -> rewind to 0\n",
					ch->h_object, ch->gr_index, put,
					(u32)ch->last_get);
				ch->last_get = 0;
				/*
				 * mm2: the session switch is now proven - arm
				 * the publish for the live entries that follow,
				 * and void any publish state the stale pass
				 * advanced. Everything consumed to reach
				 * last_get was the dead session's ring; a
				 * publish issued on it wrote the residual put
				 * into the very word the fresh client waits on
				 * (its tracking semaphore; pub target is
				 * release_pa since 8c634144) and the
				 * forward-only apply then skips the real
				 * release payloads that follow. Re-arm the
				 * word to 0 and reset the catch-up bookkeeping
				 * so the re-decoded live releases re-advance
				 * it from the client's own sequence (1, 2,
				 * ...). Idempotent when no stale publish
				 * happened (counter_last == 0).
				 */
				ch->gr_pub_armed = true;
				if (ch->counter_last) {
					u64 upa = ch->release_pa ?
						ch->release_pa : ch->counter_pa;
					u32 zero = 0;

					if (upa)
						(void)svc_write_ap(vgpu, upa,
							SVC_APERTURE_SYS,
							&zero, sizeof(zero));
					ch->counter_last = 0;
				}
			}
			bitmap_zero(ch->slot_done_epoch, SVC_GPFIFO_MAX_BITS);
			memset(ch->slot_pend_tries, 0,
			       sizeof(ch->slot_pend_tries));
			/* GRFIX FIX1b: a recycled slot in the next put epoch
			 * gets a fresh absolute-bound record; without this a
			 * wrapped slot would inherit a stale expired launch
			 * record. */
			ch->gr_hold_dead_va = 0;
			ch->gr_hold_exp_logged = false;
			/* r361: same for the opdef absolute bound. */
			ch->opdef_hold_dead_va = 0;
			ch->opdef_hold_exp_logged = false;
		}
		put_prev_wit = ch->put_prev;
		ch->put_prev = put;

		/*
		 * STALLFREE r225: stale-epoch / stale-replay wedge watchdog.
		 * Runs before the entry loop so a wedged session epoch is
		 * recovered (and logged) instead of spinning: see
		 * svc_gr_stale_wedge_check.
		 */
		svc_gr_stale_wedge_check(vgpu, ch, put, get);

		/*
		 * m136 (SA-STALL M2): liveness watchdog for a held CE entry.
		 * When this channel's entry loop is not re-entered (early
		 * continue paths above, or no fresh pushes), a deferred entry
		 * past the grace window holds the client's tracking-semaphore
		 * release forever - the guest cudaMalloc stall class. Bound
		 * every wait here, mirroring the in-loop expiry at :11283:
		 * verify the exact slot, re-seed and author the fake release
		 * when it still lags, mark the slot consumed and move on.
		 */
		if (ch->engine_type && ch->defer_since && ch->entry_want &&
		    time_after_eq(jiffies, ch->defer_since +
				  msecs_to_jiffies(gsp_sema_ce_grace_ms))) {
			if (!svc_entry_want_reached(vgpu, ch)) {
				pr_info_ratelimited("sema-chan: watchdog re-seed h=0x%x rank=%u want=%u expected=%u (slot lags)\n",
					ch->h_object, ch->ce_index,
					ch->entry_want,
					ch->expected_sem_payload);
				ch->expected_sem_payload = ch->entry_want;
				if (!svc_fake_release(vgpu, ch))
					svc.gpfifo_starved++;
			}
			ch->rescue_fail = 0;
			ch->defer_since = 0;
			ch->unread_va = 0;
			ch->unread_until = 0;
			svc_replay_note(ch, (u32)ch->last_get, put);
			ch->last_get = (ch->last_get + 1) %
				ch->gpfifo_entries;
			svc.gpfifo_skipped++;
		}

		get_before = ch->last_get;
		applied_before = svc.releases_applied;

		/*
		 * C4 (GAP-1 H1): the GR walk witness - does put advance, and
		 * does last_get reach it? Budget 512/session; fires on a put
		 * change or while last_get is in the stalled 80..100 band.
		 */
		if (gsp_sema_dbg && svc.walk_dbg < 512 &&
		    (put != put_prev_wit ||
		     ((u32)ch->last_get >= 80 && (u32)ch->last_get <= 100))) {
			svc.walk_dbg++;
			pr_info("sema-diag: walk h=0x%x put=%u get=%u last=%u prev=%u\n",
				ch->h_object, put, get, (u32)ch->last_get,
				put_prev_wit);
		}

		while (ch->last_get != put && guard++ < ch->gpfifo_entries) {
			u8 entry[SVC_GPFIFO_ENTRY_SIZE];
			u64 va, idx = ch->last_get;
			u32 len, e0, e1, g;
			u64 entry_ident = 0;
			u64 entry_done = 0;
			bool entry_replay = false;

			/*
			 * P6b wave 1.5: the held entry is resolved before
			 * anything else touches it - it was never consumed
			 * (last_get still points at it). Applied when the
			 * hardware copy completed, its window expired or the
			 * forwarding was aborted; otherwise left in place.
			 * svc_fwd_hold_poll mirrors the normal consume tail.
			 */
			if (svc_fwd_hold.active &&
			    svc_fwd_hold.vgpu == vgpu &&
			    ch->h_object == svc_fwd_hold.ch_handle) {
				if (!svc_fwd_hold_poll(vgpu, ch, put))
					break;
				/* Consumed: process the next entry. */
				continue;
			}

			/*
			 * ISSUE-0002 (r62): a slot recorded for a different
			 * entry of this channel belongs to an entry the ring
			 * already moved past: deliver its releases late
			 * (forward-only, so it cannot double-apply) and drop
			 * it before this entry is examined.
			 */
			svc_opdef_drop_stale(vgpu, ch, (u32)idx, put);

			/*
			 * A pin-batch rewind replays recently consumed
			 * entries. Re-processing one (rescue, grace) costs
			 * seconds and delivers nothing, and a slot consumed
			 * without running its work (the grace fake) must
			 * never execute that work later: by the time the
			 * rewind re-reads it the client has been told the
			 * release completed and may have refilled the
			 * staging buffer, so a late copy writes the next
			 * chunk's data over a finished one (observed:
			 * deterministic vadd input shift). The epoch mark is
			 * the authority - it is set on every consume path
			 * and cleared only when put wraps - so a consumed
			 * slot is skipped regardless of the channel's
			 * deferral state. defer_since must not re-open it.
			 */
			if (ch->engine_type && svc_replay_seen(ch, idx, put)) {
				ch->last_get = (idx + 1) %
					ch->gpfifo_entries;
				svc.gpfifo_skipped++;
				continue;
			}

			/*
			 * Remember the payload this entry should deliver the
			 * first time it is examined. If the pool advances past
			 * it later, the release was already delivered (the
			 * content sweep applies releases from RAM pages before
			 * the pump reads their entries) and the entry must be
			 * consumed instead of waiting out the grace window -
			 * otherwise every push costs one full grace period.
			 */
			if (!ch->defer_since)
				ch->entry_want = ch->expected_sem_payload;

			u32 rel_n_iter = svc_rel_count;

			(void)rel_n_iter;
			if (rrc) {
				stalled = true;	/* ring unreadable: sweep RAM */
				break;
			}

			if (svc_read_va(vgpu,
					ch->gpfifo_va +
					idx * SVC_GPFIFO_ENTRY_SIZE,
					entry, sizeof(entry))) {
				svc.gpfifo_nomap++;
				break;
			}
			memcpy(&e0, entry, 4);
			memcpy(&e1, entry + 4, 4);
			/* GP_ENTRY0.GET[31:2] | GP_ENTRY1.GET_HI[7:0] */
			va = ((u64)(e1 & 0xff) << 32) |
			     (u64)(e0 & 0xfffffffc);
			/* GP_ENTRY1.LENGTH[30:10], in dwords */
			len = ((e1 >> 10) & 0x1fffff) << 2;

			/*
			 * Entry identity for once-only op execution: a pin
			 * rewind replays consumed entries, and a CE copy read
			 * from a client staging buffer that has since been
			 * refilled must not run again (it would copy the next
			 * chunk's data over the finished one). Releases still
			 * re-apply below; only the ops are gated.
			 */
			{
				u64 ident = (u64)e0 | ((u64)e1 << 32);
				/*
				 * r505b: the per-slot op bookkeeping arrays are
				 * SVC_GPFIFO_MAX_BITS (1024) entries; the X/GL
				 * channel's ring is 8192 slots. Bound every slot
				 * index here or a large ring writes out of
				 * bounds.
				 */
				bool same = ident && idx < SVC_GPFIFO_MAX_BITS &&
					ch->slot_ops_ident[idx] == ident;

				entry_ident = (idx < SVC_GPFIFO_MAX_BITS) ? ident : 0;
				/*
				 * A complete prior pass suppresses every op.
				 * A partial pass (an operand's targeted scan
				 * was still running when the entry was held)
				 * leaves the per-op done bitmap to decide:
				 * work that already ran must not run again,
				 * the pending op must get its retry.
				 *
				 * r354: the content witness decides (the hash
				 * override sits below, after the push bytes
				 * are read): entry words alone cannot tell a
				 * true rewind replay (identical bytes - must
				 * not run twice) from a REWRITTEN push that
				 * reuses the same push-buffer VA and length
				 * with new methods (the driver's repeated
				 * page-table/fill pushes at the same ring
				 * slots - suppressing those left the guest's
				 * GPU page tables stale, the GMMU walk
				 * missing operand pages, and the first CUDA
				 * client of every fresh boot failing with
				 * dropped operands).
				 */
				entry_replay = same &&
					ch->slot_ops_complete[idx];
				if (same)
					entry_done = ch->slot_ops_done[idx];
			}

			if (gsp_sema_dbg && svc.gpfifo_entry_log < 512) {
				pr_info("sema-chan: entry[%llu] h=0x%x eng=%u raw=%08x%08x va=0x%llx len=%u\n",
					idx, ch->h_object, ch->engine_type,
					e1, e0, va, len);
				svc.gpfifo_entry_log++;
			}

			/*
			 * Cheap wait for an entry already inside its
			 * expensive-wait window: read + rescue + hold were
			 * already paid for this VA, and a pin-batch rewind
			 * replays entries every few milliseconds while new
			 * mappings stream in. Repaying the work per replay
			 * is a livelock (observed: 223 replays of one
			 * 12.8 KB entry in 9 s, starving the other
			 * channels and flooding the log). Wait cheaply
			 * until a fresh injected/validated translation
			 * exists for the page, the put advances (a new
			 * push at the same VA), or the window expires.
			 */
			if (ch->engine_type && ch->unread_va == va &&
			    ch->unread_idx == idx &&
			    time_before(jiffies, ch->unread_until)) {
				u64 tpa = 0, vpa = 0;
				int tap = 0, vap = 0;
				bool have_ipin;
				bool have_val;
				bool fresh;

				/*
				 * Both lookups return 0 on success. Treat a
				 * validated pin, or an injected pin that
				 * differs from the one the window opened
				 * with, as fresh evidence and fall through
				 * to the normal read/rescue path; otherwise
				 * wait cheaply. The same (possibly wrong)
				 * injection re-appearing must not re-run
				 * the rescue on every pin-batch rewind.
				 */
				have_ipin = svc_ipin_lookup(va, &tpa, &tap) == 0;
				have_val = svc_pin_lookup_valid(va, &vpa, &vap) == 0;
				fresh = have_val ||
					(have_ipin && tpa != ch->unread_ipin_pa);
				if (!fresh) {
					svc.gpfifo_held++;
					svc.gpfifo_nomap++;
					break;
				}
			}

			if (va && len && len <= SVC_PUSH_MAX) {
				u8 *pb = kmalloc(len, GFP_KERNEL);

				if (pb) {
					int rescue_rc;
					bool unreadable =
						svc_read_va_push(vgpu, ch, va,
								 pb, len) != 0;
					bool injected = false;
					bool allow_ops = (ch->engine_type != 0);

					/*
					 * A resolved buffer that does not start
					 * like a push is a false VA->PA pairing
					 * (content-scanned map; observed firmware
					 * and kernel data pages). Handle it like
					 * an unreadable push so the content rescue
					 * can find the real page. An injected pin
					 * is treated as verified truth by default,
					 * but content is the arbiter: a pin whose
					 * page does not parse is re-read from the
					 * remaining candidates (validated pin /
					 * window / trusted) and only a plausible
					 * read replaces it; if that also fails the
					 * old release-only decode of the injected
					 * page stands, so the client's tracking-
					 * semaphore releases still apply.
					 */
					if (!unreadable) {
						u64 ipa;
						int iap;

						injected = (svc_ipin_lookup(va, &ipa,
									    &iap) == 0);
						/*
						 * r496e: an all-zero push on a
						 * content-scanned-ring channel is the
						 * driver's NOP sanity push (one zero
						 * dword - NVA06F_DMA_NOP), not a bad
						 * translation: accept it and let the
						 * decode find no ops.
						 */
						bool zero_nop = ch->gr_ram_ring &&
							len >= 4 &&
							!memchr_inv(pb, 0, len);

						if (!svc_method_stream_plausible(pb, len) &&
						    !zero_nop) {
							svc.false_trans++;
							if (injected) {
								u8 *fb = kmalloc(len,
										 GFP_KERNEL);

								if (fb) {
									if (!svc_read_va_push_ex(vgpu, ch, va,
												 fb, len, true) &&
									    svc_method_stream_plausible(fb, len)) {
										memcpy(pb, fb, len);
										injected = false;
										svc.pushpg_fallback++;
										if (gsp_sema_dbg &&
										    svc_pushpg_fb_log < 16) {
											u64 wpa = 0;
											bool win = !svc_pb_win_lookup(ch,
												va & ~(u64)(SEMA_PAGE_SIZE - 1), &wpa);

											svc_pushpg_fb_log++;
											pr_info("sema-pushpg: h=0x%x va=0x%llx fallback pin=0 win=%d\n",
												ch->h_object, va,
												win ? 1 : 0);
										}
									}
									kfree(fb);
								}
							} else {
								unreadable = true;
							}
							/*
							 * Still implausible (or
							 * unreadable): the primary
							 * translation may be the
							 * loser of a conflicting
							 * injection. Try the
							 * displaced pair before
							 * the rescue/hold paths.
							 */
							if (unreadable ||
							    !svc_method_stream_plausible(pb, len)) {
								u8 *db = kmalloc(len,
										 GFP_KERNEL);

								if (db &&
								    svc_push_read_displaced(vgpu,
											    ch->h_object, va,
											    db, len)) {
									memcpy(pb, db, len);
									injected = false;
									unreadable = false;
								}
								kfree(db);
							}
						}
					}

					/*
					 * The entry's page was unreadable through
					 * every primary source; try the displaced
					 * injected pair once more before the
					 * content rescue (it may be the page the
					 * client actually wrote).
					 */
					if (unreadable) {
						u8 *db = kmalloc(len, GFP_KERNEL);

						if (db &&
						    svc_push_read_displaced(vgpu,
									    ch->h_object, va,
									    db, len)) {
							memcpy(pb, db, len);
							injected = false;
							unreadable = false;
						}
						kfree(db);
					}

					/*
					 * Content rescue before any fake-release
					 * fallback (CE channels): the push bytes
					 * are in guest RAM even when the VA->PA
					 * translation is missing. A candidate is
					 * accepted only when the whole entry
					 * parses as a method stream and carries
					 * this channel's exact next release (slot
					 * + payload); the page is then pinned and
					 * the push read and executed like a
					 * trusted push. Without this the pump
					 * acknowledged the release while the
					 * copy that stages the data had never
					 * run - the guest read unstaged memory
					 * (observed: cuMemcpyDtoH returning
					 * zeros, noclaim8). The probe is
					 * synchronous and bounded (hot set ->
					 * near scan -> rate-limited fallback);
					 * on failure the entry follows the old
					 * fake/hold path unchanged, so it can
					 * never livelock the channel.
					 */
					if (unreadable && ch->engine_type &&
					    ch->expected_sem_payload) {
						if (!svc_rescue_push_page(vgpu, ch,
									  va, len) &&
						    !svc_read_va_push(vgpu, ch, va,
								      pb, len) &&
						    svc_method_stream_plausible(pb,
										len)) {
							ch->rescue_last = 0;
							ch->push_hold_until = 0;
							svc.gpfifo_rescued++;
							unreadable = false;
						}
					}

					if (!unreadable) {
						ch->push_hold_until = 0;
						/*
						 * The entry words repeated, but the
						 * push bytes may not have: a client
						 * that rewrites its push buffer in
						 * place produces a new push with the
						 * same (VA, length) words. Suppress
						 * ops only when the content matches
						 * the recorded pass; a changed page
						 * is a new entry and its ops must
						 * run (observed: a suppressed reread
						 * of a rewritten push left a staged
						 * chunk overwritten, shifting the
						 * vadd input by one chunk).
						 */
						if (entry_ident &&
						    (entry_replay || entry_done) &&
						    svc_push_hash(pb, len) !=
						    ch->slot_ops_hash[idx]) {
							entry_replay = false;
							entry_done = 0;
							svc.ops_reident++;
						}
						/*
						 * Fills/copies execute only for CE
						 * channels: the push was written for the
						 * copy engine, so its method space is
						 * CE's. Compute pushes (context binds,
						 * work submissions) carry releases we
						 * need but their other methods may
						 * alias CE encodings.
						 */
						{
							u32 rel_n_before = svc_rel_count;
							bool rel_seen;
							/*
							 * m156: this entry is inside a live
							 * GR hold window and its decode is a
							 * replay that would suppress the
							 * launch capture. Force exactly one
							 * fresh capture pass (ops stay
							 * suppressed: they already ran; only
							 * the candidate build is re-done) so
							 * the deferred launch is forwarded
							 * for real once the engine's
							 * in-flight work completes.
							 */
							bool rehold =
								!ch->engine_type &&
								ch->gr_rehold_idx ==
									(u32)idx;
							/*
							 * m160: the capture gate used to
							 * require a host-injected pin. A
							 * fresh ring entry whose push read
							 * succeeded and whose bytes parse
							 * as a plausible method stream is
							 * the client's actual work - the
							 * same evidence the untrusted ops
							 * gate already accepts - and a GR
							 * capture built from it is exactly
							 * what the m156 rehold forces for
							 * deferred launches. Without this,
							 * a channel whose pages the pin
							 * stream had not reached yet (the
							 * streams2 second-channel case:
							 * entry consumed, no capture, the
							 * client read zeros) never gets
							 * its launch forwarded at all.
							 * Replays stay suppressed: a
							 * consumed entry must not run its
							 * work twice.
							 */
							bool cap_trust = injected || rehold;

							/*
							 * r354: the content witness for
							 * the once-only op gate. Entry
							 * words alone cannot tell a true
							 * rewind replay (identical bytes)
							 * from a rewritten push that
							 * reuses the same push VA and
							 * length with new methods (the
							 * driver's repeated fill /
							 * page-table pushes at the same
							 * ring slots). Suppressing the
							 * rewritten push left the GPU
							 * page tables stale and the first
							 * client's operands unresolved.
							 * slot_ops_hash has been stored
							 * since r62 for this comparison.
							 */
							if (entry_replay &&
							    ch->slot_ops_hash[idx] !=
								    svc_push_hash(pb, len)) {
								entry_replay = false;
								if (svc_gr_retry_log < 64) {
									svc_gr_retry_log++;
									pr_info("vgsp-sema: rewritten push runs (idx=%llu va=0x%llx len=%u)\n",
										(unsigned long long)idx, va, len);
								}
							}
							if (rehold && !injected &&
							    svc_gr_retry_log < 64) {
								svc_gr_retry_log++;
								pr_info("vgsp-gr: GR rehold capture idx=%llu va=0x%llx\n",
									(unsigned long long)idx, va);
							}
							if (!cap_trust && !entry_replay &&
							    !ch->engine_type &&
							    gsp_phys_gr_forward_enabled() &&
							    !unreadable &&
							    svc_method_stream_plausible(pb,
											len))
								cap_trust = true;

							svc_entry_outcome("decode", ch,
									  idx, va, len);
							svc.op_tr_pending = 0;
							svc.op_owed = 0;
							/*
							 * r595: a GR-class channel
							 * (engine_type 0) carries the
							 * driver's own relocation /
							 * H2D copies as well as its
							 * launches, but ops were only
							 * allowed for CE channels (or
							 * an injected push page). The
							 * copies then never executed
							 * and their releases were
							 * applied by the hold path -
							 * exactly the r568 b-copy
							 * class. Admit a GR push's
							 * ops when its content is a
							 * plausible method stream
							 * (cap_trust is that same
							 * content arbiter, set just
							 * above), never on a replay
							 * or a rehold.
							 */
							svc_decode_stream(vgpu, pb,
									  len, 0,
									  (allow_ops || injected ||
									   cap_trust) &&
									  !entry_replay &&
									  !rehold,
									  ch,
									  idx,
									  va,
									  cap_trust,
									  entry_replay && !rehold,
									  (entry_replay && !rehold) ?
									  NULL :
									  &entry_done);
							if (rehold)
								ch->gr_rehold_idx = ~0u;
							/*
							 * Record what ran for this entry
							 * identity before any hold path can
							 * break out: a held entry is decoded
							 * again on retry, and the successful
							 * ops (CE copies of a staging buffer
							 * the client may have refilled) must
							 * not run twice. The complete flag
							 * tells the retry whether anything
							 * is still owed; when an operand's
							 * targeted scan is pending it is,
							 * and the done bitmap covers the
							 * rest.
							 */
							if (entry_ident) {
								ch->slot_ops_ident[idx] =
									entry_ident;
								ch->slot_ops_done[idx] =
									entry_done;
								/*
								 * r540: an owed
								 * denied op keeps
								 * the slot
								 * incomplete too -
								 * otherwise every
								 * later pass is a
								 * replay and the
								 * op can never run
								 * (see op_owed).
								 */
								ch->slot_ops_complete[idx] =
									(svc.op_tr_pending ||
									 svc.op_owed) ?
									0 : 1;
								ch->slot_ops_hash[idx] =
									svc_push_hash(pb,
										      len);
							}
							/*
							 * ISSUE-0002 (r62): an
							 * unresolved operand holds
							 * the entry AND withholds
							 * this pass's releases
							 * (recorded by
							 * svc_opdef_release above)
							 * until the retried decode
							 * completes every op or the
							 * bounded hold expires.
							 * Retrying the op while its
							 * release was already
							 * visible corrupted the next
							 * client (r59: the client
							 * advanced and the late
							 * memset overwrote refilled
							 * data), so the hold and the
							 * deferral move together.
							 */
							/*
							 * r558: the opdef hold is the one
							 * pump hold path without the
							 * absolute per-launch bound. r557
							 * STALL-DUMP evidence: the pump
							 * consumed NOTHING for 20+ s while
							 * held/opdef counters climbed
							 * (opdef=3880/16/64, held=155) -
							 * a held entry whose operand never
							 * resolves was re-held every pass
							 * and the whole pump froze on it.
							 * Consult the same absolute
							 * per-launch-VA bound the GR hold
							 * paths use (svc_gr_hold_bound_
							 * expired, one-shot r509): once it
							 * fires the entry flushes and is
							 * consumed instead of held again.
							 */
							if (svc.op_tr_pending &&
							    !svc_gr_hold_bound_expired(ch,
								    svc_gr_launch_va(ch)) &&
							    !svc_hold_bypass() &&
							    svc_opdef_hold(vgpu, ch,
									   (u32)idx,
									   va)) {
								svc.gpfifo_nomap++;
								if (gsp_sema_dbg && svc.pend_dbg_log < 1024) {
									svc.pend_dbg_log++;
									pr_info("sema-pend: hold h=0x%x idx=%u va=0x%llx\n",
										ch->h_object, (u32)idx, va);
								}
								/*
								 * P6b wave 1.5:
								 * releases recorded
								 * for this pass are
								 * applied inline: the
								 * entry is retried and
								 * is never held. P6b
								 * wave 2: if this pass
								 * withheld the software
								 * copy for a captured
								 * candidate, author it
								 * once first.
								 */
								if (svc_fwd_defer_armed &&
								    svc_fwd_rel_n > 0) {
									svc_fwd_soft_copy_inline(vgpu);
									svc_fwd_rel_apply_all(vgpu, ch,
											      svc_fwd_rel,
											      svc_fwd_rel_n);
								}
								kfree(pb);
								break;
							}
							if (svc.op_tr_pending) {
								/*
								 * Deadline hit: the
								 * operand never
								 * translated; deliver the
								 * withheld releases and
								 * consume the entry (the
								 * op stays skipped, the
								 * pre-r62 fallback).
								 */
								svc_opdef_flush(vgpu, ch,
										(u32)idx);
								/*
								 * r505b: mark the slot's
								 * ops complete. The op was
								 * permanently skipped, but
								 * the decode above stored
								 * complete=0 (op_tr_pending
								 * was set), so every pin-
								 * batch rewind replay of
								 * this slot re-decoded it,
								 * re-set op_tr_pending and
								 * re-held the entry in a
								 * livelock (multikernel on
								 * r505: opdef held=18359,
								 * expired=61, the client
								 * waiting forever while the
								 * pump looped on slot 1).
								 * Nothing is owed after the
								 * flush, so a replay must
								 * skip the ops.
								 */
								if ((u32)idx <
								    SVC_GPFIFO_MAX_BITS) {
									ch->slot_ops_complete[idx] =
										1;
									ch->slot_ops_done[idx] =
										entry_done;
								}
							}
							rel_seen = (svc_rel_count != rel_n_before);
							{
								bool fwd_guest_queued;

								/*
								 * P5 wave 1 / P6b:
								 * shadow this CE push
								 * on the ladder
								 * channel, or run it
								 * against guest memory
								 * when the decode
								 * captured a trusted
								 * sysmem copy and
								 * gsp_phys_guest_mem=1.
								 * The software copy has
								 * already run; the
								 * guest-visible release
								 * was applied inline
								 * unless wave 1.5
								 * recorded it for the
								 * held entry below.
								 */
								fwd_guest_queued =
									svc_fwd_request(vgpu, ch);
								if (fwd_guest_queued &&
								    !ch->engine_type)
									ch->gr_hold_idx = ~0u;
								/*
								 * m159: a busy refusal (forward
								 * in flight / release hold
								 * active) means this launch CAN
								 * still run - only later. The
								 * candidate survives the refusal
								 * (the busy paths do not consume
								 * it), so wait bounded for the
								 * slot to free - resolving the
								 * active hold through its own
								 * channel, since this pump thread
								 * is the hold resolver - then
								 * retry the request inline. This
								 * serializes multi-launch clients
								 * (streams2: kernels 2/3 queued
								 * while kernel 1 is in flight)
								 * without losing their releases.
								 * On timeout the historical
								 * consume + soft-release path
								 * stands (bounded, never a hang).
								 */
								if (!fwd_guest_queued &&
								    !ch->engine_type &&
								    svc_gr_busy_defer) {
									unsigned long wend = jiffies +
										msecs_to_jiffies(4000);

									while (time_before(jiffies,
											   wend)) {
										if (svc_fwd_hold.active &&
										    svc_fwd_hold.vgpu ==
											    vgpu) {
											int hk;

											for (hk = 0; hk < n; hk++) {
												if (local[hk].h_object !=
												    svc_fwd_hold.ch_handle)
													continue;
												svc_fwd_hold_poll(vgpu,
														  &local[hk],
														  0);
												break;
											}
										}
										if (!svc_fwd_hold.active &&
										    !test_bit(SVC_FWD_INFLIGHT,
											      &svc_fwd_state) &&
										    smp_load_acquire(
											    &svc_fwd_req.done))
											break;
										msleep(5);
									}
									if (!svc_fwd_hold.active &&
									    !test_bit(SVC_FWD_INFLIGHT,
										      &svc_fwd_state))
										fwd_guest_queued =
											svc_fwd_request(vgpu,
													 ch);
									if (fwd_guest_queued) {
										svc.fwd_gr_defer++;
									} else if (!svc_hold_bypass() &&
										   !svc_gr_hold_bound_expired(ch,
										    svc_gr_launch_va(ch)) &&
										   (ch->gr_hold_idx != (u32)idx ||
										    time_before(jiffies,
												ch->gr_hold_until) ||
										    /*
										     * r420: the backend's
										     * bounded WEDGE-QUIET
										     * hold outlives this
										     * one-shot window; keep
										     * re-holding (never
										     * consume-with-sw-release)
										     * while it is active, so
										     * the launch is still
										     * forwarded and copied out
										     * after the hold instead of
										     * being released onto stale
										     * data.
										     */
										    gsp_phys_gr_quiet_hold_active())) {
										u32 hold_ms = gsp_sema_gr_grace_ms ?
											gsp_sema_gr_grace_ms : 8000;

										/*
										 * P2 (GAP-2 A3): the wait
										 * expired without queueing.
										 * Do NOT fall through to the
										 * software-release consume -
										 * the launch was never
										 * submitted, so authoring
										 * its release would be a
										 * false completion. Hold
										 * exactly like the
										 * data-stalled path
										 * (m150/m156); the one-shot
										 * window lets the historical
										 * consume resume after it
										 * expires.
										 */
										ch->gr_rehold_idx = (u32)idx;
										ch->gr_hold_idx = (u32)idx;
										ch->gr_hold_until = jiffies +
											msecs_to_jiffies(hold_ms);
										/*
										 * r633: this break leaves
										 * before the release block -
										 * park this pass's records
										 * with the launch so the
										 * eventual forward's hold
										 * delivers them.
										 */
										if (svc_fwd_defer_armed &&
										    svc_fwd_rel_n > 0)
											svc_grpark_put(vgpu,
												ch->h_object,
												svc_gr_cand.push_va,
												svc_fwd_rel,
												svc_fwd_rel_n);
										svc.fwd_gr_defer++;
										if (svc_busy_defer_log < 64) {
											svc_busy_defer_log++;
											pr_info("vgsp-work: GR busy-defer timeout h=0x%x idx=%llu -> hold %u ms\n",
												ch->h_object,
												(unsigned long long)idx,
												hold_ms);
										}
										kfree(pb);
										break;
									} else if (svc_busy_defer_log < 64) {
										/*
										 * C8 (GAP-2 A3): the bounded
										 * hold window is over; the
										 * historical consume with the
										 * software release resumes.
										 */
										svc_busy_defer_log++;
										pr_info("vgsp-work: GR busy-defer timeout h=0x%x idx=%llu -> consume w/ sw release\n",
											ch->h_object,
											(unsigned long long)idx);
									}
								}
								/*
								 * m150: the GR fill held this
								 * launch because it carries
								 * data pages that do not
								 * resolve yet. Leave the entry
								 * unconsumed (do not write
								 * GP_GET) so the pump
								 * re-captures and retries it.
								 * GRFIX FIX1b (r213): the hold
								 * is bounded ABSOLUTELY per
								 * launch push VA
								 * (svc_gr_hold_bound_expired
								 * fixes the deadline on the
								 * first hold and nothing
								 * re-arms it; svc_gr_request
								 * enforces it and forwards the
								 * launch once it passes). The
								 * extra check here is the
								 * defence for a stale stalled
								 * verdict when the request
								 * path did not run this pass -
								 * past the bound the entry
								 * falls through to the
								 * historical consume.
								 */
								if (!fwd_guest_queued &&
								    !ch->engine_type &&
								    svc_gr_data_stalled &&
								    !svc_hold_bypass() &&
								    !svc_gr_hold_bound_expired(ch,
									    svc_gr_launch_va(ch)) &&
								    (ch->gr_hold_idx != (u32)idx ||
								     time_before(jiffies,
										 ch->gr_hold_until))) {
									u32 hold_ms = gsp_sema_gr_grace_ms ?
										gsp_sema_gr_grace_ms : 8000;

									/*
									 * m156: arm the forced
									 * re-capture so the next
									 * decode of this entry
									 * rebuilds the GR candidate
									 * (a replay decode would
									 * suppress it) and the
									 * deferred launch is
									 * forwarded for real once
									 * the in-flight work has
									 * completed.
									 */
									ch->gr_rehold_idx =
										(u32)idx;
									ch->gr_hold_idx = (u32)idx;
									ch->gr_hold_until = jiffies +
										msecs_to_jiffies(hold_ms);
									/*
									 * r633: this break leaves
									 * before the release block -
									 * park this pass's records
									 * with the launch so the
									 * eventual forward's hold
									 * delivers them (the r632
									 * mail hang: the vadd push's
									 * tracking release was lost
									 * here and the client spun
									 * at cudaDeviceSynchronize).
									 */
									if (svc_fwd_defer_armed &&
									    svc_fwd_rel_n > 0)
										svc_grpark_put(vgpu,
											ch->h_object,
											svc_gr_cand.push_va,
											svc_fwd_rel,
											svc_fwd_rel_n);
									svc.fwd_gr_defer++;
									if (svc_gr_hold_log < 16) {
										svc_gr_hold_log++;
										pr_info("sema-svc: GR hold h=0x%x entry=%u (%s; retry window %u ms)\n",
											ch->h_object,
											(u32)idx,
											svc_gr_data_stalled ?
												"data args unresolved" :
												"forward busy (m156)",
											hold_ms);
									}
									kfree(pb);
									break;
								}
								/*
								 * STALLFREE: the absolute per-launch
								 * hold bound just fired - the entry
								 * falls through to the historical
								 * consume, where the tail authors the
								 * QMD completion release and logs
								 * GR-STALL-hold. This line pins the
								 * bound expiry itself (the r220 hold
								 * storm's fix: one line per launch,
								 * nothing re-arms it across rewind
								 * replays).
								 */
								if (!fwd_guest_queued &&
								    !ch->engine_type &&
								    svc_gr_data_stalled &&
								    ch->gr_hold_bound_hit &&
								    !ch->gr_hold_exp_logged) {
									ch->gr_hold_exp_logged = true;
									/* r509: the latch is this pass's only
									 * report of the expiry; clear it so the
									 * NEXT expiry cycle (gr_hold_exp_logged
									 * now set) falls through to the
									 * historical consume. */
									ch->gr_hold_bound_hit = false;
									svc.fwd_gr_hold_exp++;
									/*
									 * r351: the bound firing used to
									 * fall through to the historical
									 * consume (entry consumed, QMD
									 * release authored) WITHOUT ever
									 * forwarding the launch - the
									 * client's kernel never ran and
									 * the client hung (victory_reduce
									 * with gsp_phys_gr_fill_hold=1:
									 * bound fired every 3 s, zero GR
									 * LAUNCH lines, 110 s+ hang).
									 * Instead, force ONE more fresh
									 * capture (rehold) with the stall
									 * verdict cleared: the request's
									 * own bound is expired too, so it
									 * proceeds and forwards the launch
									 * best-effort with whatever
									 * resolved. If that retry cannot
									 * run, the next pass (flag set)
									 * falls through to the historical
									 * consume as before.
									 */
									pr_warn("vgsp-gr: GR-STALL-hold-bound va=0x%llx waited_ms=%u action=retry-forward (bound expired; one best-effort forward pass)\n",
										svc_gr_launch_va(ch),
										jiffies_to_msecs(jiffies -
												 ch->gr_hold_dead_since));
									svc_gr_data_stalled = false;
									ch->gr_rehold_idx = (u32)idx;
									ch->gr_hold_idx = (u32)idx;
									ch->gr_hold_until = jiffies +
										msecs_to_jiffies(200);
									kfree(pb);
									break;
								}
								/*
								 * P6b wave 1.5: when
								 * this pass recorded
								 * releases and the
								 * request queued as a
								 * guest hardware copy,
								 * hold the entry: do
								 * not consume it, do
								 * not write GP_GET;
								 * the pump resolves it
								 * on a later pass. If
								 * any gate kept the
								 * request from queueing
								 * (or a hold is already
								 * active), apply the
								 * records now and
								 * continue normally.
								 * P6b wave 2: the
								 * inline apply authors
								 * a withheld candidate
								 * with one software copy
								 * first; a queued guest
								 * request leaves the
								 * authorship to the
								 * hardware (or its hold
								 * fallback).
								 */
								if (svc_fwd_defer_armed &&
								    svc_fwd_rel_n > 0) {
									if (fwd_guest_queued &&
									    !svc_fwd_hold.active) {
										svc_fwd_hold_engage(vgpu,
												    ch,
												    (u32)idx);
										kfree(pb);
										break;
									}
									svc_fwd_soft_copy_inline(vgpu);
									svc_fwd_rel_apply_all(vgpu, ch,
											      svc_fwd_rel,
											      svc_fwd_rel_n);
									{
										u8 ri;

										for (ri = 0;
										     ri < svc_fwd_rel_n;
										     ri++)
											svc_fwd_rel_direct_note(ch->h_object,
														svc_fwd_rel[ri].va,
														svc_fwd_rel[ri].payload);
									}
									/*
									 * P6c: a
									 * selected
									 * relay whose
									 * request did
									 * not queue is
									 * software-applied
									 * here.
									 */
									if (svc_fwd_req.relay)
										svc.fwd_relay_fallback++;
									svc_fwd_req.relay = false;
									/*
									 * A GR capture whose request
									 * did not queue (refused,
									 * backend busy, hold active)
									 * has no hardware copy coming:
									 * author its QMD completion
									 * release forward-only so the
									 * client's wait is not left to
									 * a launch that never ran. With
									 * the CUDA bridge enabled the
									 * bridge job owns the release.
									 */
									if (!ch->engine_type &&
									    !gsp_cuda_bridge_enabled()) {
										svc_gr_sw_release(vgpu,
												  ch->h_object,
												  svc_gr_cand.rel_va,
												  svc_gr_cand.rel_payload);
										/* STALLFREE: latch so the
										 * consume tail cannot author
										 * the same release twice. */
										svc_gr_cand.rel_done = true;
									}
								}
							}
							/*
							 * m164 CLASS-2 no-capture hold: a
							 * readable GR launch push whose
							 * decode saw QMD words but built
							 * no launch candidate for this
							 * channel (replay-suppressed
							 * capture, partial/split QMD, or
							 * a page the pin stream has not
							 * reached) must not be consumed
							 * at the tail - consuming drops
							 * the client's launch and only
							 * the RAM sweep's release reaches
							 * it (r161/r167 streams2 second
							 * vadd: 56 consumes / 2 captures
							 * on channel 0x5c000023). Hold
							 * the entry and force a fresh
							 * capture on the next pass
							 * (gr_rehold_idx makes the replay
							 * decode rebuild the candidate);
							 * one bounded window per
							 * (slot, push VA), then fall
							 * through to the historical
							 * consume so the channel can
							 * never livelock.
							 *
							 * r470: an ALL-ZERO push page is
							 * the same "not the client's work
							 * yet" condition - the ring entry
							 * is written (the previous
							 * session's or the client's own
							 * slot reuse) but the push
							 * CONTENT has not landed, so the
							 * decode sees no QMD and the
							 * entry would be consumed as a
							 * no-op; the end-of-pass counter
							 * publish then advances the
							 * guest's completion word while
							 * the real push was never read,
							 * and the client drains a
							 * staging buffer that still holds
							 * the PREVIOUS copy's bytes
							 * (streams_events: h_c[2] = c0
							 * because the c2 D2H's
							 * completion was published 4.5 s
							 * before its copy ran, the ring
							 * slots having been decoded as
							 * all-zero pushes). Deliberately
							 * NARROWER than the CE-shaped
							 * plausibility verdict: compute
							 * pushes legitimately fail that
							 * matcher, so only an entirely
							 * zero page counts as unwritten.
							 */
							{
								bool all_zero = false;

								if (!ch->engine_type &&
								    va && len) {
									u32 zi;

									all_zero = true;
									for (zi = 0; zi < len;
									     zi++)
										if (pb[zi]) {
											all_zero =
												false;
											break;
										}
								}
								/*
								 * r471: publish clamp bookkeeping.
								 * A zero-content GR entry that is
								 * held or consumed must never let
								 * the end-of-pass counter publish
								 * advance the guest's completion
								 * word past it (the client would
								 * satisfy its readback wait before
								 * the real push/copy ran - the
								 * staging buffer still holds the
								 * previous copy's bytes). Record
								 * the lowest zero slot; a decode
								 * that reads non-zero content
								 * clears the clamp.
								 */
								if (!ch->engine_type) {
									if (all_zero) {
										if (!ch->gr_bad_put ||
										    (u32)idx + 1 <
										    ch->gr_bad_put)
											ch->gr_bad_put =
												(u32)idx + 1;
									} else if (va && len) {
										ch->gr_bad_put = 0;
									}
								}
							if (!ch->engine_type && va && len &&
							    gsp_phys_gr_forward_enabled() &&
							    (svc_gr_qmd_seen > 0 ||
							     all_zero) &&
							    (!entry_replay ||
							     svc_gr_cand_push_owed(va)) &&
							    !(svc_gr_cand.valid &&
							      svc_gr_cand.h_object ==
									ch->h_object &&
							      svc_gr_cand.push_va == va)) {
								if (ch->gr_nocap_idx !=
									(u32)idx ||
								    ch->gr_nocap_va != va) {
									ch->gr_nocap_idx =
										(u32)idx;
									ch->gr_nocap_va = va;
									ch->gr_nocap_replay =
										entry_replay ?
											1 : 0;
									ch->gr_nocap_since =
										jiffies;
								}
								if (gsp_sema_gr_nocap_hold_ms &&
								    !ch->gr_ram_ring &&
								    time_before(jiffies,
										ch->gr_nocap_since +
										msecs_to_jiffies(
										 gsp_sema_gr_nocap_hold_ms)) &&
								    !svc_hold_bypass()) {
									/* Force a fresh capture on
									 * the retry: a replay decode
									 * would suppress it. */
									ch->gr_rehold_idx =
										(u32)idx;
									svc.gpfifo_held++;
									svc.gr_nocap_held++;
									if (svc_gr_nocap_log < 16) {
										svc_gr_nocap_log++;
										pr_info("sema-chan: GR no-capture hold h=0x%x entry=%u va=0x%llx len=%u replay=%d owed=%d qmd_seen=%u (forcing capture; window %u ms)\n",
											ch->h_object,
											(u32)idx, va,
											len,
											ch->gr_nocap_replay,
											svc_gr_cand_push_owed(va) ?
												1 : 0,
											svc_gr_qmd_seen,
											gsp_sema_gr_nocap_hold_ms);
									}
									kfree(pb);
									break;
								}
								/* Window expired: consume
								 * exactly as the pre-change
								 * tail does, with a proof
								 * line. r548: a forward
								 * still owed at expiry is
								 * software-completed first so
								 * the entry is never consumed
								 * without a completion. */
								int owed_done =
									svc_gr_owed_resolve(vgpu, ch, va);

								svc.gr_nocap_consumed++;
								pr_info_ratelimited("sema-chan: GR no-capture hold expired h=0x%x entry=%u va=0x%llx len=%u owed_resolved=%d (consuming without a launch)\n",
									ch->h_object,
									(u32)idx, va, len,
									owed_done);
							}
							}
							/*
							 * A CE push that should carry this
							 * channel's next tracking release but
							 * decoded none read from a
							 * stale/wrong page (its content only
							 * resembles a method stream). Treat
							 * it like an unreadable push: content
							 * rescue first, then hold the entry
							 * for the CE grace window instead of
							 * consuming it - consuming dropped
							 * the client's wait (observed after
							 * the second push: client polls for
							 * value 3 forever).
							 */
							if (!rel_seen && ch->engine_type &&
							    ch->expected_sem_payload) {
								u32 rel_n2 = svc_rel_count;

								svc_entry_outcome("norel",
										  ch, idx,
										  va, len);

								/*
								 * Open the cheap-wait window
								 * for this entry (see the
								 * loop-top guard): the rescue
								 * below is the expensive work
								 * a rewind must not repay.
								 */
								ch->unread_va = va;
								ch->unread_idx = (u32)idx;
								if (!ch->unread_until) {
									u64 ipa = 0;
									int iap = 0;

									ch->unread_until =
										jiffies +
										msecs_to_jiffies(gsp_sema_push_hold_ms ?
												 gsp_sema_push_hold_ms :
												 gsp_sema_ce_grace_ms);
									ch->unread_ipin_pa = 0;
									if (svc_ipin_lookup(va, &ipa,
											    &iap) == 0)
										ch->unread_ipin_pa = ipa;
								}
								{
									u32 want_before =
										ch->expected_sem_payload;

									if (!svc_rescue_push_page(vgpu, ch, va, len) &&
									    !svc_read_va_push(vgpu, ch, va, pb, len))
									svc_decode_stream(vgpu, pb,
											  len, 0, false,
											  ch, idx, va, true,
											  true,
											  NULL);
									/*
									 * r577: for a CE channel only a
									 * pool-shaped release target is
									 * this channel's tracking slot. A
									 * rescued stale page can decode a
									 * release to a foreign VA (r575:
									 * 0x12006c004 pay=60); counting
									 * that as the tracking release
									 * advanced the expectation without
									 * delivering to the pool.
									 */
									rel_seen =
										(svc_rel_count != rel_n2) &&
										(!ch->engine_type ||
										 svc_pool_sem_va(svc_rel_va_seen));
									/*
									 * The rescue re-synced the
									 * expectation down to the RAM
									 * content watermark (the fakes
									 * had pushed it past every push
									 * the guest actually wrote):
									 * retry once, now demanding the
									 * payload the content shows.
									 * Without this the pump chases
									 * the watermark one release per
									 * full scan and never reaches
									 * the entry the client waits
									 * on.
									 */
									if (!rel_seen &&
									    ch->expected_sem_payload !=
									    want_before) {
										ch->rescue_last = 0;
										if (!svc_rescue_push_page(vgpu, ch, va, len) &&
										    !svc_read_va_push(vgpu, ch, va, pb, len))
											svc_decode_stream(vgpu, pb,
													  len, 0, false,
													  ch, idx, va, true,
													  true,
													  NULL);
										rel_seen =
											(svc_rel_count != rel_n2) &&
											(!ch->engine_type ||
											 svc_pool_sem_va(svc_rel_va_seen));
									}
									/*
									 * r581: the rescue decoded a
									 * release but the r577 gate
									 * refused it as a tracking slot
									 * (rel_seen false while the
									 * counter moved) - the content
									 * is provably stale/foreign, no
									 * work may run from it, and
									 * waiting the 8 s translation
									 * grace per entry crawls the
									 * client's init for minutes
									 * (r577/r580 boots: 'skipping
									 * stale entry ... after 8000 ms
									 * grace' every ~8 s). Backdate
									 * the deferral so the consume
									 * path delivers the pool step
									 * through the exact-slot
									 * fallback immediately.
									 */
									if (!rel_seen &&
									    svc_rel_count != rel_n2 &&
									    ch->engine_type &&
									    ch->expected_sem_payload)
										ch->defer_since = jiffies -
											msecs_to_jiffies(gsp_sema_ce_grace_ms + 100);
								}
							}
							if (rel_seen) {
								/*
								 * r577: the exact slot every
								 * recovery release targets; only
								 * a pool-shaped VA may claim it
								 * for a CE channel. The r575
								 * wedge adopted a foreign rescued
								 * release (0x12006c004) here and
								 * every later recovery went away
								 * from the client's pool
								 * (0x121000000 stayed at 25 while
								 * the client waited for 34; the
								 * exact-slot poke recovered it).
								 */
								if (!ch->engine_type ||
								    svc_pool_sem_va(svc_rel_va_seen))
									ch->last_rel_va =
										svc_rel_va_seen;
								else if (svc_ce_foreign_log < 16) {
									svc_ce_foreign_log++;
									pr_info("sema-chan: foreign release VA 0x%llx refused as tracking slot h=0x%x eng=%u (recovery stays on the pool slot)\n",
										svc_rel_va_seen,
										ch->h_object,
										ch->engine_type);
								}
								ch->unread_va = 0;
								ch->unread_until = 0;
							}

							ch->submissions++;
							svc.gpfifo_entries_done++;
							if (ch->engine_type && ch->expected_sem_payload) {
								if (!rel_seen && gsp_sema_fake_rel)
									svc_fake_release(vgpu, ch);
								else if (!rel_seen) {
									/*
									 * Already delivered by the
									 * content sweep: the pool
									 * advanced past this entry's
									 * payload while it was pending
									 * (or decoded no release). The
									 * entry has nothing left to
									 * deliver; consume it now, do
									 * not pay the grace window.
									 */
									if (ch->entry_want &&
									    ch->expected_sem_payload >
									    ch->entry_want) {
										/*
										 * The expectation can move past this entry without this
										 * slot ever being written (another entry's decoded
										 * release or fake advanced it). Verify the exact slot;
										 * re-seed and author it when the slot still lags, so
										 * consuming the entry never strands the client's wait.
										 */
										if (!svc_entry_want_reached(vgpu, ch)) {
											pr_info_ratelimited("sema-chan: entry_want re-seed h=0x%x rank=%u want=%u expected=%u (slot lags)\n",
												ch->h_object, ch->ce_index, ch->entry_want,
												ch->expected_sem_payload);
											ch->expected_sem_payload = ch->entry_want;
											if (!svc_fake_release(vgpu, ch))
												svc.gpfifo_starved++;
										}
										ch->defer_since = 0;
										ch->rescue_fail = 0;
										ch->unread_va = 0;
										ch->unread_until = 0;
										svc_replay_note(ch, idx, put);
										ch->last_get = (idx + 1) %
											ch->gpfifo_entries;
										svc.gpfifo_skipped++;
										kfree(pb);
										continue;
									}
									if (!ch->defer_since)
										ch->defer_since =
											jiffies;
									if (time_before(jiffies,
											ch->defer_since +
											msecs_to_jiffies(gsp_sema_ce_grace_ms))) {
										svc.gpfifo_held++;
										svc.gpfifo_nomap++;
										kfree(pb);
										break;
									}
									pr_info("sema-chan: skipping stale entry h=0x%x va=0x%llx len=%u after %u ms grace\n",
										ch->h_object, va, len,
										gsp_sema_ce_grace_ms);
									/*
									 * Grace expired: deliver through the
									 * exact-slot fallback and consume the
									 * entry regardless. A missing
									 * translation is queued for the retry
									 * pass; it must never hold the channel.
									 */
									if (!svc_fake_release(vgpu, ch))
										svc.gpfifo_starved++;
								} else {
									ch->expected_sem_payload++;
								}
							}
						}
					} else {
						/*
						 * Content rescue: the push-buffer VA is not
						 * in our map. Scan guest RAM for a page
						 * that parses as the release push with this
						 * channel's next expected payload, and pin
						 * its whole slot.
						 */
						svc_entry_outcome("unread", ch,
								  idx, va, len);
						svc_log_stalled_va(va);
						/*
						 * Open the cheap-wait window
						 * for this entry (see the
						 * loop-top guard) so rewind
						 * replays do not repay the
						 * rescue on every pin batch.
						 */
						ch->unread_va = va;
						ch->unread_idx = (u32)idx;
						if (!ch->unread_until) {
							u64 ipa = 0;
							int iap = 0;

							ch->unread_until =
								jiffies +
								msecs_to_jiffies(gsp_sema_push_hold_ms ?
										 gsp_sema_push_hold_ms :
										 gsp_sema_ce_grace_ms);
							ch->unread_ipin_pa = 0;
							if (svc_ipin_lookup(va, &ipa,
									    &iap) == 0)
								ch->unread_ipin_pa = ipa;
						}
						/*
						 * Bounded work-before-release
						 * hold (CE): the deferred retry
						 * probe shows the page's
						 * translation/pins land
						 * 0.5-2 s after the entry is
						 * first seen (sema-retry:
						 * "resolvable after ..."). Hold
						 * the entry for a fixed absolute
						 * grace so a late translation
						 * executes the work before the
						 * release reaches the client.
						 * The deadline is never reset by
						 * the replay/rescue paths and is
						 * cleared when the entry is
						 * consumed, so it cannot
						 * livelock (the noclaim9
						 * lesson); on expiry the entry
						 * falls through to the fake
						 * fallback exactly as before.
						 */
						if (gsp_sema_push_hold_ms &&
						    ch->engine_type &&
						    ch->expected_sem_payload) {
							if (!ch->push_hold_until)
								ch->push_hold_until =
									jiffies +
									msecs_to_jiffies(gsp_sema_push_hold_ms);
							if (time_before(jiffies,
									ch->push_hold_until)) {
								svc.gpfifo_held++;
								svc.gpfifo_nomap++;
								kfree(pb);
								break;
							}
						}
						/*
						 * The push's work (the data copies
						 * the client reads back) must run
						 * before the release the client
						 * synchronizes on: acknowledging the
						 * release without executing the copy
						 * lets the client read unstaged
						 * memory (observed: cuMemcpyDtoH
						 * returning zeros after its HtoD push
						 * was skipped unreadable). A known
						 * release VA (last_rel_va) is NOT a
						 * license to fake immediately: the
						 * entry was unreadable only because
						 * its page translation had not landed
						 * yet, and a later pin-batch read of
						 * the same queued entry would then
						 * execute its copy against a staging
						 * buffer the client has since
						 * refilled (observed: the deterministic
						 * vadd input shift, runs 94/122/151/
						 * 173b/215b, each with a silent
						 * pre-rescue fake). Hold every
						 * unreadable CE entry for the bounded
						 * grace; the rescue below is retried
						 * on each pass, so a translation that
						 * is still coming wins and the work
						 * runs before the release. Only an
						 * entry whose release was already
						 * delivered (the channel moved past
						 * entry_want) is consumed at once -
						 * its wait no longer exists - and the
						 * fake stays the bounded escape after
						 * the grace plus a rescue attempt.
						 */
						if (ch->engine_type &&
						    ch->expected_sem_payload &&
						    !gsp_sema_fake_rel) {
							if (ch->entry_want &&
							    ch->expected_sem_payload >
							    ch->entry_want) {
								/*
								 * The expectation can move past this entry without this
								 * slot ever being written (another entry's decoded
								 * release or fake advanced it). Verify the exact slot;
								 * re-seed and author it when the slot still lags, so
								 * consuming the entry never strands the client's wait.
								 */
								if (!svc_entry_want_reached(vgpu, ch)) {
									pr_info_ratelimited("sema-chan: entry_want re-seed h=0x%x rank=%u want=%u expected=%u (slot lags)\n",
										ch->h_object, ch->ce_index, ch->entry_want,
										ch->expected_sem_payload);
									ch->expected_sem_payload = ch->entry_want;
									if (!svc_fake_release(vgpu, ch))
										svc.gpfifo_starved++;
								}
								ch->defer_since = 0;
								ch->rescue_fail = 0;
								ch->unread_va = 0;
								ch->unread_until = 0;
								svc_replay_note(ch, idx, put);
								ch->last_get =
									(idx + 1) %
									ch->gpfifo_entries;
								svc.gpfifo_skipped++;
								kfree(pb);
								continue;
							}
							if (!ch->defer_since)
								ch->defer_since =
									jiffies;
							if (time_before(jiffies,
									ch->defer_since +
									msecs_to_jiffies(gsp_sema_ce_grace_ms))) {
								svc.gpfifo_held++;
								svc.gpfifo_nomap++;
								kfree(pb);
								break;
							}
						}
						if (svc.false_trans && svc.false_trans < 8)
							pr_info("sema-svc: false translation for push va=0x%llx (h=0x%x len=%u) - rescuing\n",
								va, ch->h_object, len);
						rescue_rc = svc_rescue_push_page(vgpu,
										 ch, va, len);
						if (!rescue_rc) {
							ch->rescue_fail = 0;
							ch->rescue_last = 0;
							/* Rescue succeeded, retry the read. */
							if (!svc_read_va_push(vgpu, ch, va, pb,
									      len)) {
								bool track_rel = false;

								/*
								 * Never run work decoded from a
								 * rescued page: the rescue matches
								 * the expected release bytes in
								 * arbitrary RAM and has matched GSP
								 * firmware/code pages, whose bytes
								 * decode as plausible but bogus
								 * method streams (ops_runs could
								 * fill vidmem with garbage). Only
								 * the release is applied.
								 */
								{
									u32 rel_n_before =
										svc_rel_count;

									svc_decode_stream(vgpu, pb,
											  len, 0,
											  false,
											  ch,
											  SVC_ENTRY_NONE,
											  va,
											  false,
											  false,
											  NULL);
									/*
									 * r577: only a pool-shaped
									 * release counts as this CE
									 * channel's tracking release
									 * (see the norel-path comment).
									 * A foreign target must not
									 * claim the exact slot, and the
									 * pool step must still be
									 * delivered.
									 */
									track_rel =
										(svc_rel_count != rel_n_before) &&
										(!ch->engine_type ||
										 svc_pool_sem_va(svc_rel_va_seen));
									if (track_rel)
										ch->last_rel_va =
											svc_rel_va_seen;
									else if (svc_rel_count != rel_n_before &&
										 svc_ce_foreign_log < 16) {
										svc_ce_foreign_log++;
										pr_info("sema-chan: foreign release VA 0x%llx refused (rescue) h=0x%x eng=%u (pool step via fallback)\n",
											svc_rel_va_seen,
											ch->h_object,
											ch->engine_type);
									}
								}
								ch->submissions++;
								svc.gpfifo_entries_done++;
								if (ch->engine_type &&
								    ch->expected_sem_payload) {
									if (track_rel)
										ch->expected_sem_payload++;
									else if (!gsp_sema_fake_rel)
										svc_fake_release(vgpu, ch);
									else
										ch->expected_sem_payload++;
								}
							} else {
								svc.gpfifo_nomap++;
								kfree(pb);
								break;
							}
						} else if (rescue_rc == -EAGAIN) {
							/* Rate-limited: try again later. */
							svc.gpfifo_nomap++;
							kfree(pb);
							break;
						} else if (ch->engine_type) {
							/*
							 * CE channel and the rescue
							 * validated no candidate yet.
							 * The push page's translation
							 * (content scan, targeted
							 * resolve, walk) can land
							 * seconds after the channel
							 * appears, and this entry
							 * carries the tracking-
							 * semaphore release the client
							 * waits on. Keep the entry
							 * pending for the CE grace
							 * window (retrying the rescue)
							 * instead of consuming it
							 * after a fixed attempt count
							 * - that consumed the client's
							 * never-delivered wait.
							 */
							if (ch->entry_want &&
							    ch->expected_sem_payload >
							    ch->entry_want) {
								/*
								 * The expectation can move past this entry without this
								 * slot ever being written (another entry's decoded
								 * release or fake advanced it). Verify the exact slot;
								 * re-seed and author it when the slot still lags, so
								 * consuming the entry never strands the client's wait.
								 */
								if (!svc_entry_want_reached(vgpu, ch)) {
									pr_info_ratelimited("sema-chan: entry_want re-seed h=0x%x rank=%u want=%u expected=%u (slot lags)\n",
										ch->h_object, ch->ce_index, ch->entry_want,
										ch->expected_sem_payload);
									ch->expected_sem_payload = ch->entry_want;
									if (!svc_fake_release(vgpu, ch))
										svc.gpfifo_starved++;
								}
								/*
								 * Already delivered
								 * (the content sweep
								 * applied this entry's
								 * release from RAM):
								 * consume now instead
								 * of waiting the grace
								 * window per push.
								 */
								ch->rescue_fail = 0;
								ch->defer_since = 0;
								ch->unread_va = 0;
								ch->unread_until = 0;
								svc_replay_note(ch, idx, put);
								ch->last_get =
									(idx + 1) %
									ch->gpfifo_entries;
								svc.gpfifo_skipped++;
								kfree(pb);
								continue;
							}
							if (!ch->defer_since)
								ch->defer_since =
									jiffies;
							if (time_before(jiffies,
									ch->defer_since +
									msecs_to_jiffies(gsp_sema_ce_grace_ms))) {
								svc.gpfifo_held++;
								svc.gpfifo_nomap++;
								kfree(pb);
								break;
							}
							pr_info("sema-chan: skipping stale entry h=0x%x va=0x%llx len=%u after %u ms grace\n",
								ch->h_object, va, len,
								gsp_sema_ce_grace_ms);
							{
								u64 faked_before =
									svc.releases_faked;

								/*
								 * Deliver through the
								 * exact-slot fallback and
								 * consume regardless; a
								 * missing translation is
								 * queued for the retry pass.
								 */
								if (!svc_fake_release(vgpu, ch))
									svc.gpfifo_starved++;
								if (!gsp_sema_fake_rel &&
								    svc.releases_faked !=
								    faked_before)
									pr_info("sema-chan: recovery release h=0x%x rank=%u expected=%u (push page unreadable after rescue)\n",
										ch->h_object,
										ch->ce_index,
										ch->expected_sem_payload);
							}
							ch->rescue_fail = 0;
							ch->defer_since = 0;
							/*
							 * Mark the slot consumed in this
							 * put epoch before advancing: the
							 * work was not run (the release was
							 * faked), so a later pin-batch
							 * rewind must skip the slot instead
							 * of executing the work against a
							 * staging buffer the client has
							 * since refilled. Missing this mark
							 * was the deterministic vadd input
							 * shift.
							 */
							svc_replay_note(ch, idx, put);
							ch->last_get = (idx + 1) %
								       ch->gpfifo_entries;
							svc.gpfifo_skipped++;
							/* The entry carried a release we
							 * could not apply; run the fast
							 * content sweep so the client's
							 * wait still clears. */
							stalled = true;
							kfree(pb);
							continue;
						} else if (++ch->rescue_fail >= 1 &&
							   ch->defer_since &&
							   time_after(jiffies,
								      ch->defer_since +
								      msecs_to_jiffies(gsp_sema_gr_grace_ms))) {
							/*
							 * The slot no longer holds this
							 * push (overwritten buffer): the
							 * rescue cannot validate any
							 * candidate. Consume the entry so
							 * the pump moves on instead of
							 * rescanning RAM every 5 s.
							 *
							 * GR (compute) channels have no
							 * rescue at all - their pushes
							 * are compute-class method
							 * streams the CE-shaped matcher
							 * cannot validate - and their
							 * completion signal is the
							 * per-channel counter we publish
							 * from `put`. The entry is left
							 * pending for a grace window
							 * first: the push pages are
							 * pinned from guest truth a
							 * moment after the channels
							 * appear, and only a readable
							 * push carries the releases the
							 * client waits on.
							 */
							pr_info("sema-chan: skipping stale entry h=0x%x va=0x%llx len=%u after %u failed rescues\n",
								ch->h_object, va, len,
								ch->rescue_fail);
							/*
							 * Never hold on a missing
							 * exact slot: consume the
							 * entry and let the content
							 * sweep / counter publish carry
							 * the client's wait. GR
							 * channels have no exact slot
							 * (svc_fake_release returns
							 * false) and are counted as
							 * consumed-without-delivery.
							 */
							if (!svc_fake_release(vgpu, ch))
								svc.gpfifo_starved++;
							ch->rescue_fail = 0;
							ch->defer_since = 0;
							ch->unread_va = 0;
							ch->unread_until = 0;
							/*
							 * m177: deliver any
							 * withheld set even
							 * on the GR stale-skip
							 * path. GR channels
							 * have no rescue and
							 * their consume-time
							 * delivery gate is
							 * below; without this
							 * the slot strands
							 * until the sweep.
							 */
							svc_replay_note(ch, idx,
									put);
							ch->last_get = (idx + 1) %
								       ch->gpfifo_entries;
							svc.gpfifo_skipped++;
							/* The entry carried a release we
							 * could not apply; run the fast
							 * content sweep so the client's
							 * wait still clears. */
							stalled = true;
							kfree(pb);
							continue;
						} else {
							/*
							 * First failure (CE) or
							 * inside the GR grace window:
							 * leave the entry pending so
							 * a translation that lands
							 * shortly still gets the push
							 * executed. The completion
							 * counter is published from
							 * `put` at the end of the pass
							 * either way.
							 */
							if (!ch->engine_type &&
							    !ch->defer_since)
								ch->defer_since =
									jiffies;
							svc.gpfifo_nomap++;
							kfree(pb);
							break;
						}
					}
					kfree(pb);
				}
			}

			/*
			 * m177: GR channels (engine_type == 0) have no rescue and
			 * no CE-shaped delivery branches above; deliver any
			 * withheld set for this entry whenever the entry is
			 * consumed so a held release can never strand until the
			 * 10 s sweep (evtest3's st[2] sync hang).
			 */
			if (svc_rel_count != rel_n_iter || !ch->engine_type)
				svc_replay_note(ch, idx, put);
			/*
			 * STALLFREE: bounded completion for a GR capture that was
			 * consumed without ever being forwarded - a data-stall,
			 * busy-defer or no-capture hold window expired and the
			 * entry fell through to the historical consume. No
			 * hardware copy is coming and no release hold owns the
			 * launch, so without this the QMD completion word the
			 * client polls is never authored by the host and the
			 * launch wait runs to the guest's own timeout. Author
			 * it now, forward-only, latched once per capture.
			 * svc_gr_cand.push_va is the entry's push VA, so a
			 * candidate captured for a later entry of the same
			 * channel can never be completed by this entry's
			 * consume.
			 */
			if (!ch->engine_type && svc_gr_cand.valid &&
			    svc_gr_cand.h_object == ch->h_object &&
			    !svc_gr_cand.offered && !svc_gr_cand.rel_done &&
			    svc_gr_cand.rel_va &&
			    svc_gr_cand.push_va == va) {
				svc_gr_cand.rel_done = true;
				svc_gr_sw_release(vgpu, ch->h_object,
						  svc_gr_cand.rel_va,
						  svc_gr_cand.rel_payload);
				svc.fwd_gr_stall_swrel++;
				pr_warn("vgsp-gr: GR-STALL-hold va=0x%llx waited_ms=%u action=proceed (unforwarded GR capture consumed; QMD release authored in software)\n",
					va,
					jiffies_to_msecs(jiffies -
							 svc_gr_cand.captured_jiffies));
			}
			ch->last_get = (idx + 1) % ch->gpfifo_entries;
			ch->rescue_fail = 0;
			ch->defer_since = 0;
			/* m164: the entry was consumed (or fell through the
			 * no-capture window); clear the hold identity so a
			 * future push on this slot opens a fresh window. */
			ch->gr_nocap_idx = ~0u;
			ch->gr_nocap_since = 0;
			ch->gr_nocap_va = 0;
			ch->unread_va = 0;
			ch->unread_until = 0;
			/* GRFIX FIX1c (r214): do NOT reset the per-launch
			 * bound record here - a consume of an unrelated entry
			 * would re-arm the held launch's bound every pass
			 * (see svc_fwd_hold_poll). Reset happens on channel
			 * (re)registration and the session diag reset. */

			/* Publish progress the way the GPU would. */
			g = ch->last_get;
			svc_write_ap(vgpu, ch->userd_pa + SVC_USERD_GP_GET,
				     ch->userd_as, &g, sizeof(g));
			/*
			 * FORENSICS-grv5 E2 (debug-gated): the GP_GET
			 * write-back has never been read back; if the
			 * client reads a different USERD it re-queues the
			 * same entry0 forever. One line per GR consume.
			 */
			if (gsp_sema_dbg && !ch->engine_type &&
			    svc.counter_pub_dbg < 96) {
				u32 grad = 0, pnow = 0;

				svc_read_ap(vgpu,
					    ch->userd_pa + SVC_USERD_GP_GET,
					    ch->userd_as, &grad, sizeof(grad));
				svc_read_ap(vgpu,
					    ch->userd_pa + SVC_USERD_GP_PUT,
					    ch->userd_as, &pnow, sizeof(pnow));
				svc.counter_pub_dbg++;
				pr_info("sema-chan: gr-get-back h=0x%x wrote=%u read=%u put=%u\n",
					ch->h_object, g, grad, pnow);
			}
		}

		/*
		 * P6b wave 1.5: a held channel's entry was deliberately not
		 * consumed. Suppress the progress publications and the stalled
		 * verdict for it (the work item will report the outcome); the
		 * state write-back below still persists the decode-time
		 * rel_done claim and the unchanged last_get.
		 */
		held = svc_fwd_hold.active &&
		       svc_fwd_hold.vgpu == vgpu &&
		       svc_fwd_hold.ch_handle == ch->h_object;
		/*
		 * Advance the client-visible completion counter. The slot was
		 * already registered (and any pending release flushed) by the
		 * safety net at the top of the pass, so this must not
		 * re-register: once per pass is enough and the derivation is
		 * not free.
		 *
		 * REGRESSION FIX (2026-10-08): this site published every
		 * channel in the m140 green design and GR clients advanced
		 * (green: counter publish val=put writes). The H3 change
		 * restricted it to CE and moved GR to the safety-net early
		 * call, which reads GP_PUT from the snapshot USERD and
		 * returned 0 on the GR channels while the pass's own put
		 * (probed/read below) was 1 - so GR never published, the
		 * client's tracker poll never advanced, and victory_mail spun
		 * at 100% CPU inside the first cudaMalloc (wchan=0). Publish
		 * GR here with the pass-computed put again; the early
		 * safety-net call stays as the fallback for passes that
		 * early-`continue` (H3's coverage), and both are monotonic
		 * (val <= counter_last -> return), so a pass that runs both
		 * does not write twice.
		 */
		if (!held)
			svc_counter_publish(vgpu, ch, put);

		spin_lock_irqsave(&svc.chan_lock, flags);
		for (k = 0; k < SVC_MAX_CHANNELS; k++) {
			if (svc.chan[k].valid && svc.chan[k].vgpu == vgpu &&
			    svc.chan[k].h_object == ch->h_object) {
				svc.chan[k].userd_pa = ch->userd_pa;
				svc.chan[k].userd_as = ch->userd_as;
				svc.chan[k].userd_ok = ch->userd_ok;
				/* r496b: persist the RAM-scan cursor and the
				 * one-shot USERD-scan latch so they survive
				 * the per-pass snapshot copy. */
				svc.chan[k].gr_ram_cursor = ch->gr_ram_cursor;
				svc.chan[k].gr_ram_passes = ch->gr_ram_passes;
				svc.chan[k].gr_ram_logged = ch->gr_ram_logged;
				svc.chan[k].gr_ram_ring = ch->gr_ram_ring;
				svc.chan[k].userd_scans = ch->userd_scans;
				svc.chan[k].logged = ch->logged;
				svc.chan[k].logged_expected = ch->logged_expected;
				svc.chan[k].notified = ch->notified;
				svc.chan[k].last_get = ch->last_get;
				svc.chan[k].submissions = ch->submissions;
				svc.chan[k].counter_last = ch->counter_last;
				/*
				 * Persist the per-entry rescue state and the
				 * expected payload: the pump works on a snapshot
				 * copy, so without the write-back the stale-entry
				 * skip (rescue_fail >= threshold) and the rescue
				 * rate limit (rescue_last) can never fire and the
				 * payload expectation is reinitialized every
				 * pass.
				 */
				svc.chan[k].expected_sem_payload =
					ch->expected_sem_payload;
				bitmap_copy(svc.chan[k].rel_done, ch->rel_done,
					    SVC_GPFIFO_MAX_BITS);
				svc.chan[k].last_rel_va = ch->last_rel_va;
				svc.chan[k].pool_rel_seen = ch->pool_rel_seen;
				svc.chan[k].rescue_last = ch->rescue_last;
				svc.chan[k].rescue_fail = ch->rescue_fail;
				svc.chan[k].push_hold_until = ch->push_hold_until;
				svc.chan[k].defer_since = ch->defer_since;
				svc.chan[k].put_prev = ch->put_prev;
				/* r471: the publish clamp watermark is set
				 * and cleared on the pump thread; persist it
				 * so the next pass still clamps. */
				svc.chan[k].gr_bad_put = ch->gr_bad_put;
				/*
				 * Persist the cheap-wait window and the content
				 * watermark: the pump works on a snapshot, so
				 * without the write-back the rewind guard would
				 * never see a window and each pass would repay
				 * the read+rescue for an entry pin-batch replays
				 * are re-opening.
				 */
				svc.chan[k].unread_va = ch->unread_va;
				svc.chan[k].unread_idx = ch->unread_idx;
				svc.chan[k].unread_until = ch->unread_until;
				svc.chan[k].unread_ipin_pa = ch->unread_ipin_pa;
				/*
				 * m150: the GR data-arg hold window is snapshot
				 * state too; without the write-back every pass
				 * would re-arm it and a permanently unresolved
				 * launch would never be consumed.
				 */
				svc.chan[k].gr_hold_until = ch->gr_hold_until;
				svc.chan[k].gr_hold_idx = ch->gr_hold_idx;
				/*
				 * GRFIX NOTE (r213-r215): ANY new per-channel
				 * record field MUST be added to this snapshot
				 * write-back list or it is zeroed on every pass
				 * (the pump works on the local[] snapshot copied
				 * at the top of svc_pump_channels).
				 *
				 * STALLFREE (r213-r215 follow-up): the GRFIX
				 * absolute-bound fields were the proven record
				 * destroyer - they were intentionally left out,
				 * which is why gsp_phys_gr_fill_hold defaulted
				 * to 0 (the bound could never fire). They are now
				 * written back, so the per-launch bound survives
				 * the snapshot and is effective on the default
				 * path: a data-stalled launch is held for at most
				 * gsp_phys_gr_hold_max_ms (default 3000) and then
				 * is consumed with a software completion, instead
				 * of being re-held forever by a rewind replay at
				 * a different slot index (the r220 196 s hold).
				 */
				svc.chan[k].gr_hold_dead_va = ch->gr_hold_dead_va;
				svc.chan[k].gr_hold_dead_since =
					ch->gr_hold_dead_since;
				svc.chan[k].gr_hold_deadline =
					ch->gr_hold_deadline;
				svc.chan[k].gr_hold_exp_logged =
					ch->gr_hold_exp_logged;
				/* r509: the one-shot expiry latch is snapshot
				 * state too. */
				svc.chan[k].gr_hold_bound_hit =
					ch->gr_hold_bound_hit;
				/* r361: the opdef absolute-bound record is
				 * snapshot state too (the GRFIX lesson) -
				 * without the write-back the deadline would
				 * be zeroed every pass and the bound could
				 * never fire. */
				svc.chan[k].opdef_hold_dead_va =
					ch->opdef_hold_dead_va;
				svc.chan[k].opdef_hold_deadline =
					ch->opdef_hold_deadline;
				svc.chan[k].opdef_hold_exp_logged =
					ch->opdef_hold_exp_logged;
				/* m164: the CLASS-2 no-capture window is snapshot
				 * state too - without the write-back every pass
				 * would re-arm it and rehold the entry forever
				 * (the m150 lesson). */
				svc.chan[k].gr_nocap_idx = ch->gr_nocap_idx;
				svc.chan[k].gr_nocap_replay =
					ch->gr_nocap_replay;
				svc.chan[k].gr_nocap_va = ch->gr_nocap_va;
				svc.chan[k].gr_nocap_since = ch->gr_nocap_since;
				/*
				 * STALLFREE r225: the stale-wedge watchdog
				 * state is snapshot state too - without the
				 * write-back the window would restart every
				 * pass and never expire.
				 */
				svc.chan[k].wd_last_get = ch->wd_last_get;
				svc.chan[k].wd_put = ch->wd_put;
				svc.chan[k].wd_sub = ch->wd_sub;
				svc.chan[k].wd_since = ch->wd_since;
				/*
				 * r312: gr_pub_armed / counter_gen live only on
				 * the snapshot copy if not persisted. Losing the
				 * armed bit re-arms the residual watchdog every
				 * pass; its recovery then keeps zeroing the
				 * completion word and re-publishing - the r311/
				 * r312 vector_add wedge loop (66 stale-wedge
				 * rows with the client polling forever).
				 */
				svc.chan[k].gr_pub_armed = ch->gr_pub_armed;
				svc.chan[k].counter_gen = ch->counter_gen;
				svc.chan[k].wd_rewind_off_until =
					ch->wd_rewind_off_until;
				svc.chan[k].pushpg_va = ch->pushpg_va;
				svc.chan[k].pushpg_n = ch->pushpg_n;
				svc.chan[k].content_max = ch->content_max;
				/*
				 * P6c C3: the delivered-fault notifier latch
				 * lives on the snapshot copy; persist it so the
				 * next pass's svc_notify_complete() keeps
				 * protecting the notifier.
				 */
				svc.chan[k].notifier_err = ch->notifier_err;
				svc.chan[k].notifier_err_until =
					ch->notifier_err_until;
				svc.chan[k].notifier_err_put =
					ch->notifier_err_put;
				bitmap_copy(svc.chan[k].slot_done_epoch,
					    ch->slot_done_epoch,
					    SVC_GPFIFO_MAX_BITS);
				/*
				 * Persist the once-only op-execution identities:
				 * the pump works on a snapshot, so without this
				 * a rewind replay would re-run consumed copies.
				 */
				memcpy(svc.chan[k].slot_ops_ident,
				       ch->slot_ops_ident,
				       sizeof(ch->slot_ops_ident));
				memcpy(svc.chan[k].slot_pend_tries,
				       ch->slot_pend_tries,
				       sizeof(ch->slot_pend_tries));
				memcpy(svc.chan[k].slot_ops_done,
				       ch->slot_ops_done,
				       sizeof(ch->slot_ops_done));
				memcpy(svc.chan[k].slot_ops_complete,
				       ch->slot_ops_complete,
				       sizeof(ch->slot_ops_complete));
				memcpy(svc.chan[k].slot_ops_hash,
				       ch->slot_ops_hash,
				       sizeof(ch->slot_ops_hash));
				/*
				 * Persist the counter slot autoreg resolved on the
				 * snapshot: without this the next pass re-derives
				 * it (with a different live GR count during
				 * teardown) and the publishes target the wrong
				 * slot. Never let the pass-start snapshot revert
				 * a slot learned mid-pass (svc_counter_learn) or
				 * registered from the injected pin: the snapshot
				 * may still hold the rank-derived autoreg guess
				 * (or 0), which made the registration
				 * non-durable (24,834 re-learn lines in one
				 * stalled run vs <=35 per channel in passing
				 * runs, 2026-10-06). Only fill a missing slot; a
				 * live authoritative value wins.
				 */
				if (!svc.chan[k].counter_pa)
					svc.chan[k].counter_pa = ch->counter_pa;
				if (!svc.chan[k].release_pa)
					svc.chan[k].release_pa = ch->release_pa;
				break;
			}
		}
		spin_unlock_irqrestore(&svc.chan_lock, flags);

		/*
		 * ISSUE-0002 (r48): a wait-fresh CE channel whose put only
		 * advanced (no counter reset seen) is genuinely running from
		 * the accepted position; drop the fresh-resync state so a
		 * later wrap is handled as a normal wrap.
		 */
		if (ch->userd_wait_fresh && ch->last_get != get_before)
			ch->userd_wait_fresh = false;
		if (!held && ch->last_get != put)
			stalled = true;
		else if (!held && ch->last_get != get_before &&
			 ch->expected_sem_payload &&
			 svc.releases_applied == applied_before)
			/*
			 * Entries were consumed but nothing was released: the
			 * translation points at a stale/wrong page, so the
			 * push's semaphore release was never performed.
			 */
			stalled = true;
	}

	/*
	 * A channel still has pending entries after the pass: its pushes either
	 * fail translation or decode to nothing (stale/wrong VA->PA pair). A
	 * fast content sweep applies the releases those pages hold, so the
	 * client's tracker wait clears now instead of after the slow rolling
	 * sweep wraps around.
	 */
	if (stalled)
		svc_apply_sweep_slice(vgpu);

	/* r590: the pass snapshot is only valid while the loop runs. */
	svc_pass_local = NULL;
	svc_pass_local_n = 0;
}

/* ------------------------------------------------------------------ */
/* thread                                                             */
/* ------------------------------------------------------------------ */

/*
 * Diagnostic probe: dump the service's view of one GPU VA (map entry and
 * the current slot values). Runs in the service thread because guest-DMA
 * reads require a kthread context; the sysfs writer waits for completion.
 */
static struct completion probe_done;
static u64 probe_va;
static u32 probe_n;
static bool probe_pending;

static void svc_handle_probe(struct nv_vgpu_device *vgpu)
{
	u64 pa = 0;
	u32 i;

	if (!probe_pending)
		return;

	pr_info("sema-probe: va=0x%llx page=0x%llx base=0x%llx map_n=%u\n",
		probe_va, probe_va & ~(u64)(SEMA_PAGE_SIZE - 1),
		svc.direct_base, svc.map_n);

	{
		int ap = SVC_APERTURE_SYS;

		if (svc_lookup(vgpu, probe_va, &pa, &ap)) {
			pr_info("sema-probe: NO ENTRY for page 0x%llx (walks %llu/%llu)\n",
				probe_va & ~(u64)(SEMA_PAGE_SIZE - 1),
				svc.walks_ok, svc.walks_ok + svc.walks_miss);
		} else {
			pr_info("sema-probe: pa=0x%llx aperture=%s\n", pa,
				ap == SVC_APERTURE_FB ? "vidmem" : "ram");
			for (i = 0; i < probe_n; i++) {
				u32 v = 0;

				if (svc_read_ap(vgpu, pa + 4ULL * i,
						ap == SVC_APERTURE_FB ?
						SVC_APERTURE_FB :
						SVC_APERTURE_SYS,
						&v, sizeof(v))) {
					pr_info("sema-probe:   [%u] read failed\n",
						i);
					break;
				}
				pr_info("sema-probe:   [%u] 0x%08x\n", i, v);
			}
		}
	}

	probe_pending = false;
	complete(&probe_done);
}

int gsp_sema_service_probe(u64 gpu_va, u32 count)
{
	if (!svc.task)
		return -ENODEV;
	if (!count || count > 64)
		count = 8;

	init_completion(&probe_done);
	probe_va = gpu_va;
	probe_n = count;
	probe_pending = true;

	if (!wait_for_completion_timeout(&probe_done, 3 * HZ)) {
		probe_pending = false;
		return -ETIMEDOUT;
	}
	return 0;
}

/*
 * Diagnostic: run the page-table walks directly for one VA (pin/lat/map
 * bypassed), with per-level tracing. Answers "are the written page tables
 * walkable?" independently of the discovered VA->PA pair map, which is the
 * only way to tell whether the GPU page tables in vidmem actually work.
 */
static struct completion walk_probe_done;
static u64 walk_probe_va;
static bool walk_probe_pending;

static void svc_handle_walk_probe(struct nv_vgpu_device *vgpu)
{
	u64 va;
	int i;

	if (!walk_probe_pending)
		return;

	va = walk_probe_va & ~(u64)(SEMA_PAGE_SIZE - 1);
	pr_info("sema-walk-probe: va=0x%llx discovered pdb=0x%llx ap=%d entries=%u found=%u\n",
		va, svc_pd_base, svc_pd_ap, svc_pd_entries, svc_pd_found);

	for (i = 0; i < SVC_MAX_VASPACES; i++) {
		u64 addr = 0;
		int ap = SVC_APERTURE_SYS;
		int rc;

		if (!svc.vas[i].valid)
			continue;
		pr_info("sema-walk-probe: vas[%d] h=0x%x pdb=0x%llx ent=%u ap=%d\n",
			i, svc.vas[i].h_vaspace, svc.vas[i].pdb,
			svc.vas[i].entries, svc.vas[i].ap);
		rc = svc_gmmu_walk(vgpu, svc.vas[i].pdb,
				   svc.vas[i].entries, va, svc.vas[i].ap,
				   &addr, &ap, true);
		pr_info("sema-walk-probe:   rc=%d pa=0x%llx aperture=%s\n",
			rc, addr,
			ap == SVC_APERTURE_FB ? "vidmem" : "ram");
	}

	{
		u64 addr = 0;
		int ap = SVC_APERTURE_SYS;
		int rc = svc_walk_discovered(vgpu, va, &addr, &ap);

		pr_info("sema-walk-probe: discovered rc=%d pa=0x%llx aperture=%s\n",
			rc, addr,
			ap == SVC_APERTURE_FB ? "vidmem" : "ram");
	}

	walk_probe_pending = false;
	complete(&walk_probe_done);
}

int gsp_sema_service_walk_probe(u64 gpu_va)
{
	if (!svc.task)
		return -ENODEV;

	init_completion(&walk_probe_done);
	walk_probe_va = gpu_va;
	walk_probe_pending = true;

	if (!wait_for_completion_timeout(&walk_probe_done, 3 * HZ)) {
		walk_probe_pending = false;
		return -ETIMEDOUT;
	}
	return 0;
}

/*
 * Diagnostic dump of the service's channel table: GPFIFO/USERD state, the
 * pending-entry expectation and the two NvNotification slots the client polls
 * (status + info32). Runs in the service thread (guest-DMA reads need a
 * kthread context); the sysfs writer waits for completion.
 */
static struct completion chan_dump_done;
static bool chan_dump_pending;

static void svc_handle_chan_dump(struct nv_vgpu_device *vgpu)
{
	/*
	 * Snapshot buffer is static: 128 channels x ~145 bytes is an 18 KB
	 * stack frame, which overflows the 16 KB kernel stack in the
	 * function prologue and panics the host. Only the single service
	 * thread calls this function, so static is safe (same pattern as
	 * svc_pump_channels).
	 */
	static struct svc_channel local[SVC_MAX_CHANNELS];
	unsigned long flags;
	int i, n = 0;

	if (!chan_dump_pending)
		return;

	spin_lock_irqsave(&svc.chan_lock, flags);
	for (i = 0; i < SVC_MAX_CHANNELS; i++)
		if (svc.chan[i].valid && svc.chan[i].vgpu == vgpu)
			local[n++] = svc.chan[i];
	spin_unlock_irqrestore(&svc.chan_lock, flags);

	pr_info("sema-chan-dump: %d channel(s)\n", n);
	for (i = 0; i < n; i++) {
		struct svc_channel *ch = &local[i];
		u32 st0 = 0, st1 = 0, info0 = 0, info1 = 0;

		if (ch->notifier_pa) {
			svc_read_ap(vgpu, ch->notifier_pa + 14,
				    ch->notifier_as, &st0, 2);
			svc_read_ap(vgpu, ch->notifier_pa + 8,
				    ch->notifier_as, &info0, 4);
			svc_read_ap(vgpu, ch->notifier_pa + 16 + 14,
				    ch->notifier_as, &st1, 2);
			svc_read_ap(vgpu, ch->notifier_pa + 16 + 8,
				    ch->notifier_as, &info1, 4);
		}
		pr_info("sema-chan-dump: h=0x%x eng=%u gpfifo=0x%llx ent=%u userd=0x%llx as=%u ok=%d get=%u sub=%llu exp=%u rel=0x%llx crel=0x%llx notif=0x%llx as=%u slot0{info=0x%x st=0x%x} slot1{info=0x%x st=0x%x} notified=%llu\n",
			ch->h_object, ch->engine_type, ch->gpfifo_va,
			ch->gpfifo_entries, ch->userd_pa, ch->userd_as,
			ch->userd_ok, ch->last_get, ch->submissions,
			ch->expected_sem_payload, ch->last_rel_va,
			ch->counter_pa,
			ch->notifier_pa,
			ch->notifier_as, info0, st0, info1, st1,
			ch->notified);
	}

	chan_dump_pending = false;
	complete(&chan_dump_done);
}

int gsp_sema_service_dump_channels(void)
{
	if (!svc.task)
		return -ENODEV;

	init_completion(&chan_dump_done);
	chan_dump_pending = true;

	if (!wait_for_completion_timeout(&chan_dump_done, 3 * HZ)) {
		chan_dump_pending = false;
		return -ETIMEDOUT;
	}
	return 0;
}


/*
 * Debug injection: teach the service one {GPU VA -> guest PA} translation.
 * Some client mappings (user VA == GPU VA, sysmem backed) are not
 * discoverable from the structures the service scans; this lets a session
 * feed a pair that was verified from the guest and watch push execution use
 * it.
 *
 * The injection is fully asynchronous: the sysfs write only enqueues the
 * pair and returns, so a batch of mappings lands in microseconds even while
 * the service thread is deep in a scan. Timed-out single-slot injections
 * used to be cancelled (the pair was silently lost), and single-slot params
 * could not take a batch at all.
 */
#define SVC_PIN_REWIND	8
#define SVC_MAP_ADD_MAX	4096

struct svc_map_add_req {
	u64 va;
	u64 pa;
	u64 len;
	u32 ap;
};

static struct svc_map_add_req svc_map_add_q[SVC_MAP_ADD_MAX];
static u32 svc_map_add_head;	/* producer */
static u32 svc_map_add_tail;	/* consumer (service thread) */
static DEFINE_SPINLOCK(svc_map_add_lock);

/*
 * m154: does this injected-pin VA fall inside any live channel's GPFIFO ring
 * range? The ring VA translation must come from the channel's own discovery
 * path (channel object / push-buffer scan); a scanner run that happens to
 * span the ring VA is enumerating a different mapping and its translation is
 * always wrong for the ring (r153: an all-zero read consumed a ring entry
 * and wedged the client for the boot). Called on the service thread; takes
 * chan_lock like the rewind below.
 */
static bool svc_va_hits_chan_ring(u64 va)
{
	unsigned long flags;
	u32 i;
	bool hit = false;

	spin_lock_irqsave(&svc.chan_lock, flags);
	for (i = 0; i < SVC_MAX_CHANNELS; i++) {
		struct svc_channel *ch = &svc.chan[i];
		u64 lo, hi;

		if (!ch->valid || !ch->gpfifo_va || !ch->gpfifo_entries)
			continue;
		lo = ch->gpfifo_va & ~(u64)(SEMA_PAGE_SIZE - 1);
		hi = (ch->gpfifo_va +
		      (u64)ch->gpfifo_entries * 8 + SEMA_PAGE_SIZE - 1) &
		     ~(u64)(SEMA_PAGE_SIZE - 1);
		if (va >= lo && va < hi) {
			hit = true;
			break;
		}
	}
	spin_unlock_irqrestore(&svc.chan_lock, flags);
	return hit;
}

/*
 * r561: the drain is BOUNDED per call. r559 soak evidence (victory_saxpy,
 * 167 s at 100% CPU, pump alive but consuming nothing): the guest pin
 * stream flooded the injection queue (svc_handle_map_add: 1867-6101
 * callbacks suppressed per burst) and the old unbounded for(;;) drain
 * spent every service pass processing injections - the ring walk never
 * ran, no GPFIFO entry was consumed, and the client spun. The queue is
 * drained again on every pass (and from svc_gr_request / svc_run_ops), so
 * a bounded batch loses nothing; it just guarantees the ring walk gets
 * its cycles under an injection flood.
 */
#define SVC_MAP_ADD_BATCH	64u
static void svc_handle_map_add(void)
{
	unsigned long flags;
	bool rewound = false;
	u32 i;
	u32 batch = 0;

	for (;;) {
		struct svc_map_add_req req;
		u32 ap;
		u64 off;

		if (batch++ >= SVC_MAP_ADD_BATCH)
			break;
		spin_lock_irqsave(&svc_map_add_lock, flags);
		if (svc_map_add_tail == svc_map_add_head) {
			spin_unlock_irqrestore(&svc_map_add_lock, flags);
			break;
		}
		req = svc_map_add_q[svc_map_add_tail %
				    SVC_MAP_ADD_MAX];
		svc_map_add_tail++;
		spin_unlock_irqrestore(&svc_map_add_lock, flags);

		ap = req.ap ? req.ap : SVC_APERTURE_SYS;
		for (off = 0; off < (req.len ? req.len : 1);
		     off += SEMA_PAGE_SIZE) {
			u64 va = req.va + off;

			/*
			 * m154: never let an injected pin shadow a live
			 * channel's GPFIFO ring. r153: the scanner's merged
			 * CE-window run (va=0x121000000 len=0x40000, the
			 * length varies per session) covered a CE channel's
			 * ring VA 0x121010000; the injected translation took
			 * precedence in svc_ipin_lookup/read, the ring then
			 * read the guest page at 0x102e02000 - an all-zero
			 * entry was silently consumed, the pool release was
			 * never authored, and the client spun in userspace
			 * for the rest of the boot (pushes frozen). The ring
			 * pages already have their own discovery path (the
			 * channel object / push-buffer scan); a colliding
			 * injection is always the wrong translation, so drop
			 * it and leave the ring to that path.
			 */
			if (svc_va_hits_chan_ring(va)) {
				svc_ring_pin_skips++;
				if (svc_ring_pin_skips <= 8)
					pr_info("sema-svc: injected pin va=0x%llx DROPPED (live channel ring range; ring reads stay on the channel's own translation)\n",
						va);
				continue;
			}
			svc_ipin_store(va, req.pa + off, ap);
			svc_lat_store(va, req.pa + off, ap);
			/*
			 * r372 (stale-ledger corruption class): a fresh pin is the
			 * guest's newest statement of where this VA's content
			 * lives. The landing table (ledger) otherwise only moves
			 * on host writes, so a VA re-pinned to a NEW page (the
			 * guest freed the old buffer and reallocated it - CUDA
			 * reuses VA ranges across processes) kept resolving to
			 * the OLD, freed page: every later write through that
			 * ledger entry landed on memory the guest kernel had
			 * since reused (proven class: 8 zero bytes into an
			 * nv_free_system_pages page array -> guest oops at
			 * client teardown). Repair the entry only when it
			 * disagrees with the pin (a no-op otherwise, so the
			 * table is not flooded with pin pages).
			 */
			{
				u64 lpa = 0;
				u32 lap = 0;

				if (!svc_ledger_lookup(va, &lpa, &lap) &&
				    (((lpa & ~(u64)(SEMA_PAGE_SIZE - 1)) !=
				      ((req.pa + off) & ~(u64)(SEMA_PAGE_SIZE - 1))) ||
				     (u32)lap != (u32)ap)) {
					svc_ledger_pin_repairs++;
					if (svc_ledger_pin_repairs <= 32)
						pr_info("sema-ledger: PIN-REPAIR va=0x%llx old=0x%llx ap=%u -> new=0x%llx ap=%u\n",
							va,
							lpa & ~(u64)(SEMA_PAGE_SIZE - 1),
							lap,
							req.pa + off, ap);
					svc_ledger_store(va, req.pa + off, ap);
				}
			}
		}
		/*
		 * m149: bounded per-session evidence that the CE push-buffer
		 * pins arrived - the source the second session's ring entries
		 * resolve through.
		 */
		if (ap == SVC_APERTURE_SYS && req.va >= 0x120000000ULL &&
		    req.va < 0x121000000ULL && svc_cepin_log < 4) {
			svc_cepin_log++;
			pr_info("sema-svc: CE push-buffer pin va=0x%llx pa=0x%llx len=0x%llx (%u/4)\n",
				(unsigned long long)req.va,
				(unsigned long long)req.pa,
				(unsigned long long)req.len, svc_cepin_log);
		}
		rewound = true;
		if (gsp_sema_dbg)
			pr_info_ratelimited("sema-svc: injected mapping va=0x%llx -> pa=0x%llx len=0x%llx (%s)\n",
				req.va, req.pa, req.len,
				ap == SVC_APERTURE_FB ? "vidmem" : "sysmem");
	}

	/*
	 * Rewind once per drained batch, not once per mapping: a push-buffer
	 * pin injects thousands of single pages, and rewinding the channels
	 * on every one of them pinned the pump's last_get in place and
	 * re-read the same ring entries for the whole injection (observed:
	 * 3645 "submissions" with zero executed ops). A translation can be
	 * replaced after the pump consumed pushes that released through it
	 * (new client at the same VA, or a first translation that was
	 * wrong), so the batch still replays a few entries; release/fill
	 * application is forward-progress guarded, so re-executing is
	 * idempotent.
	 */
	if (rewound) {
		spin_lock_irqsave(&svc.chan_lock, flags);
		for (i = 0; i < SVC_MAX_CHANNELS; i++) {
			struct svc_channel *ch = &svc.chan[i];
			u32 get;

			if (!ch->valid || !ch->gpfifo_entries)
				continue;
			/*
			 * STALLFREE r225: a channel under the stale-replay
			 * watchdog's rewind cooldown is NOT rewound. Without
			 * this the rewind re-opened the same consumed window
			 * every batch while the producer had nothing pending,
			 * pinning last_get and re-walking stale entries
			 * forever (r225: slots 93..100 of 0x5c000059 for
			 * 42+ s). The cooldown expires on its own (bounded
			 * duty cycle) and is cleared by new work, so a
			 * translation landing later can still retry.
			 */
			if (ch->wd_rewind_off_until &&
			    time_before(jiffies, ch->wd_rewind_off_until))
				continue;
			/*
			 * Clamp the rewind at 0: wrapping below zero (get=0 ->
			 * entries - N) makes the pump read ring slots past the
			 * producer that hold stale entries, so replay only
			 * recently consumed slots or from the start of the
			 * ring, never around the wrap.
			 */
			get = ch->last_get;
			ch->last_get = (get >= SVC_PIN_REWIND) ?
				get - SVC_PIN_REWIND : 0;
		}
		spin_unlock_irqrestore(&svc.chan_lock, flags);

		/*
		 * Releases that missed translation before this injection may
		 * be applicable now: keep the fast full-RAM sweep armed for a
		 * few seconds so they land without waiting for an unrelated
		 * stall.
		 */
		svc.fast_force_until = jiffies + 10 * HZ;
	}
}

int gsp_sema_service_add_map(u64 gpu_va, u64 pa, u64 len, u32 ap)
{
	unsigned long flags;
	u32 next;

	if (!svc.task)
		return -ENODEV;

	if (len > (64ULL << 20) || ap > SVC_APERTURE_FB)
		return -EINVAL;

	spin_lock_irqsave(&svc_map_add_lock, flags);
	next = svc_map_add_head + 1;
	if (next - svc_map_add_tail > SVC_MAP_ADD_MAX) {
		spin_unlock_irqrestore(&svc_map_add_lock, flags);
		return -ENOSPC;
	}
	svc_map_add_q[svc_map_add_head % SVC_MAP_ADD_MAX].va = gpu_va;
	svc_map_add_q[svc_map_add_head % SVC_MAP_ADD_MAX].pa = pa;
	svc_map_add_q[svc_map_add_head % SVC_MAP_ADD_MAX].len = len;
	svc_map_add_q[svc_map_add_head % SVC_MAP_ADD_MAX].ap = ap;
	svc_map_add_head = next;
	spin_unlock_irqrestore(&svc_map_add_lock, flags);

	/*
	 * Drain now: the client's context-init deadline is a couple of
	 * seconds and the service loop may be in a long pump/discovery pass,
	 * so an injection that waits for the next loop iteration can land
	 * after the client already gave up.
	 */
	if (svc.task)
		wake_up_process(svc.task);
	return 0;
}

/*
 * Dump a range of the emulated vidmem (BAR1 shadow) into the kernel log.
 * Debug aid for the CE data path: verifies whether a decoded fill/copy
 * actually landed where the CE operand said it should.
 */
int gsp_sema_service_dump_vidmem(u64 addr, u64 len)
{
	struct nv_vgpu_device *vgpu = NULL;
	struct nv_vgpu_device *d;
	u8 *base;

	if (!len || len > 4096)
		return -EINVAL;

	mutex_lock(&nv_vgpu_driver.lock);
	list_for_each_entry(d, &nv_vgpu_driver.devices, list) {
		if (atomic_read(&d->vfio_dev_open_count) > 0) {
			vgpu = d;
			break;
		}
	}
	mutex_unlock(&nv_vgpu_driver.lock);
	if (!vgpu)
		return -ENODEV;

	base = vgpu->bars[1].vaddr;
	if (!base || addr + len > svc_fb_shadow_size(vgpu))
		return -EINVAL;

	pr_info("sema-vidmem: dump addr=0x%llx len=%llu\n",
		(unsigned long long)addr, (unsigned long long)len);
	print_hex_dump(KERN_INFO, "sema-vidmem: ", DUMP_PREFIX_OFFSET,
		       16, 1, base + addr, (size_t)len, false);
	return 0;
}

/*
 * Search the whole emulated vidmem for an 8-byte pattern and log where it
 * lands. The CE data-path ground truth: after a copy that should have
 * written `pattern`, either it is somewhere or it never arrived.
 */
int gsp_sema_service_find_vidmem(u64 pattern, u64 max_hits)
{
	struct nv_vgpu_device *vgpu = NULL;
	struct nv_vgpu_device *d;
	u8 *base;
	u64 off, size, hits = 0;

	mutex_lock(&nv_vgpu_driver.lock);
	list_for_each_entry(d, &nv_vgpu_driver.devices, list) {
		if (atomic_read(&d->vfio_dev_open_count) > 0) {
			vgpu = d;
			break;
		}
	}
	mutex_unlock(&nv_vgpu_driver.lock);
	if (!vgpu)
		return -ENODEV;

	base = vgpu->bars[1].vaddr;
	size = svc_fb_shadow_size(vgpu);
	if (!base)
		return -EINVAL;
	if (!max_hits)
		max_hits = 16;

	for (off = 0; off + 8 <= size; off += 8) {
		u64 v;

		memcpy(&v, base + off, 8);
		if (v != pattern)
			continue;
		pr_info("sema-vidmem: found 0x%llx at 0x%llx\n",
			(unsigned long long)pattern, (unsigned long long)off);
		if (++hits >= max_hits) {
			pr_info("sema-vidmem: stopping after %llu hits\n",
				(unsigned long long)hits);
			break;
		}
	}
	pr_info("sema-vidmem: search 0x%llx done, %llu hit(s)\n",
		(unsigned long long)pattern, (unsigned long long)hits);
	return 0;
}

/*
 * Register a channel's GPU completion counter (guest PA of the u32 the GPU
 * would advance as pushes complete). Called from the sema_counter debug
 * parameter; plain state update, so it runs in the caller's context.
 */
int gsp_sema_service_counter_add(u32 h_object, u64 pa)
{
	unsigned long flags;
	int i, ret = -ENOENT;

	if (!svc.task)
		return -ENODEV;
	/* The counter is a u32: require a 4-byte aligned guest PA. */
	if (!h_object || !pa || (pa & 0x3) || pa >= SEMA_PA_MAX)
		return -EINVAL;

	spin_lock_irqsave(&svc.chan_lock, flags);
	for (i = 0; i < SVC_MAX_CHANNELS; i++) {
		if (svc.chan[i].valid &&
		    svc.chan[i].h_object == h_object) {
			svc.chan[i].counter_pa = pa;
			svc.chan[i].counter_last = 0;
			ret = 0;
			break;
		}
	}
	spin_unlock_irqrestore(&svc.chan_lock, flags);

	if (!ret)
		pr_info("sema-svc: channel 0x%x completion counter registered pa=0x%llx\n",
			h_object, pa);
	else
		pr_warn_ratelimited("sema-svc: counter add: channel 0x%x not found\n",
				    h_object);
	return ret;
}

/*
 * Register the guest PMA scrubber's channel-buffer words. Called from the
 * sema_scrubbuf_add debug parameter with the PAs the guest scanner resolved
 * (vmallocinfo vmap area + kcore page-table walk). fin_pa is the finish
 * payload the guest's scrub wait polls; hsem_pa is the channel's host
 * semaphore (channelWaitForFreeEntry polls it). Plain state update.
 *
 * Dual-guest: the words are written through a specific guest's address space
 * (see svc_scrub_pass), so the registration binds to the FIRST open mdev -
 * the same single-guest convention the scanner tooling follows (it tracks
 * one client). Refused with no open mdev rather than parked globally.
 */
int gsp_sema_service_scrubbuf_add(u64 fin_pa, u64 hsem_pa)
{
	struct nv_vgpu_device *vgpu = NULL;
	struct nv_vgpu_device *d;
	struct svc_scrub *s;

	if (!svc.task)
		return -ENODEV;
	/* Both words are u32: require 4-byte alignment and a RAM-shaped PA. */
	if (!fin_pa || (fin_pa & 0x3) || fin_pa >= SEMA_PA_MAX)
		return -EINVAL;
	if (!hsem_pa || (hsem_pa & 0x3) || hsem_pa >= SEMA_PA_MAX)
		return -EINVAL;

	mutex_lock(&nv_vgpu_driver.lock);
	list_for_each_entry(d, &nv_vgpu_driver.devices, list) {
		if (atomic_read(&d->vfio_dev_open_count) > 0) {
			vgpu = d;
			break;
		}
	}
	mutex_unlock(&nv_vgpu_driver.lock);
	if (!vgpu) {
		pr_warn_ratelimited("sema-svc: scrubber buffer registration ignored: no open mdev to bind it to\n");
		return -ENODEV;
	}
	s = svc_scrub_get(vgpu, true);
	if (!s)
		return -ENOSPC;

	s->fin_pa = fin_pa;
	s->hsem_pa = hsem_pa;
	s->pa_ok = true;
	s->pa_gen++;
	pr_info("sema-svc: scrubber buffer registered fin_pa=0x%llx hsem_pa=0x%llx (gen %u)\n",
		fin_pa, hsem_pa, s->pa_gen);
	return 0;
}

/*
 * Author the CeUtils scrubber channel's progress once per service pass.
 *
 * The physical CE would advance, per completed scrub block, the channel's
 * finish payload (channel buffer + 0x6c004) and write the channel's host
 * semaphore as it consumes GPFIFO entries. Nothing in this emulation does,
 * so the guest PMA's scrub wait (scrubCheckAndWaitForSize) freezes from the
 * third CUDA session on. This pass closes that loop from the channel's own
 * USERD GPPut (which the guest driver writes before every submit):
 *
 *   submitted = number of scrub blocks submitted (GPPut is end-exclusive
 *   and counts submissions until the ring wraps; track the wrap ourselves),
 *   then author USERD GP_GET = put (consumed), host sema = put and finish
 *   payload = submitted. Forward-only, idempotent, retried every pass so a
 *   late scanner registration (or a post-flush reset) heals by itself.
 *
 * The scrub work itself is not executed (no shadow memsets): the guest
 * only needs the progress to proceed. Executing the memsets requires
 * decoding the channel's pushes, which the scanner can later provide pins
 * for; correctness impact is limited to stale data in pages the guest
 * believes scrubbed.
 */
static void svc_scrub_pass(struct nv_vgpu_device *vgpu)
{
	struct svc_scrub *s = svc_scrub_get(vgpu, false);
	u32 put = 0;
	u64 delta;

	if (!s || !s->userd_ok || !s->pa_ok || !s->entries)
		return;
	if (svc_read_ap(vgpu, s->userd_pa + SVC_USERD_GP_PUT, s->userd_as,
			&put, sizeof(put))) {
		/* Retry through the alternate aperture (as registration did). */
		if (svc_read_ap(vgpu, s->userd_pa + SVC_USERD_GP_PUT,
				s->userd_as == SVC_APERTURE_FB ?
				SVC_APERTURE_SYS : SVC_APERTURE_FB,
				&put, sizeof(put)))
			return;
	}
	if (put >= s->entries)
		return;		/* junk translation; retry next pass */

	if (!s->seeded) {
		s->seeded = true;
		s->put_last = put;
		/* GPPut = (lastSubmittedEntry + 1) % entries: the submission
		 * count until the ring wraps. Seeding from it adopts any
		 * pre-host scrub work (the boot session's scrubbers). */
		s->submitted = put;
	} else if (put != s->put_last) {
		delta = (put + s->entries - s->put_last) % s->entries;
		if (!delta)
			delta = s->entries;	/* exact wrap */
		s->submitted += delta;
		s->put_last = put;
	} else if (s->submitted == s->authored) {
		return;		/* nothing new; no guest writes */
	}

	if (s->log_budget < 64) {
		s->log_budget++;
		pr_info("sema-svc: scrub author put=%u submitted=%llu fin_pa=0x%llx\n",
			put, s->submitted, s->fin_pa);
	}

	/*
	 * Author (forward-only). The USERD GP_GET and host-sema writes mark
	 * the submissions consumed; the finish write releases the scrub
	 * wait. Written only when GP_PUT advanced (or on the seeding pass),
	 * so the per-pass cost is zero while the scrubber idles.
	 */
	svc_write_ap(vgpu, s->userd_pa + SVC_USERD_GP_GET, s->userd_as,
		     &put, sizeof(put));
	svc_write_ap(vgpu, s->hsem_pa, SVC_APERTURE_SYS, &put, sizeof(put));
	{
		u32 fin = (u32)s->submitted;

		svc_write_ap(vgpu, s->fin_pa, SVC_APERTURE_SYS, &fin,
			     sizeof(fin));
	}
	s->authored = s->submitted;
}

/*
 * r539: init-stall watchdog. The r530-r538 stall boots all share one shape:
 * the pump keeps looping (rebuilds, pending retries) but the entry loop stops
 * consuming anything, a client spins at DEVICE (uvm channel_pool_add ->
 * uvm_push_end_and_wait) and every counter the guest waits on is frozen. The
 * historical evidence for that state was spread over many bounded logs; this
 * dump collects the whole stall state in one place when the entry loop makes
 * no progress for SVC_STALL_WATCH_MS while withheld work exists. Bounded:
 * SVC_STALL_WATCH_DUMPS per boot, one per re-armed window.
 */
#define SVC_STALL_WATCH_MS	20000u
#define SVC_STALL_WATCH_DUMPS	4u

static unsigned long svc_stall_watch_last;
static u64 svc_stall_watch_done;
static u32 svc_stall_watch_dumps;

/*
 * r563: stall-watchdog self-heal. The r562 STALL-DUMP shape (pump alive,
 * no entry consumed for 20 s, held/opdef counters frozen) has been closed
 * one hole at a time (r548..r558), but every remaining interaction hole
 * has the same end state: some hold condition keeps winning and the walk
 * breaks on the same entry forever. When the watchdog fires, arm a small
 * budget of forced consumes: the next hold decisions that would otherwise
 * park an entry are bypassed, the entry is consumed with its withheld
 * releases applied forward-only (and the GR QMD completion authored by the
 * existing tail), and the client's wait advances. Bounded by the dump
 * cadence (<= 4 per boot) and by the budget (4 hold bypasses per arming),
 * so a healthy boot never sees it and a stalled one cannot livelock.
 */
static u32 svc_force_consume;

static inline bool svc_hold_bypass(void)
{
	if (!svc_force_consume)
		return false;
	svc_force_consume--;
	pr_info_ratelimited("vgsp-sema: STALL-HEAL: hold bypassed (forced consume, budget left %u)\n",
			    svc_force_consume);
	return true;
}

static void svc_stall_watch_dump(void)
{
	u32 i;

	pr_err("vgsp-sema: STALL-DUMP #%u: no GPFIFO entry consumed for %us (done=%llu held=%llu opdef=%llu/%llu/%llu pending=%u starved=%llu)\n",
	       svc_stall_watch_dumps, SVC_STALL_WATCH_MS / 1000u,
	       svc.gpfifo_entries_done, svc.gpfifo_held,
	       svc.opdef_held, svc.opdef_applied, svc.opdef_expired,
	       svc_pending_n, svc.gpfifo_starved);
	for (i = 0; i < svc_pending_n && i < 16; i++)
		pr_err("vgsp-sema: STALL-DUMP pending[%u] h=0x%x va=0x%llx pay=%u op=%u tries=%u\n",
		       i, svc_pending[i].h, svc_pending[i].va,
		       svc_pending[i].payload, svc_pending[i].op,
		       svc_pending[i].tries);
	for (i = 0; i < SVC_OPDEF_SLOTS; i++) {
		struct svc_opdef_ent *e = &svc_opdef[i];

		if (!e->active)
			continue;
		pr_err("vgsp-sema: STALL-DUMP opdef[%u] h=0x%x entry=%u n=%u age_ms=%u first_va=0x%llx pay=%u\n",
		       i, e->h_object, e->entry_idx, (unsigned)e->n,
		       jiffies_to_msecs(jiffies - e->since),
		       e->n ? e->rel[0].va : 0ull,
		       e->n ? e->rel[0].payload : 0u);
	}
	for (i = 0; i < svc_pool_boot_n; i++) {
		struct svc_pool_boot_pa *b = &svc_pool_boot[i];

		if (!b->va_page)
			continue;
		pr_err("vgsp-sema: STALL-DUMP pool[%u] va=0x%llx pa=0x%llx ap=%d pa2=0x%llx ap2=%d age_ms=%u\n",
		       i, b->va_page, b->pa_page, b->ap, b->pa2_page,
		       b->ap2, jiffies_to_msecs(jiffies - b->seen));
	}
	pr_err("vgsp-sema: STALL-DUMP pool_dual=%llu alt=%llu conflicts=%u residue=%llu\n",
	       svc.pool_dual_applied, svc.pool_alt_applied,
	       svc_pool_boot_conflicts, svc.pool_residue);
}

static void svc_stall_watch_check(void)
{
	if (svc.gpfifo_entries_done != svc_stall_watch_done) {
		svc_stall_watch_done = svc.gpfifo_entries_done;
		svc_stall_watch_last = jiffies;
		return;
	}
	if (!svc_stall_watch_last)
		svc_stall_watch_last = jiffies;
	if (!time_after(jiffies, svc_stall_watch_last +
			msecs_to_jiffies(SVC_STALL_WATCH_MS)))
		return;
	svc_stall_watch_last = jiffies;	/* re-arm the window */
	if (svc_stall_watch_dumps >= SVC_STALL_WATCH_DUMPS)
		return;
	/*
	 * r563c: gate on ACTIVE withheld work, not on the cumulative counters.
	 * r566 evidence: the dump fired four times with done=8929 and
	 * opdef=215/7/5 frozen - but the ring was EMPTY (every channel
	 * last_get == put: the clients were simply waiting and no entry was
	 * pending), and the forced flush had nothing to deliver. `opdef_held`
	 * is a lifetime counter (215 holds applied/expired long ago), not
	 * proof of a current hold. A real stall has either a pending
	 * translation (svc_pending_n) or an ACTIVE opdef slot with releases
	 * recorded (e->active && e->n) - only then is there something the
	 * pump is withholding.
	 */
	{
		bool work = svc_pending_n != 0;
		u32 wi;

		for (wi = 0; wi < SVC_OPDEF_SLOTS && !work; wi++)
			if (svc_opdef[wi].active && svc_opdef[wi].n)
				work = true;
		if (!work)
			return;
	}
	svc_stall_watch_dumps++;
	svc_stall_watch_dump();
	/*
	 * r563: self-heal after the dump. The r564 boot showed the force
	 * budget alone is not enough: the walk broke BEFORE the instrumented
	 * hold sites (no STALL-HEAL lines while held=727 climbed), so clear
	 * the state blockers every break site consults, and force-deliver
	 * the withheld opdef slots:
	 *  - per channel: the cheap-wait unread window (its break at the
	 *    loop top) and the GR hold/nocap indices;
	 *  - the opdef slots: deliver forward-only and mark delivered, so
	 *    the next decode cannot re-hold (the same edge the 3 s bound
	 *    would run);
	 *  - the force-consume budget stays as the belt for the hold sites.
	 */
	svc_opdef_force_flush();
	{
		unsigned long flags;
		u32 c;

		spin_lock_irqsave(&svc.chan_lock, flags);
		for (c = 0; c < SVC_MAX_CHANNELS; c++) {
			struct svc_channel *ch = &svc.chan[c];

			if (!ch->valid)
				continue;
			ch->unread_va = 0;
			ch->unread_until = 0;
			ch->gr_hold_idx = ~0u;
			ch->gr_hold_until = 0;
			ch->gr_nocap_idx = ~0u;
			ch->gr_nocap_va = 0;
		}
		spin_unlock_irqrestore(&svc.chan_lock, flags);
	}
	pr_err("vgsp-sema: STALL-HEAL: forced opdef flush + walk-state clear (dumps=%u)\n",
	       svc_stall_watch_dumps);
	svc_force_consume = 4;
}

static int svc_thread(void *arg)
{
	struct nv_vgpu_device *vgpus[SVC_MAX_GUESTS];
	struct nv_vgpu_device *vgpu;
	int n_vgpus, g;

	pr_info("sema-svc: thread started\n");

	while (!kthread_should_stop() && !svc.stop) {
		bool pumped = false;

		/*
		 * ISSUE-0002: a session-end flush runs here, on the only
		 * writer of the discovery state, before any pass of this
		 * iteration; the next session's first channel waits for this
		 * completion before it registers (channel_add), so the flush
		 * can never execute after that session's state exists.
		 */
		if (READ_ONCE(svc_sess_flush)) {
			svc_sess_flush = 0;
			svc_session_flush();
			complete_all(&svc_sess_flush_done);
		}

		/*
		 * m177: a guest RM (re)load means a new guest boot: wipe the
		 * boot-scoped discovery state here, on the thread that owns
		 * it. Raised by gsp_sema_service_guest_reset().
		 */
		if (READ_ONCE(svc_guest_reset_req)) {
			svc_guest_reset_req = 0;
			svc_guest_reset_wipe();
		}

		/*
		 * STALL FIX (r189): expire withheld release sets whose entry
		 * stopped being re-decoded (the deadline flush is only
		 * reachable from the entry path). Forward-only delivery to a
		 * live owner; counted LOSS otherwise. Cheap: 8 slots.
		 */
		svc_opdef_expire_sweep();

		/*
		 * Service EVERY open mdev each pass, in list order. With one
		 * mdev this is exactly the historical single-vgpu pass; with
		 * two, both guests get a pump turn per iteration (hardware
		 * forwarding stays serialized by the single-inflight slot; see
		 * the forwarding section). The list walk is the historical
		 * bounded scan under nv_vgpu_driver.lock.
		 */
		n_vgpus = 0;
		mutex_lock(&nv_vgpu_driver.lock);
		{
			struct nv_vgpu_device *d;

			list_for_each_entry(d, &nv_vgpu_driver.devices, list) {
				if (atomic_read(&d->vfio_dev_open_count) > 0 &&
				    n_vgpus < SVC_MAX_GUESTS)
					vgpus[n_vgpus++] = d;
			}
		}
		mutex_unlock(&nv_vgpu_driver.lock);

		if (!n_vgpus) {
			msleep(500);
			continue;
		}

		/* Host-injection queue drain: once per pass, not per guest. */
		svc_handle_map_add();

		for (g = 0; g < n_vgpus; g++) {
			struct svc_guest_sess *sess;
			u64 done_before;

			vgpu = vgpus[g];
			svc_handle_probe(vgpu);
			svc_handle_walk_probe(vgpu);
			svc_handle_chan_dump(vgpu);
			svc_scrub_pass(vgpu);

			/*
			 * Per-guest rebuild freshness: the discovery map is
			 * still shared between guests (staged G4), but each
			 * guest's RAM must be scanned on its own clock, or the
			 * first guest's 10 s tick would starve the second
			 * guest of rebuilds. The freshness stamp is the one
			 * svc_rebuild() publishes (svc.last_build).
			 */
			sess = svc_guest_get(vgpu, true);
			if (svc_sess_flush || !svc.direct_base ||
			    !sess ||
			    time_after(jiffies,
				       (unsigned long)(sess->last_build +
						       10 * HZ))) {
				svc_rebuild(vgpu);
				if (sess)
					sess->last_build = svc.last_build;
			}

			/*
			 * r537: bounded fallback for a parked VAS candidate
			 * whose content-verified ring walk never anchored
			 * (see svc_vas_candidates_age_out).
			 */
			svc_vas_candidates_age_out(vgpu);

			/*
			 * Channel-driven execution: notice submissions as they
			 * are made and run the pushed work immediately, so the
			 * guest's UVM progress waits complete in milliseconds
			 * rather than in the time it takes the fallback scan
			 * to find the push. A doorbell token means a channel
			 * was just scheduled; run everything now.
			 */
			done_before = svc.gpfifo_entries_done;
			svc.doorbell_pending = false;
			svc_pump_channels(vgpu);
			if (svc.gpfifo_entries_done != done_before)
				pumped = true;

			/*
			 * Host CUDA bridge: marshal one queued launch into a
			 * daemon job and resolve completions. Inert until a
			 * launch is seen.
			 */
			gsp_cuda_bridge_service(vgpu);

			/*
			 * Releases whose target VA was not translatable when
			 * the scan saw them: retry every pass, so a pin or a
			 * learned pair applies them immediately instead of on
			 * the next full sweep.
			 */
			svc_apply_pending(vgpu);

			/*
			 * A fresh VA->PA injection changes which releases are
			 * applicable: run the fast sliced sweep while the
			 * forced window is open (the pump's stall path also
			 * uses it).
			 */
			if (time_before(jiffies,
					(unsigned long)svc.fast_force_until))
				svc_apply_sweep_slice(vgpu);
		}

		/* r539: one stall dump when the entry loop stops progressing. */
		svc_stall_watch_check();

		/*
		 * While the pump is making progress the client is streaming
		 * pushes and waiting on their releases: loop tightly and skip
		 * the discovery/sweep passes, which otherwise dominate the
		 * pass period (the pump cadence is what the client's context
		 * init deadline sees). Scans resume the first pass without
		 * progress. (With two guests, any guest's progress keeps the
		 * loop tight; the next iteration pumps both.)
		 */
		/*
		 * r580: the completion hint must also run while the pump is
		 * making progress - the fast path below skips it, and a
		 * completion burst saturates the event burst budget and drops
		 * wake-ups (r579 boot: events_dropped=724; the sentinel
		 * "no postable event (events_n=8 dropped=724)" repeated every
		 * 0.5 s). A client that starts waiting mid-burst needs the
		 * 0.5 s re-post even under load; the per-event dedup keeps the
		 * extra volume bounded.
		 */
		for (g = 0; g < n_vgpus; g++) {
			vgpu = vgpus[g];
			if (time_before(jiffies,
					(unsigned long)svc.post_hint_until) &&
			    time_after(jiffies,
				       (unsigned long)svc.last_hint + HZ / 2)) {
				int rc;

				svc.last_hint = jiffies;
				rc = gsp_rm_post_all_events(vgpu);
				if (gsp_sema_dbg)
					pr_info_ratelimited("sema-svc: completion hint rc=%d\n",
							    rc);
			}
		}

		if (pumped) {
			msleep(1);
			continue;
		}

		for (g = 0; g < n_vgpus; g++) {
			vgpu = vgpus[g];

			/*
			 * Push-buffer base discovery: a chunked walk of guest
			 * RAM finds the pages whose first push names a
			 */
			svc_pb_discover(vgpu);

			/*
			 * r580: the completion hint was hoisted above the
			 * pumped fast path (it must run under load too); it is
			 * not repeated here.
			 */

			/*
			 * Fast path for the pushes themselves: every mapped
			 * page is a candidate pushbuffer page, and there are
			 * far fewer of those than there are pages of guest
			 * RAM.
			 */
			if (svc.direct_base && svc.map_n)
				svc_apply_mapped(vgpu);

			/*
			 * Rolling RAM scan: the pushbuffers of some clients
			 * are not covered by the VA map, so sweep guest RAM in
			 * bounded windows in parallel with the targeted pass.
			 * Work per pass is fixed, which keeps the emulation
			 * responsive while a full sweep completes every few
			 * seconds.
			 */
			svc_apply_pushes(vgpu);

			/*
			 * Deferred readability probes for faked CE pushes
			 * (observation only; see svc_retry_poll).
			 */
			svc_retry_poll(vgpu);
		}

		msleep(10);
	}

	/*
	 * P6b wave 1.5: never strand a held entry on the stop path - apply
	 * whatever is still held (best-effort, service thread) before exit.
	 * The backend is going away, so the hold's hardware outcome can no
	 * longer gate the guest release.
	 */
	if (svc_fwd_hold.active) {
		struct nv_vgpu_device *d, *found = NULL;

		mutex_lock(&nv_vgpu_driver.lock);
		list_for_each_entry(d, &nv_vgpu_driver.devices, list) {
			if (atomic_read(&d->vfio_dev_open_count) > 0) {
				found = d;
				break;
			}
		}
		mutex_unlock(&nv_vgpu_driver.lock);
		svc_fwd_hold_stop_flush(found);
	}

	pr_info("sema-svc: thread stopping (pairs=%llu releases_seen=%llu applied=%llu map=%u)\n",
		svc.pairs_seen, svc.releases_seen, svc.releases_applied, svc.map_n);
	complete(&svc.stopped);
	return 0;
}

/*
 * Work-submission doorbell (NV_VIRTUAL_FUNCTION_DOORBELL, token at bits 11:0
 * VECTOR / 22:16 RUNLIST_ID). The guest channel pokes the token after it has
 * written the puller GPFIFO entry, so a pending token means "run this
 * channel's entries now". Called from the VFIO write path (atomic context):
 * record the token and let the service thread do the work.
 */
void gsp_sema_service_doorbell(u32 token)
{
	svc.doorbell_token = token;
	svc.doorbell_count++;
	svc.doorbell_pending = true;

	/*
	 * Wake the service thread: a doorbell means a channel just became
	 * runnable, and the loop's rolling scans can otherwise delay the pump
	 * by the whole pass period. This is called from the VFIO write path
	 * (atomic context), where wake_up_process is allowed.
	 */
	if (svc.task)
		wake_up_process(svc.task);

	if (gsp_sema_dbg && svc.doorbell_log < 64) {
		pr_info("sema-svc: doorbell token=0x%x runlist=%u vector=%u (count=%llu)\n",
			token, (token >> 16) & 0x7f, token & 0xfff,
			svc.doorbell_count);
		svc.doorbell_log++;
	}
}

int gsp_sema_service_start(void)
{
	if (svc.task)
		return 0;
	svc.stop = false;
	init_completion(&svc.stopped);
	init_completion(&svc_sess_flush_done);
	spin_lock_init(&svc.chan_lock);
	spin_lock_init(&svc.vas_lock);
	/*
	 * The P5 shadow workqueue is created lazily by svc_fwd_request() only
	 * while gsp_phys_work_forward is enabled; the software path needs no
	 * workqueue at all.
	 */
	svc.task = kthread_run(svc_thread, NULL, "gsp-sema-svc");
	if (IS_ERR(svc.task)) {
		int ret = PTR_ERR(svc.task);

		svc.task = NULL;
		return ret;
	}
	if (gsp_cuda_bridge_init())
		pr_warn("sema-svc: cuda bridge debugfs unavailable\n");
	return 0;
}

/*
 * Stop the service thread without kthread_stop(): the thread can also end on
 * its own if it ever faults, and joining a task that is already gone faults in
 * the caller (which wedges the whole module). The completion tells us the
 * thread function has returned, whatever ended it. The shadow work item is
 * cancelled after the thread stops (so no new request can be queued) and
 * before the workqueue is destroyed; the submit's own poll is bounded to
 * 200 ms, so this wait is bounded.
 */
void gsp_sema_service_stop(void)
{
	if (svc.task) {
		svc.stop = true;
		if (!wait_for_completion_timeout(&svc.stopped, 5 * HZ))
			pr_err("sema-svc: thread did not stop within 5s\n");
		svc.task = NULL;
	}
	/*
	 * A work item canceled before it ran never cleared INFLIGHT; clear
	 * it here so the next session is not refused by a stranded bit.
	 */
	if (cancel_work_sync(&svc_fwd_work)) {
		clear_bit_unlock(SVC_FWD_INFLIGHT, &svc_fwd_state);
		svc_fwd_req.hw_rc = -ECANCELED;
		smp_store_release(&svc_fwd_req.done, true);
	}
	if (svc_fwd_wq) {
		destroy_workqueue(svc_fwd_wq);
		svc_fwd_wq = NULL;
	}
	/* Thread is gone: release the bridge's pending jobs and debugfs files. */
	gsp_cuda_bridge_fini();
	/* A fresh session must not inherit shadowed bytes from the last one. */
	svc_vas_free_all();
}

/*
 * Release every piece of service state owned by one mdev (dual-guest goal
 * 1.0). Called from the mdev cleanup path after that mdev's emulation thread
 * stopped and before its struct can be freed:
 *  - quiesce forwarding so no in-flight work item can still be reading the
 *    request's vgpu, and abort a release hold that names it;
 *  - drop any hold that survives (a request that never queued leaves no work
 *    item to clear it) BEFORE the device can go away - resolution would
 *    dereference it;
 *  - drop the guest's channels; request the global session flush only when no
 *    guest has live channels left (the discovery tables are still shared;
 *    staged G4);
 *  - drop the guest's held-operand release slots (its waiters are gone);
 *  - free the per-guest session and scrubber records so the vgpu pointer can
 *    never match a newly allocated device.
 */
void gsp_sema_service_vgpu_cleanup(struct nv_vgpu_device *vgpu)
{
	unsigned long flags;
	int i;

	if (!vgpu)
		return;

	/*
	 * The forward work item runs on its own kthread and may be using the
	 * request's vgpu; quiesce waits for it (bounded by the submit's
	 * 200 ms poll cap) and aborts an active hold. Resume afterwards so the
	 * other guests keep forwarding.
	 */
	gsp_sema_service_work_quiesce();
	if (READ_ONCE(svc_fwd_hold.active) && svc_fwd_hold.vgpu == vgpu)
		WRITE_ONCE(svc_fwd_hold.aborted, true);
	gsp_sema_service_work_resume();

	if (READ_ONCE(svc_fwd_hold.active) && svc_fwd_hold.vgpu == vgpu) {
		/*
		 * Pure state clear (never a resolution through the vanishing
		 * device): the releases belong to a guest that is gone.
		 */
		svc.fwd_hold_canceled++;
		svc_fwd_hold_clear();
	}

	spin_lock_irqsave(&svc.chan_lock, flags);
	for (i = 0; i < SVC_MAX_CHANNELS; i++) {
		struct svc_channel *ch = &svc.chan[i];

		if (!ch->valid || ch->vgpu != vgpu)
			continue;
		pr_info("sema-svc: channel 0x%x dropped (mdev cleanup; submissions=%llu)\n",
			ch->h_object, ch->submissions);
		memset(ch, 0, sizeof(*ch));
	}
	if (svc_sess_active) {
		struct svc_guest_sess *sess = svc_guest_get(vgpu, false);
		bool any = false;

		for (i = 0; i < SVC_MAX_CHANNELS; i++)
			if (svc.chan[i].valid) {
				any = true;
				break;
			}
		if (sess)
			sess->active = false;
		if (!any) {
			svc_sess_active = 0;
			svc_sess_flush = 1;
		}
	}
	spin_unlock_irqrestore(&svc.chan_lock, flags);

	/* Held-operand release slots of this guest cannot be delivered. */
	for (i = 0; i < SVC_OPDEF_SLOTS; i++)
		if (svc_opdef[i].active && svc_opdef[i].vgpu == vgpu)
			svc_opdef_clear(&svc_opdef[i], SVC_OPDEF_CLR_STOP);

	/* Free the per-guest session and scrubber records. */
	spin_lock_irqsave(&svc_guest_lock, flags);
	for (i = 0; i < SVC_MAX_GUESTS; i++)
		if (svc_guests[i].vgpu == vgpu)
			memset(&svc_guests[i], 0, sizeof(svc_guests[i]));
	spin_unlock_irqrestore(&svc_guest_lock, flags);
	for (i = 0; i < SVC_MAX_GUESTS; i++)
		if (svc_scrubs[i].vgpu == vgpu)
			memset(&svc_scrubs[i], 0, sizeof(svc_scrubs[i]));

	if (svc_sess_flush && svc.task)
		wake_up_process(svc.task);
}

/* ------------------------------------------------------------------ */
/* host CUDA bridge exports (gsp_cuda_bridge.c)                        */
/* ------------------------------------------------------------------ */

/*
 * Page-wise GPU-VA read for the bridge: a page the VA shadow already holds
 * is served from it, otherwise resolve through the same trusted sources
 * every operand read uses (pins, learned cache, discovered map, published
 * page directories, targeted rm_mem resolve) and read through the aperture
 * the VA maps to (vidmem shadow vs guest RAM via vfio_dma_rw).
 */
int gsp_sema_service_va_read(struct nv_vgpu_device *vgpu, u64 va, void *buf,
			     size_t len)
{
	u8 *p = buf;

	while (len) {
		size_t chunk = min_t(size_t, len,
				     SEMA_PAGE_SIZE -
				     (va & (SEMA_PAGE_SIZE - 1)));
		u64 addr = 0;
		int ap = SVC_APERTURE_SYS;

		if (svc_vas_has(va)) {
			if (svc_vas_read(va, p, chunk))
				return -EIO;
		} else {
			if (svc_io_resolve(vgpu, va, &addr, &ap))
				return -ENOENT;
			if (svc_read_ap(vgpu, addr, svc_ap_of(ap), p, chunk))
				return -EIO;
		}
		p += chunk;
		va += chunk;
		len -= chunk;
	}
	return 0;
}

/*
 * Page-wise GPU-VA write for the bridge. The bytes always land in the VA
 * shadow (so shadow-served reads and a later flush are consistent), and
 * additionally write through the translation when one exists: the guest's
 * read-back of a delivered buffer may be a CPU read of a guest page the
 * translation names, not an emulated copy, so shadow-only delivery is not
 * enough.
 */
int gsp_sema_service_va_write(struct nv_vgpu_device *vgpu, u64 va,
			      const void *buf, size_t len)
{
	const u8 *p = buf;

	while (len) {
		size_t chunk = min_t(size_t, len,
				     SEMA_PAGE_SIZE -
				     (va & (SEMA_PAGE_SIZE - 1)));
		u64 addr = 0;
		int ap = SVC_APERTURE_SYS;

		if (svc_vas_write(va, p, chunk))
			return -ENOMEM;
		if (!svc_io_resolve(vgpu, va, &addr, &ap)) {
			if (svc_write_ap(vgpu, addr, svc_ap_of(ap),
					 (void *)p, chunk))
				return -EIO;
			if (!svc.vas_flushed) {
				svc.vas_flushed = 1;
				pr_info("sema-vas: bridge write flushed through translation va=0x%llx pa=0x%llx ap=%s\n",
					va, addr,
					svc_ap_of(ap) == SVC_APERTURE_FB ?
					"vidmem" : "ram");
			}
		} else {
			svc.vas_shadowed++;
		}
		p += chunk;
		va += chunk;
		len -= chunk;
	}
	return 0;
}

/*
 * Translation-only view for the bridge: is there a PA for this VA right now,
 * ignoring the shadow? Used by the completion path to wait (bounded) for the
 * guest to publish the mapping instead of accepting a shadow-only delivery
 * the guest cannot read.
 */
int gsp_sema_service_va_translate(struct nv_vgpu_device *vgpu, u64 va,
				  u64 *pa, u32 *ap)
{
	u64 addr = 0;
	int iap = SVC_APERTURE_SYS;

	if (svc_io_resolve(vgpu, va, &addr, &iap))
		return -ENOENT;
	if (pa)
		*pa = addr;
	if (ap)
		*ap = svc_ap_of(iap);
	return 0;
}

int gsp_sema_service_va_resolve(struct nv_vgpu_device *vgpu, u64 va, u64 *pa,
				u32 *ap)
{
	u64 addr = 0;
	int iap = SVC_APERTURE_SYS;

	if (svc_io_resolve(vgpu, va, &addr, &iap)) {
		/* A shadowed page is resolvable for the data path even though
		 * it has no PA: report success with the shadow bit set so the
		 * bridge's diagnostics do not read as a data-path failure. */
		if (svc_vas_has(va)) {
			if (pa)
				*pa = 0;
			if (ap)
				*ap = 0xff;	/* SVC_APERTURE_VASHDW */
			return 0;
		}
		return -ENOENT;
	}
	if (pa)
		*pa = addr;
	if (ap)
		*ap = svc_ap_of(iap);
	return 0;
}

/*
 * One-shot walk explainer: dump every level of every published page
 * directory (and the self-discovered one) for a VA whose translation keeps
 * failing, so a run records why the walk misses even when the VA-shadow path
 * rescues the data. Purely diagnostic; no state changes beyond lat cache.
 */
void gsp_sema_service_va_explain(struct nv_vgpu_device *vgpu, u64 va)
{
	u64 page = va & ~(u64)(SEMA_PAGE_SIZE - 1);
	int i;

	pr_info("sema-explain: va=0x%llx page=0x%llx shadow=%d discovered=%d base=0x%llx entries=%u\n",
		va, page, svc_vas_has(va), svc_pd_found, svc_pd_base,
		svc_pd_entries);
	for (i = 0; i < SVC_MAX_VASPACES; i++) {
		u64 a = 0;
		int ap = 0;
		int rc;

		if (!svc.vas[i].valid)
			continue;
		pr_info("sema-explain: vas[%d] h=0x%x pdb=0x%llx entries=%u ap=%d\n",
			i, svc.vas[i].h_vaspace, svc.vas[i].pdb,
			svc.vas[i].entries, svc.vas[i].ap);
		rc = svc_gmmu_walk(vgpu, svc.vas[i].pdb, svc.vas[i].entries,
				   page, svc.vas[i].ap, &a, &ap, true);
		pr_info("sema-explain: vas[%d] walk rc=%d addr=0x%llx ap=%d\n",
			i, rc, a, ap);
	}
	if (svc_pd_found) {
		u64 a = 0;
		int ap = 0;
		int rc = svc_gmmu_walk(vgpu, svc_pd_base, svc_pd_entries, page,
				       svc_pd_ap, &a, &ap, true);

		pr_info("sema-explain: discovered walk rc=%d addr=0x%llx ap=%d\n",
			rc, a, ap);
	}
}

/*
 * Diagnostic window: for `ms` milliseconds after a bridge completion, log
 * the guest's decoded operations (pushes, LAUNCH_DMAs, ops) so the read-back
 * encoding of a delivered buffer is on record. Purely observational.
 */
void gsp_sema_service_trace_window(u32 ms)
{
	svc.op_trace_until = jiffies + msecs_to_jiffies(ms);
}

int gsp_sema_service_sem_read(struct nv_vgpu_device *vgpu, u64 va, u32 *val)
{
	return svc_sem_read(vgpu, va, val);
}

int gsp_sema_service_sem_write(struct nv_vgpu_device *vgpu, u32 h, u64 va,
			       u32 val)
{
	int rc = svc_sem_write(vgpu, h, va, val);

	/*
	 * A bridge-completed job is a work completion like any pump release:
	 * keep the completion hint window open so a guest that starts waiting
	 * after the write still receives the completion event.
	 */
	if (!rc)
		svc.post_hint_until = jiffies + msecs_to_jiffies(SVC_POST_HINT_MS);
	return rc;
}

/*
 * r616 diag: manual fault poke for the refused-launch hang experiment. A GR
 * push that the fill cannot resolve is refused (degenerate data set) and the
 * entry is consumed with a software release; the authored release lands in
 * the guest page (measured: kcore read 0x6 == pay on r613d) yet the guest
 * driver never completes cudaDeviceSynchronize for a launch that never ran.
 * This writes the channel's error notifier in the exact shape the relayed-
 * fault edge uses (info32=exceptType, info16=engine, status=0xffff, latched
 * by notifier_err) and posts the channel event, so a hung client's kernel
 * can be poked into observing an engine error and ending its wait. Debug
 * only; harmless when no client is hung (the pump's completion clear resumes
 * after SVC_NOTIFIER_ERR_HOLD). h_object 0 = every valid channel.
 */
int gsp_sema_channel_fault_poke(struct nv_vgpu_device *vgpu, u32 h_object)
{
	u8 notif[SVC_NOTIFY_SIZE] = {0};
	u16 status = SVC_NOTIFY_ERROR_STATUS;
	u32 info32 = 0x1;	/* generic engine exception */
	int i, done = 0;

	if (!vgpu)
		return -ENODEV;
	memcpy(notif + SVC_NOTIFY_INFO32_OFF, &info32, 4);
	memcpy(notif + SVC_NOTIFY_STATUS_OFF, &status, 2);

	for (i = 0; i < SVC_MAX_CHANNELS; i++) {
		struct svc_channel *ch = &svc.chan[i];
		unsigned long flags;
		u64 pa;
		u32 as, eng, h;
		u16 info16;

		spin_lock_irqsave(&svc.chan_lock, flags);
		if (!ch->valid || ch->vgpu != vgpu || !ch->notifier_pa ||
		    (h_object && ch->h_object != h_object)) {
			spin_unlock_irqrestore(&svc.chan_lock, flags);
			continue;
		}
		h = ch->h_object;
		pa = ch->notifier_pa;
		as = ch->notifier_as;
		eng = ch->engine_type;
		/* Latch exactly like the relayed-fault edge so the pump's
		 * completion clear cannot wipe the poke before the guest
		 * reads it. */
		ch->notifier_err = true;
		ch->notifier_err_until = jiffies + SVC_NOTIFIER_ERR_HOLD;
		ch->notifier_err_put = ch->put_prev;
		spin_unlock_irqrestore(&svc.chan_lock, flags);

		info16 = (u16)eng;
		memcpy(notif + SVC_NOTIFY_INFO16_OFF, &info16, 2);
		if (svc_write_ap(vgpu, pa, as, notif, sizeof(notif))) {
			pr_info("vgsp-fault: POKE ch=0x%x notifier write failed pa=0x%llx as=%u\n",
				h, pa, as);
			continue;
		}
		pr_info("vgsp-fault: POKE ch=0x%x engine=%u pa=0x%llx as=%u status=0x%x except=0x%x (manual experiment)\n",
			h, eng, pa, as, status, info32);
		gsp_rm_post_channel_event(vgpu, h);
		done++;
	}
	return done ? done : -ENOENT;
}
