/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _GSP_SEMA_SERVICE_H_
#define _GSP_SEMA_SERVICE_H_

/*
 * Emulated-GPU progress service: discovers the guest's GPU-VA -> guest-PA
 * mapping and applies the copy-engine semaphore releases found in mapped
 * pages, so that the guest's UVM progress waits complete.
 *
 * See gsp_sema_service.c for the full description.
 */

/*
 * A guest channel, registered when the driver allocates it. The service uses
 * the channel's GPFIFO + USERD to notice submissions as they happen (instead
 * of discovering the pushed work by scanning guest RAM) and to run the pushed
 * work promptly.
 *
 * All addresses are guest-physical except gpfifo_va, which is the GPU VA of
 * the channel's GPFIFO ring (translated through the discovered VA->PA map).
 *
 * vgpu names the owning mdev (guest session). Two guests' stock allocators
 * choose the same object handles, so the channel table is keyed by
 * (vgpu, h_object): a registration can never overwrite another guest's slot,
 * and ranks/session bookkeeping are computed per guest.
 */
struct nv_vgpu_device;
struct page;

struct sema_channel_desc {
	struct nv_vgpu_device *vgpu;	/* owning mdev (guest session) */
	u32 h_object;
	u32 h_client;		/* owning RM client handle (0 if unspecified) */
	u32 h_tsg;		/* parent TSG handle (0 if device-parented) */
	u32 h_ctxshare;		/* 0x9067 context-share handle */
	u32 engine_type;
	u32 raw_engine_type;	/* pre-normalization engineType (1=GR0) */
	u32 internal_flags;	/* NV_CHANNEL_ALLOC_PARAMS.internalFlags (+244) */
	u32 process_id;		/* NV_CHANNEL_ALLOC_PARAMS.ProcessID (+296) */
	u32 ch_class;		/* allocated channel class (0xc46f / 0xc36f) */
	u32 cid;		/* RM channel id (the doorbell token vector) */
	u32 h_vaspace;		/* r835: VAS handle the channel was allocated in */
	u64 gpfifo_va;
	u32 gpfifo_entries;
	u64 userd_pa;		/* NvA06FControl: GPGet @0x88, GPPut @0x8c */
	u32 userd_as;		/* NV_ADDR_SYSMEM(1) / NV_ADDR_FBMEM(2) */
	u64 instance_pa;
	u64 notifier_pa;
	u32 notifier_as;	/* NV_ADDR_SYSMEM(1) / NV_ADDR_FBMEM(2) */
	/*
	 * r82: the nvPush notifier block is a separate NV01_MEMORY_SYSTEM
	 * allocation, not the channel errorNotifierMem. The RM emulation
	 * supplies the recent class-0x3e pages for this client so the
	 * service can find the armed logical-8 NvNotification.
	 */
	u64 notifier_cand_pa[4];
	u32 notifier_cand_size[4];
	u8 notifier_cand_n;
};

void gsp_sema_service_channel_add(const struct sema_channel_desc *desc);
void gsp_sema_service_channel_del(struct nv_vgpu_device *vgpu, u32 h_object);
void gsp_sema_service_channel_del_client(struct nv_vgpu_device *vgpu,
					 u32 h_client, u32 h_object);
void gsp_sema_service_channel_mark_verbatim(struct nv_vgpu_device *vgpu,
					    u32 h_client, u32 h_object,
					    bool verbatim);
int gsp_sema_fb_shadow_page_vgpu(struct nv_vgpu_device *vgpu, u64 fb_off,
				 u64 *hpa_out, struct page **page_out);
int gsp_sema_service_guest_read(struct nv_vgpu_device *vgpu, u64 pa, u32 ap,
				void *buf, size_t len);
int gsp_sema_service_guest_write(struct nv_vgpu_device *vgpu, u64 pa, u32 ap,
				 const void *buf, size_t len);

/*
 * M1 witness: one guest push entry (GPU VA + byte length) for the verbatim
 * async-CE copy page-hash witness. Phase 0 hashes the operands before the
 * batch is submitted; phase 1 hashes them again after completion and names
 * the operand that changed (or did not). Bounded internally per boot.
 */
struct gsp_verb_witness_ent {
	u64 va;
	u32 len;
};
void gsp_sema_service_verbatim_ce_witness(struct nv_vgpu_device *vgpu, u32 ch_h,
					  u32 slot, u32 phase,
					  const struct gsp_verb_witness_ent *ents,
					  u32 n);
bool gsp_sema_service_fb_userd_foreign(struct nv_vgpu_device *vgpu,
				       u32 h_client, u32 h_object, u64 fb_off);
/*
 * r75c: deterministic direct-GL bring-up edge. Called when a beef (GL kernel
 * channel) or bfef (GL kick channel) registers: re-arm the completion hint
 * window and have the service thread re-apply the handle's held release and
 * post the channel event, so a fence armed after the completion still wakes.
 */
void gsp_sema_service_gl_bringup(struct nv_vgpu_device *vgpu, u32 h_object);

/*
 * r616 diag: manually write a channel's error notifier (engine-exception
 * shape) and post its channel event, to test whether a refused launch's
 * hung client can be ended by a fault-conversion edge. h_object 0 = every
 * valid channel of the device. Debug only.
 */
int gsp_sema_channel_fault_poke(struct nv_vgpu_device *vgpu, u32 h_object);

/*
 * Release every piece of service state that belongs to one mdev before its
 * guest session disappears: drop the mdev's channels (per-vgpu session end),
 * clear a release hold that names it (never dereference a removed device),
 * and free its per-guest session record. Called from the mdev cleanup path
 * after the device's emulation thread stopped and before the mdev struct can
 * be freed. No-op for a vgpu that never registered a channel.
 */
void gsp_sema_service_vgpu_cleanup(struct nv_vgpu_device *vgpu);

/*
 * Register the guest PMA scrubber's channel-buffer words (the CeUtils
 * finish payload the guest's scrub wait polls, and the channel's host
 * semaphore). The PAs come from the guest scanner (vmallocinfo + kcore):
 * the guest RM kernel channel lives in a GPU VA space that collides
 * numerically with the client's CE window in the global translation map,
 * so it cannot be resolved through that map.
 */
int gsp_sema_service_scrubbuf_add(u64 fin_pa, u64 hsem_pa);

/*
 * Author the CeUtils scrubber's progress from the GSP-RM send path's
 * ring-full wait loop (r1668). Called on the sema service thread only; it
 * lets the scrub completion run while the pump is blocked posting a
 * critical event into a status ring the guest cannot drain (the guest's RM
 * consumer is frozen behind the very scrub wait this releases).
 */
void gsp_sema_service_scrub_pump(struct nv_vgpu_device *vgpu);

/*
 * A GPU VA space whose top-level page directory the driver has published (the
 * driver builds its own page tables for the address spaces it owns, then hands
 * the directory's physical address to the GPU through SET_PAGE_DIRECTORY).
 *
 * pdb is the directory base in the aperture selected by b_vidmem (false =
 * guest RAM, true = emulated vidmem); num_entries is the root entry count and
 * fixes the number of VA bits the root covers.
 */
struct sema_vaspace_desc {
	struct nv_vgpu_device *vgpu;
	u32 h_vaspace;
	u64 pdb;
	u32 num_entries;
	bool b_vidmem;
	/*
	 * CONT.400: true when the directory was proven against this client's
	 * own content-validated ring (or published by RM itself). A directory
	 * registered only by the bounded age-out is UNVERIFIED; a verified
	 * registration must never be downgraded by a later unverified one.
	 */
	bool verified;
};

void gsp_sema_service_vaspace_add(const struct sema_vaspace_desc *desc);
void gsp_sema_service_vaspace_del(struct nv_vgpu_device *vgpu, u32 h_vaspace);
/*
 * eng23 (CONT.483): RM-record 3D-class attachment. The X lane carries its
 * C597 SET_OBJECT inline in the init push, but the direct-GL client's
 * channel binds the class channel-side: the client allocates TURING_A
 * (0xc597) with hParent = its own channel and never re-emits a bind push
 * (observed: alloc 0xc597 h=0xbeef9097 parent=0xbeef0100). The GSP-RM
 * emulation reports that allocation here, and the service thread applies
 * it as the sticky attachment the section recognizer gates on (same
 * effect as the X lane's inline bind). Called from the RM thread, applied
 * on the service thread - no shared-table writes cross threads.
 */
void gsp_sema_service_gl_attach(u32 h_object, u32 subch);
/*
 * CONT.407: a client's DUP_OBJECT of a VAS gives the destination client a
 * NEW handle for the SAME page directory (measured: the GL client dups X's
 * VAS 0x10005 as 0xbfef0001, then allocates its GR channel with
 * hVASpace=0xbfef0001). Register the destination handle as an alias of the
 * source's directory so the channel's gpfifo VA resolves through the
 * client's own VAS instead of falling through to another registered
 * directory (observed bogus 0x1bcfff0/ap=2 answer). Returns true when the
 * source handle was a registered VAS and the alias was installed.
 */
bool gsp_sema_service_vaspace_alias(struct nv_vgpu_device *vgpu, u32 h_dst,
				    u32 h_src);

/*
 * r820: a driver-declared kernel-buffer translation from an
 * NV2080_CTRL_CMD_GPU_PROMOTE_CTX entry (gpuVirtAddr/gpuPhysAddr/size/
 * physAttr of one context buffer). These buffers - the nvidia-push
 * pushbuffer, the progress-tracker segment, the FECS/patch/access-map
 * blocks - are kernel-owned, so the userspace pin scanner cannot cover
 * them and the page-table walk can answer with a stale/wrong page
 * (r817 Xorg GL init: the walk resolved the 64 KB pushbuffer VA to a
 * zero page while the promote entry named the real one). The sema
 * service consults these records before the learned cache and the walks
 * in svc_lookup_trusted; newest statement per VA wins. VA-only bookings
 * (zero pa/size) and bNonmapped entries (va=0) are ignored. Records are
 * session state, cleared by svc_session_flush.
 */
void gsp_sema_service_promote_add(struct nv_vgpu_device *vgpu, u64 va, u64 pa,
				  u64 size, u32 phys_attr, u32 buffer_id);
/*
 * SESSION 153-CONTINUED-95: latest PROMOTE_CTX statement per
 * (engine, bufferId), kept for the launch-time CTX-BIND receipt. MAIN is
 * bufferId 0, PATCH bufferId 2 (NV2080_CTRL_GPU_PROMOTE_CTX_BUFFER_ID_*).
 * The note side never fails; the get side returns -ENOENT until the guest
 * driver has promoted that buffer.
 */
void gsp_sema_service_ctx_promote_note(u32 engine, u32 buffer_id, u64 pa,
				       u64 va, u64 size, u32 phys_attr,
				       u32 b_init);
int gsp_sema_service_ctx_promote_get(u32 engine, u32 buffer_id, u64 *pa,
				     u64 *va, u64 *size, u32 *phys_attr,
				     u32 *b_init);
/*
 * r496j: park a page-directory candidate (from COPY_SERVER_PDES) until a
 * content-validated walk proves it belongs to a live client; only then is
 * it registered (a blind registration let stale kernel directories answer
 * other clients' VAs in the walker's first-success order).
 */
void gsp_sema_service_vaspace_candidate_add(struct nv_vgpu_device *vgpu,
					    u32 h_vaspace, u64 pdb,
					    u32 entries, bool vidmem);
bool gsp_sema_service_vaspace_pdb_for_va(struct nv_vgpu_device *vgpu,
					 u32 h_vaspace, u64 va,
					 u64 *pdb_out, u32 *entries_out,
					 bool *vidmem_out);
/* m177: guest RM reload = new guest boot; wipe boot-scoped discovery state
 * (direct-map base, content-scanned tables) on the svc thread. Client
 * session flushes keep that state - see svc_session_flush. */
void gsp_sema_service_guest_reset(void);

/*
 * ISSUE-0002 aid: force a client-session flush that executes even while
 * channels are live (see addendum 8 and the sema_force_flush parameter).
 */
void gsp_sema_service_sess_flush_force(void);

int  gsp_sema_service_start(void);
void gsp_sema_service_stop(void);
int  gsp_sema_service_probe(u64 gpu_va, u32 count);
int  gsp_sema_service_walk_probe(u64 gpu_va);
int  gsp_sema_service_dump_channels(void);
int  gsp_sema_service_add_map(u64 gpu_va, u64 pa, u64 len, u32 ap);
int  gsp_sema_service_dump_vidmem(u64 addr, u64 len);
int  gsp_sema_service_xw_mirror(u64 cnt_pa, u64 mem_pa);
int  gsp_sema_service_xw_comp(u64 comp_pa);
int  gsp_sema_service_find_vidmem(u64 pattern, u64 max_hits);
int  gsp_sema_service_vidmem_hash_snapshot(void);
int  gsp_sema_service_vidmem_read(u64 off, void *dst, size_t len);
int  gsp_sema_service_vidmem_region(u8 **base_out, u64 *size_out);
int  gsp_sema_service_vidmem_write(u64 off, const void *src, size_t len);
int  gsp_sema_service_vidmem_hash_diff(const char *tag,
				       unsigned int max_pages);
int  gsp_sema_service_pdb_discover(u64 ring_va, u64 ring_pa);
/*
 * r1780 (V34): bounded page-directory scan for a content-verified
 * {VA -> PA} pair (FB shadow first, then guest RAM up to ram_lim), and a
 * direct VAS registration for a directory found out-of-band.
 */
int  gsp_sema_service_pdb_scan(u64 va, u64 pa, u32 h_vas, u64 ram_lim);
void gsp_sema_service_vas_force(u32 h_vas, u64 pdb, u32 entries, bool vid);
int  gsp_sema_service_chan_rewind(u32 h_object);
int  gsp_sema_service_counter_add(u32 h_object, u64 pa);
void gsp_sema_service_doorbell(u32 token);

/*
 * P5 wave-1 shadow work lifetime hooks. The backend release path must call
 * gsp_sema_service_work_quiesce() before it frees the ladder buffers: it
 * pauses new shadow requests and waits (bounded by the submit's 200 ms poll
 * cap) for the in-flight one to finish, so no poll ever touches freed memory.
 * gsp_sema_service_work_resume() re-enables requests when a new backend
 * session starts.
 */
void gsp_sema_service_work_quiesce(void);
void gsp_sema_service_work_resume(void);

/*
 * P6b wave-1 guest-forwarding counters for the gsp-phys-state work_guest
 * line: guest-eligible requests seen by the pump, guest requests whose
 * hardware copy failed (wave 1: fell back to the ladder copy; with
 * gsp_phys_work_defer_release the service applies the held releases instead),
 * and verified hardware copies. Plain reads of the service counters; safe
 * from the debugfs show path.
 */
void gsp_sema_service_fwd_guest_stats(u64 *req, u64 *fallback, u64 *ok);

/*
 * P6b wave-1 candidate accounting for the same work_guest line: how many
 * forwarding requests found no eligible captured copy, and of those that did,
 * the operand aperture mix (SYS/SYS, mixed, VID/VID), plus guest-work
 * resolution failures on the work item. All zero while the feature is off.
 */
void gsp_sema_service_fwd_cand_stats(u64 *none, u64 *sys_sys, u64 *mixed,
				     u64 *vid_vid, u64 *resolve_fail);

/*
 * P6b wave-1.5/wave-2 deferred-release and copy counters for the
 * gsp-phys-state work_guard line: copy_skipped (the software copy was
 * withheld because hardware-primary authorship is armed; always 0 when
 * gsp_phys_work_hw_primary=0), copy_soft (software fallback copies the
 * service thread performed before applying releases), copy_fail (fallback
 * copy attempts that failed), releases deferred until the hardware copy
 * completed, holds applied on completion (including a hold whose channel
 * vanished after a successful copy), holds applied because the copy failed /
 * timed out / forwarding was aborted, releases currently held (gauge),
 * deferred records dropped by the record bound, holds engaged, holds that hit
 * the timeout, and holds dropped unresolved after their channel vanished (no
 * successful copy had completed). All zero while the feature is off. Plain
 * reads, safe from the debugfs show path.
 */
void gsp_sema_service_fwd_hold_stats(u64 *copy_skipped, u64 *copy_soft,
				     u64 *copy_fail, u64 *deferred,
				     u64 *applied, u64 *fallback,
				     u64 *pending, u64 *overflow,
				     u64 *engaged, u64 *timeouts,
				     u64 *canceled);

/*
 * P6c completion-relay counters for the gsp-phys-state work_relay line:
 * requested relay selections armed on a deferred guest request, relays whose
 * engine-authored guest semaphore was verified (ok) with their software
 * applies skipped (skipped_sw), relays that fell back to the software apply
 * (fallback: engine failure/timeout/abort or a word that did not carry the
 * payload), hold re-reads that did not see the payload (verify_fail, shown as
 * hold_verify_fail in the state line, distinct from the backend compare's
 * verify_fail) and work-item semaphore HPA resolution failures (resolve_fail).
 * All zero while gsp_phys_relay=0. Plain reads, safe from the debugfs show
 * path.
 */
void gsp_sema_service_fwd_relay_stats(u64 *requested, u64 *ok, u64 *fallback,
				      u64 *skipped_sw, u64 *verify_fail,
				      u64 *resolve_fail);

/*
 * P6c C3 fault-relay delivery counters for the gsp-phys-state fault_relay
 * line: faults that matched the ladder runlistId/chid and were delivered
 * (matched), faults refused because they did not match or had no notifier
 * (unmatched), notifiers written with the channel event posted (delivered),
 * notifier writes whose event post found no event object (no_event) and
 * faults skipped because the relayed guest semaphore already carried the
 * payload (late_release). All zero while gsp_phys_fault_relay=0. Plain reads,
 * safe from the debugfs show path.
 */
void gsp_sema_service_fwd_fault_stats(u64 *matched, u64 *unmatched,
				      u64 *delivered, u64 *no_event,
				      u64 *late_release);

/*
 * GR (compute) forwarding counters for the gsp-phys-state work_gr line:
 * captures offered to the request path (req), launches the physical GR
 * channel completed (ok), offerings that fell back to the CUDA bridge /
 * software release (fallback), gate refusals (refused), backend timeouts
 * (timeout) and timeouts carrying a decoded engine fault (fault). All zero
 * while gsp_phys_gr_forward=0. Plain reads, safe from the debugfs show path.
 */
void gsp_sema_service_fwd_gr_stats(u64 *req, u64 *ok, u64 *fallback,
				   u64 *refused, u64 *timeout, u64 *fault);

/*
 * SESSION 153-CONTINUED-94: the first large beef-channel push of the boot,
 * preserved verbatim for the gsp-phys-init-push debugfs dump (the client's
 * pushbuffer is transient in guest RAM). Returns the buffer pointer and
 * fills len/h/va; lmem_seen counts any SET_SHADER_LOCAL_MEMORY_A..D
 * (0x790..0x79c) runs seen in beef pushes so far (0 = the GL client never
 * emitted the download-state local-memory block).
 */
const u8 *gsp_sema_init_cap_get(u32 *len, u32 *h, u64 *va, u32 *lmem_seen);
/* eng51 (CONT.512): the most recent >=4 KiB beef push (direct-GL draw). */
const u8 *gsp_sema_last_cap_get(u32 *len, u32 *h, u64 *va);

/*
 * Discover and pin GR (compute) channel rings after the CE region of the
 * channel video-memory allocation. Set false to leave GR rings untranslated
 * (the pump then only runs the CE channels).
 */
extern bool gsp_sema_gr_rings;

/*
 * In-kernel GR completion-counter slot derivation (svc_counter_derive): on an
 * injected-pin miss, resolve a counter slot from the structural translations
 * (the driver-published page directories, the self-discovered directory and
 * the targeted rm_mem record) and author the release there instead of waiting
 * for the external pin watcher. Default on; set 0 to restore the
 * injected-pin-only behaviour for an A/B without a rebuild.
 */
extern bool gsp_sema_counter_derive;

/*
 * Acknowledge tracking-semaphore releases from CE pushes the pump could not
 * read: write the expected payload into the channel's pool semaphore so the
 * driver's wait clears immediately instead of after the content sweep.
 */
extern bool gsp_sema_fake_rel;
extern bool gsp_sema_rel_recover;

/*
 * UVM CE channel-pool slot model (sema_pool_slot_model): UVM's semaphore pool
 * hands out the lowest free index, so a channel's tracking semaphore is not
 * the live-count rank after any channel has been destroyed. When off, the
 * historical live-count rank is used for every authored release.
 */
extern bool gsp_sema_pool_slot_model;

/*
 * Author a UVM pool channel's tracking release on its pool slot even when no
 * push has decoded a release VA (sema_pool_rank_rel): forward-only,
 * read-back-verified, queued when the pool page is not yet translatable.
 */
extern bool gsp_sema_pool_rank_rel;

/* Hold (ms) for that no-decoded-release pool class (sema_pool_grace_ms). */
extern unsigned gsp_sema_pool_grace_ms;

/*
 * r27: do not trust a non-zero word on the boot-cached pool page for a
 * fresh CE channel; defer until the client's own page tables answer
 * (bounded by sema_pool_firstrel_ms). Default off (opt-in).
 */
extern bool gsp_sema_pool_firstrel_walk;
extern unsigned gsp_sema_pool_firstrel_ms;

/*
 * r5 (2026-11-17): forward a CUDA/UVM CE copy whose source is the push's own
 * inline data from the decoded buffer (sema_ce_inline_forward), and consult
 * the content-discovered directory before the unverified pins/window on
 * every page of a multi-page pool push
 * (sema_cuda_pool_multipage_trust). Both default on; 0 restores the
 * historical source-VA resolution and pins/window-first order for A/B.
 */
extern bool gsp_sema_ce_inline_forward;
extern bool gsp_sema_cuda_pool_multipage_trust;
/*
 * r27: the content-discovered directory is the authority for a SHORT
 * (non-page-crossing) CE/UVM pool push as well, under the same full-stream
 * + this-channel-release proof (sema_pool_short_trust, default on).
 */
extern bool gsp_sema_pool_short_trust;

/*
 * Master diagnostic switch for the per-push/per-doorbell/per-op tracing
 * (module parameter sema_dbg). Off by default so a healthy boot leaves the
 * kernel log quiet; the watch knobs below only take effect while it is on.
 */
extern bool gsp_sema_dbg;

/*
 * Skip executing a push's collected work (CE memsets/copies) while still
 * applying its release; see the definition for the trade-off.
 */
extern bool gsp_sema_skip_ops;

/*
 * How many executed CE ops to log with full operands (diagnostic bound; the
 * default keeps a healthy run quiet, raise it to audit a data path).
 */
extern unsigned gsp_sema_ops_log;

/*
 * Data-path watch: for copies of exactly this many bytes, log the first 8
 * source/destination bytes before the copy (0 = off).
 */
extern unsigned gsp_sema_copy_watch;

/* Data-path watch: 8-byte value matched in copy src/dst and push bytes. */
extern u64 gsp_sema_copy_pat;

/* Data-path watch: dump copies landing in this page (source bytes). */
extern u64 gsp_sema_copy_dst;

/* Second destination window for the same watch (0 = off). */
extern u64 gsp_sema_copy_dst2;

/* CE pending-entry grace window in ms before the release fallback fires. */
extern unsigned gsp_sema_ce_grace_ms;
extern u32 gsp_phys_gr_peek;

/*
 * Bounded work-before-release hold (ms) for an unreadable CE entry whose
 * translation/pins typically land 0.5-2 s late (observed via the deferred
 * retry probe). Absolute deadline per entry, never reset; 0 disables.
 */
extern unsigned gsp_sema_push_hold_ms;
/* SESSION 153-CONTINUED-54: GR setup-push (MME-setup / >=12 KB) hold. */
extern unsigned gsp_sema_gr_setup_hold_ms;

/*
 * Grace window (ms) an untranslatable GR GPFIFO entry is left pending before
 * the pump consumes it as stale. The GR push pages are pinned from guest
 * truth a moment after the channels appear; the window lets those pins land
 * so the releases inside the pushes are applied.
 */
extern unsigned gsp_sema_gr_grace_ms;

/*
 * GRFIX FIX1b (r213): absolute per-launch bound (ms) for the GR
 * data-stalled hold. Keyed by the launch push VA (slot indices are not
 * stable across pin-batch rewinds); first hold fixes the deadline, nothing
 * re-arms it, and when it passes the launch proceeds (the pre-8b058884
 * behaviour) so the guest can never wait unboundedly.
 */
extern unsigned gsp_phys_gr_hold_max_ms;

/*
 * GRFIX FIX1e (r215): master gate for the GR fill hold (default 0 =
 * log-only, never hold). At 0 the fill logs dropped operand pages
 * (GRFILL-DROP) and takes the historical forward path immediately; the
 * GRFILL-HOLD/GRFILL-EXPIRED machinery is skipped. At 1 the page-count
 * hold and its absolute bound apply.
 */
extern unsigned gsp_phys_gr_fill_hold;

/*
 * r576 DIAG: per-boot witness budget for the GR launch-decision dump
 * (default 0 = off). Nonzero logs, for the first N launches whose fill saw
 * dropped pages / a partial argument set or whose decision point had a
 * dstpend/copy-pending verdict: the decision verdicts, the launch's
 * resolved data pages (VA -> guest PA), the live deferred-write records and
 * the pending CE opdef entries - the evidence needed to explain a red draw
 * of the readback lottery.
 */
extern unsigned gsp_phys_gr_dec_log_max;
extern unsigned gsp_sema_walk_trace;

/*
 * r365: execute fill-shaped CE transfers to VIDMEM-window VAs (the guest's
 * page-table writes). Off by default; see the definition in the .c.
 */
extern bool gsp_sema_winfill;

/*
 * m164 CLASS-2: hold window (ms) for a GR launch push whose decode saw QMD
 * words but built no launch candidate; 0 disables the hold.
 */
extern unsigned gsp_sema_gr_nocap_hold_ms;

/*
 * m165 (D-F2a): skip the post-registration pool hold when a verified
 * injected pin exists for the VA (default on); 0 restores the blanket 5 s.
 */
extern bool gsp_sema_pool_hold_fresh;

/*
 * m169 (AGENT-F R1): hold device-destination copies translated only by a
 * walk/RAM scan until a pin confirms (default on).
 */
extern bool gsp_sema_copy_dst_pin_guard;
/* r609: after a device-dst guard window expires WITHOUT a pin, skip the
 * window for further first-write device-dst pages of the same channel for
 * this long (ms). 0 restores the per-page windows (pre-r609). */
extern unsigned gsp_sema_copy_dst_age_ms;
extern bool gsp_sema_wait_gate;
/* r401: bounded acquire-wait hold (fail-open) in ms; must exceed the
 * emulated launch completion latency for copy-after-launch ordering. */
extern unsigned gsp_sema_wait_hold_ms;
/* r481: verbatim method-stream dump for the first N large GR pushes
 * (default 0 off). Diagnostic only; no behaviour change. */
extern unsigned gsp_sema_push_raw;

/*
 * r384 (guest boot-corruption lottery): fill-destination guards (default
 * on). Large virtual fills whose only authority is the walk/scan resolver
 * are held through a short bounded window while their VA is demanded
 * through the pin channel (fail-open after gsp_sema_fill_guard_ms); zero
 * fills targeting a page-table-shaped guest page are refused loudly.
 */
extern bool gsp_sema_fill_guard;
extern unsigned gsp_sema_fill_guard_ms;

/*
 * r231 READ-ORDER guard (default 0: witness only). Defer a device-src copy
 * whose source VA has a pending device-dst write hold (READ-ORDER-WIT) so
 * the read re-decodes after the write resolves. Opt-in pending an A/B.
 */
extern bool gsp_sema_read_order_guard;

/*
 * COPYWIT fail4: per-boot line budget for the sema-bigcopy resolution
 * witnesses (svc_copy's large-copy VA -> pa proof). Raise it for a
 * discrimination cycle so the failing clients' H2D/D2H resolutions are
 * visible; 0 disables the lines.
 */
extern unsigned gsp_sema_bigcopy_log_max;

/*
 * F1-b: authorship gate for the GR completion release the forwarded launch's
 * poll waits on. When on (default), a RAM-sweep release whose VA equals the
 * in-flight forward request's gr_rel_va is deferred (skipped, not applied)
 * while the hardware copy is still in flight, so the poll can only break on
 * an engine-authored word; the deferred release is re-seen by later sweep
 * passes and the hold/fallback paths apply it if the hardware copy fails.
 * 0 restores the unconditional sweep apply.
 */
extern bool gsp_sema_gr_swrel_gate;

/*
 * relfix (agent-A FIX A): rewrite-time GR relocation resolver. Resolves one
 * device VA through the same trusted source chain the GR fill's per-page
 * resolution uses (ipin -> self pin -> learned cache -> discovered map ->
 * published vaspaces -> discovered directory), then the m180 ledger in the
 * fill's two roles (fallback when nothing else answered; m171 landing
 * preference above the ledger floor when it disagrees). The result is
 * converted to a host page the caller can copy/map. Deliberately read-only
 * w.r.t. the resolver tables - no pin or cache stores, no directory
 * discovery, no targeted RAM scan: the caller is the GR work item, not the
 * service thread, and must not write service state or block on a full-RAM
 * scan. The page-table walks may sleep in vfio_dma_rw exactly like the
 * fill's walks; callers run in process context (the GR work item, holding
 * gsp_phys_rm_lock) with no spinlocks held. A live forwarded GR request
 * (svc_fwd_req.vgpu) is required. A successful return (0) means the VA is a
 * translated page of that request's client - the caller may act on it; a
 * miss returns -ENOENT and the caller must change nothing.
 *
 * `stage` carries the per-source diagnostic chain of THIS call
 * ("ipin:-2,pin:-2,...,ledger:-2," with the resolving source ending in
 * ":0,") and `stage_rc` the overall result (0 on success, else the miss
 * errno). relfix PART 3: the booter's RELOC-GAP-STAGE line prints them for
 * words that stayed unrelocated, so the failing source is on the record.
 */
struct gsp_sema_gr_reloc {
	u64 pa;		/* resolved guest physical page base */
	u32 ap;		/* aperture: 1 = SYS (guest RAM), 2 = FB (vidmem) */
	u64 hpa;	/* host physical address of that guest page */
	char stage[96];	/* per-attempt "name:rc," source chain (diagnostic) */
	int stage_rc;	/* 0 on success; else the failure errno */
};

int gsp_sema_gr_reloc_resolve(u64 va, struct gsp_sema_gr_reloc *out);
/*
 * r14: surface-scoped resolver. The captured colour target's pages are
 * named by a bind that arrived on one owning VAS; when that client
 * re-creates the FBO/renderbuffer at the SAME VA with new backing pages
 * (gen-1 and gen-3 of a GL context share the VA), the VA-keyed pin/landing
 * layers can still answer the previous allocation. This walks the owner
 * VAS's page tables first (the same authority the render-target fill uses)
 * and only then falls back to the general resolver chain. Returns 0 with
 * out filled on a translation, -ENOENT otherwise.
 */
int gsp_sema_gr_surf_resolve(u64 va, struct gsp_sema_gr_reloc *out);
/*
 * r136: live owner-VAS proof for one non-display surface-alias page. The
 * page is resolved through the page tables of the VAS owned by the
 * submitting GR channel (h_object); a channel with no VAS, or a page its
 * page tables do not map, is a miss (the caller must fail closed by
 * mapping the module zero page instead of the engine write target).
 */
int gsp_sema_gr_surf_owner_prove(u32 h_object, u64 page_va, u64 *hpa_out,
				 u32 *owner_vas_out);
/*
 * r168 RT-IDENTITY: read-only mirror of the two CE copy-source orders for
 * one page as decoded on channel h_object's turn. rd = the readback copy
 * reader (captured/adopted surface engine page or resolver, then the
 * channel's own VAS, pins, learned/scanned pairs, the newest VAS walk);
 * pmp = the CE pump operand order (pins, scanned map, newest VAS walk).
 * Each result is the host page (0 = unresolved) plus a source code named by
 * gsp_sema_gr_reader_src_name(). Returns 0 when rd resolved. Same context
 * rules as gsp_sema_gr_surf_owner_prove.
 */
int gsp_sema_gr_reader_probe(u32 h_object, u64 va, u64 *rd_hpa, u32 *rd_src,
			     u64 *pmp_hpa, u32 *pmp_src);
const char *gsp_sema_gr_reader_src_name(u32 src);
int gsp_sema_gr_fb_walk(u64 va, u64 *fb_off);
/*
 * r80 (A080 alias layout): translate an FB-aperture offset (the emulated
 * BAR1 frame-buffer window the NVA080 SET_SURFACE control names, e.g.
 * 0x200000) to the host physical page backing the BAR1 shadow at that
 * offset. The captured virtual-display surface's engine alias must name
 * exactly these pages; the guest VAS is not authoritative for it (an X
 * restart can leave the surface VA mapped to guest RAM or unmapped).
 * Returns 0 with *hpa_out set, -errno otherwise. Service-thread context.
 */
int gsp_sema_fb_shadow_hpa(u64 fb_off, u64 *hpa_out);
/*
 * r1497: when a fetch VA resolves to an FB page whose emulated shadow is
 * empty, copy the same VA's sysmem backing (found by walking every
 * registered VAS) into that page. gsp_sema_gr_fetch_sys_into() takes the
 * already-resolved FB PA; gsp_sema_gr_fetch_backing() resolves the VA the
 * way the relocation chain does and is the booter's entry point. Both
 * return true only when bytes were delivered.
 */
bool gsp_sema_gr_fetch_sys_into(u64 va, u64 fb_pa, u64 *gpa_out);
bool gsp_sema_gr_fetch_backing(u64 va);

/*
 * SESSION 153-CONTINUED-59: record one VA (page-aligned internally) in the
 * pin-demand set exposed at /sys/kernel/debug/vgsp/sema_setup_demand, so
 * pin_gr_stream demands its page in the guest. The GR launch builder calls
 * this when a window/attr operand page cannot be resolved at build time
 * (the r1104/r1105 MISS -> MMU-fault class); the demand gives the next
 * forward a resolvable page instead of a lane-killing raw guest VA.
 */
void gsp_sema_demand_note(u64 va);

/*
 * SESSION 153-CONTINUED-53: MME context-setup prelude accessor for the GR
 * launch builder. Returns the captured setup runs (C597 MME family
 * 0x114..0x124/0x234/0x550..0x568/0x3400..0x34fc, verbatim, first-
 * encounter order), the word count in *n and the capture generation in
 * *gen. The builder preplays the words once per generation, ahead of the
 * first 3D window replay, so the ladder context's MME has its macro
 * program before CALL_MME_MACRO runs. Reading the generation before and
 * after the copy detects a concurrent append (the service thread only
 * appends; a mismatch just defers emission to the next launch). *n is 0
 * until the client's setup push has been decoded.
 */
const u32 *gsp_sema_mme_prelude_get(u32 *n, u32 *gen);

/*
 * SESSION 153-CONTINUED-57: is the captured MME prelude mature enough to
 * launch against - i.e. does it hold the client's macro program (>= 64
 * captured 0x114 code words)? The r1094 premature-emission poison
 * (MME ILLEGAL_OPCODE at +5 ms, capture still at 9 scratch words) is
 * gated on this: the sema forward path withholds beef launches while it
 * reads false, bounded by sema_gr_prelude_gate_ms.
 */
bool gsp_sema_mme_prelude_mature(void);

/*
 * SESSION 153-CONTINUED-57: attr/pipeline state prelude accessor (C597
 * families 0x1100..0x11fc and 0x2000..0x205c, verbatim, first-encounter
 * order, deduped). Same contract as gsp_sema_mme_prelude_get: preplay once
 * per generation ahead of the first 3D window replay. The runs carry the
 * pipeline program binds whose SPH the draw shader validates, so the
 * builder also registers the program VAs (gsp_sema_attr_prelude_ptrs) in
 * the launch page set to make the address relocation land.
 */
const u32 *gsp_sema_attr_prelude_get(u32 *n, u32 *gen);
const u64 *gsp_sema_attr_prelude_ptrs(u32 *n);

/*
 * SESSION 153-CONTINUED-62: surface (render-target) setup accessor. Holds
 * the last captured C597 colour-target bind run (INC 800+j*40, [upper,
 * lower, w, h, fmt, blksz], fmt 0xe6, 2..4096 pages) from any trusted
 * push. The GR launch builder replays it - aliased/relocated exactly like
 * the window - ahead of a 3D window that carries no usable render-target
 * bind of its own; without it the replayed draw rasterizes into an
 * unbound target and stores nothing (the observed 0/N retire).
 */
const u32 *gsp_sema_surf_prelude_get(u32 *n, u32 *gen);

/*
 * SESSION 153-CONTINUED-63: surface geometry for render-target tracking
 * (base VA + page count of the captured colour target).
 */
bool gsp_sema_surf_va_get(u64 *va, u32 *npages);

/*
 * rt0-design: RT0 capture/admission fix bits (sema_gl_rt0_fix). The booter
 * reads the same state so the alias scan accepts the client's split
 * 0x800/0x808 bind and the A8B8G8R8 (0xd5) FBO renderbuffer class.
 */
bool gsp_sema_gl_rt0_fix(unsigned int bit);

/*
 * SESSION 154 r1510: quarantine the guest code-heap/shader upload that can
 * overlap the captured X screen (BAR1 mmap writes the emulator cannot
 * trap). The surface capture snapshots the screen; a later launch whose
 * screen page 0 carries the code signature restores the surface from that
 * snapshot before the engine runs (the baseline stays armed so a later
 * client context's upload is caught too). Returns the pages restored (0
 * when there is no pollution or no baseline).
 */
int gsp_sema_surf_clean_restore(u64 va, u64 npages);

/*
 * SESSION 153-CONTINUED-63: the fill's completed render-target tracking run
 * (base VA + page count), true only when every page of the surface resolved
 * into contiguous data recs this pass. The booter prefers these recs over
 * the identity surface alias when rewriting the target's operand pair, so
 * the engine's stores land in the bounce (witness + copy-out) instead of
 * the guest pages directly.
 */
bool gsp_sema_gr_surf_recs(u64 *va, u32 *n);

/*
 * r18 (GL pixel gate, last link): record the launch's engine target page
 * for the captured render target - the HPA the booter wired into the
 * surface alias PTEs or the bounce record's writeback. The CE copy-in and
 * the utilsweep copy-out read a captured-surface source through this
 * mapping instead of the VA-keyed pin chain, which can answer the guest's
 * own duplicate page for the same VA (zeros while the engine page holds the
 * clear colour). Only VAs inside the captured surface span are recorded.
 */
void gsp_sema_gr_surf_engine_note(u64 va, u64 hpa);

/*
 * r21 (GL pixel gate, last link): the captured surface's first engine store
 * witness. The booter's retire report calls this with the changed page's VA;
 * a page inside the captured render-target span (r22) or inside the adopted
 * readback surface (r23, the client's own CE copy source) is a store the
 * readback must sample. The CE readback paths hold (bounded) while no such
 * store has landed since the surface was armed, so glReadPixels cannot sample
 * the pre-clear zeros the asynchronous archived clear replay leaves behind.
 */
void gsp_sema_gr_surf_store_note(u64 va);

/*
 * SESSION 153-CONTINUED-63: the captured MME START-ADDRESS RAM table
 * (macro slot -> IR instruction address; present-bitmask returned, entries
 * copied into `entries`). The prelude buffer is capped at 512 words, so
 * the SA table is recorded independently; the GR launch builder completes
 * the SA RAM it replays and stubs every called-but-unknown slot with a
 * harmless end-noop (the r1116 0x238c wall: SA[0x22] = 0 on a fresh
 * context made CALL_MME_MACRO(0x22) jump to IR 0 and the slot-0 macro's
 * emission trapped the lane).
 */
u64 gsp_sema_mme_sa_get(u32 *entries, u32 n);
/*
 * r121 SA-LOCKOUT: the same table as captured from the client's own
 * 0x11c/0x120 runs, preserved against host rewrites (stub-body force,
 * golden fill).  Use this for "is the client body resident?" decisions;
 * use gsp_sema_mme_sa_get for what will actually be published to the
 * engine.
 */
u64 gsp_sema_mme_sa_client_get(u32 *entries, u32 n);
u64 gsp_sema_gl_vs_base(u32 j);
bool gsp_sema_gl_vs_call(u32 out[5]);
/*
 * r154: the sticky SET_VERTEX_ATTRIBUTE_A(0..15) bank captured from the
 * client's own admitted 3D windows (one dword per attribute slot). The
 * launch builder re-asserts it before a draw-bearing window that carries
 * no 0x1160 run of its own. Returns false when no bank has been seen.
 */
bool gsp_sema_gl_attr_bank(u32 out[16], u32 *mask, u32 *gen);

/*
 * Golden SA completion (sema_gl_mme_sa_golden_fill): set the host-side
 * START-ADDRESS RAM entry for `slot` to `entry` and mark it present, but
 * only when the client's own table has no usable entry for the slot
 * (absent, or present with entry 0). Returns true when the entry was
 * filled, false when a nonzero client entry was kept (or slot out of
 * range). The GR builder uses it to point the held window's CALL runs at
 * the golden bodies the pack overlay wrote.
 */
bool gsp_sema_mme_sa_fill(u32 slot, u32 entry);

/*
 * CONT.568 diagnostic: unconditional START-ADDRESS RAM override. Unlike
 * gsp_sema_mme_sa_fill this replaces a present (even non-zero) client
 * entry, so a CALL the client emits for a setup macro can be pointed at
 * the golden DRAW_IAB body for an A/B. Returns the previous entry.
 */
u32 gsp_sema_mme_sa_force(u32 slot, u32 entry);

/*
 * SESSION 153-CONTINUED-101: the client's own SET_MME_SHADOW_SCRATCH(0x18)
 * write (method 0x3460) - mmeCodeOGL_C597_SETUP_FIXED_CONST (slot 0) reads
 * shadow scratch 0x18/0xd18 via STATE and emits it as the fixed-function
 * constant-buffer selector (SET_CONSTANT_BUFFER_SELECTOR_B/C). Returns
 * true (and stores the value exactly as pushed: fixed-CB address >> 8)
 * once any decoded client push carried the write. false until then.
 */
bool gsp_sema_mme_scratch18_get(u32 *val);

/*
 * SESSION 153-CONTINUED-115: the client's own SET_MME_SHADOW_SCRATCH(0x19)
 * write (method 0x3464) - STATE 0xD19, the constant-buffer selector B/C
 * (address>>8) the bug2548370 loadConstantBuffer macro's in-band update
 * emits from once the fast path is refused. Companion of scratch 0x18
 * above; returns true (and stores the value exactly as pushed) once any
 * decoded client push carried the write. false until then (never observed
 * live so far; sema_mme_state_d19 can supply the seed value instead).
 */
bool gsp_sema_mme_scratch19_get(u32 *val);

/*
 * SESSION 153-CONTINUED-116: the client's own SET_MME_SHADOW_SCRATCH(0x24)
 * write (method 0x3490) - STATE 0xD24, the next unseeded slow-path input the
 * bug2548370 macro body reads beside the d19 selector. Companion of scratch
 * 0x19 above; returns true (and stores the value exactly as pushed) once any
 * decoded client push carried the write; sema_mme_state_d24 can supply the
 * seed value instead.
 */
bool gsp_sema_mme_scratch24_get(u32 *val);

/*
 * SESSION 153-CONTINUED-116: the client's own SET_MME_SHADOW_SCRATCH(0x25)
 * write (method 0x3494) - STATE 0xD25. Same first-write-wins capture and
 * builder fallback (sema_mme_state_d25) as scratch 0x24 above.
 */
bool gsp_sema_mme_scratch25_get(u32 *val);

/*
 * SESSION 153-CONTINUED-87: the SPH VERSION of the live program images
 * (sema_gl_vs/ps_hex blobs), so the GR launch builder emits a
 * SET_SPH_VERSION window that MATCHES the images the engine will fetch
 * (the client's own init push says 4/4, but the r950 gate proved the V3
 * images execute; a 4/4 window over a V3 SPH reproduces the
 * SPH9|SPH11|SPH18 fault). 0 when no image is loaded.
 */
int gsp_sema_gl_sph_blob_version(void);

/*
 * r1625: the engine-visible known-good SPH+SASS image for a refused
 * program page (GR CODESRC-SUSPECT relocation). Stage-typed from the
 * section's own pipeline bind, falling back to the PIXEL image; NULL
 * when no image is loaded. *len_out receives the byte count.
 */
const u8 *gsp_sema_gl_prog_img(u64 va, u32 *len_out);

/*
 * eng52 (DS stage-image gate): the published VTG (vertex) SPH+SASS image,
 * independent of the stage-typed gsp_sema_gl_prog_img fallback. The GR
 * booter uses it to author the live VTG stage image at family+0x900 when
 * the client's own VTG inline record is absent from the launch. NULL/0
 * when no image is loaded.
 */
const u8 *gsp_sema_gl_vs_img(u32 *len_out);

/*
 * r12 (GL pixel stage): the published PIXEL (fragment) SPH+SASS image.
 * The GR booter authors it at family+0x0 (the j=5 bind VA) when that
 * page holds no PS SPH. NULL/0 when no image is loaded.
 */
const u8 *gsp_sema_gl_ps_img(u32 *len_out);

/*
 * r12 (GL geometry stage): fill `out` with the synthesized header-only
 * GEOMETRY SPH image (128 B) for the given map variant/mode. Returns the
 * byte count (0 on a short buffer). Used by the capture path and by the
 * GR booter's family-page authoring.
 */
u32 gsp_sema_gl_gs_img(u8 *out, u32 cap, u32 maps, u32 mode);

/*
 * SESSION 153-CONTINUED-68: furthest IR instruction covered by the CAPTURED
 * 0x114 uploads (pc + ceil(code words / 3)). The GR launch builder places
 * its end-noop macro stub at this address (aligned past the replayed
 * program) so the stub cannot clobber a captured macro body; 0 until the
 * first 0x114 upload enters the prelude buffer.
 */
u32 gsp_sema_mme_ir_end_get(void);

/*
 * SESSION 153-CONTINUED-70: IR code words captured so far (the maturity
 * gate's measure; printed by the MME-PRE-DUMP for the offline sim).
 */
u32 gsp_sema_mme_code_words_get(void);

/*
 * SESSION 153-CONTINUED-68: is the IR instruction at address `pc` present
 * in the replay buffer (i.e. was it uploaded by a captured run that was
 * NOT dropped as a duplicate/over-cap)? The launch builder stubs every
 * called macro slot whose SA entry sits outside this set, so a truncated
 * or generation-mismatched capture becomes a no-op instead of a macro
 * fetch into never-replayed IR (Graphics Exception: MISSING_MACRO_DATA).
 */
bool gsp_sema_mme_ir_covered(u32 pc);

/*
 * r378 write guards. Both re-validate a guest-memory write target that was
 * resolved earlier (ledger/pin/walk/counter registration, or the GR submit's
 * per-page resolution) against the CURRENT resolution before the bytes land,
 * and return false when a positive disagreement proves the target stale:
 *
 *   gsp_sema_gr_write_guard(va, hpa, path): GR backend pages. A fresh
 *   injected pin is checked first (the r372/r376 pin-wins rule - the guest's
 *   newest statement), then the trusted resolver chain for a pin-less VA.
 *   The submit-to-copy-out window is seconds wide (the GR poll), and a guest
 *   buffer freed/re-homed in it would otherwise receive a full page of
 *   another buffer's content (the boot-corruption class). The landing table
 *   is deliberately not the authority: our own launches feed it, so it would
 *   confirm the target by construction.
 *
 *   gsp_sema_write_guard(va, pa, ap, path): service-side SYS/FB targets. A
 *   fresh injected pin is the guest's newest statement about the VA; a pin
 *   that disagrees with the recorded target means the page moved (the
 *   r372/r376 pin-wins rule), so the stale write is skipped.
 *
 * Both fail OPEN when no current answer exists (the recorded landing is then
 * the write authority) and log every skip (bounded, 256 lines) with the path
 * and the VA/target/current values.
 */
bool gsp_sema_gr_write_guard(u64 va, u64 hpa, const char *path);
bool gsp_sema_write_guard(u64 va, u64 pa, u32 ap, const char *path);

/*
 * r391 diagnostic (sum=0 class): resolve a GR data VA through the landing
 * table (the exact source the D2H reader's ledger-first branch uses) and
 * return the resolution plus the first 8 bytes read through it. The GR
 * copy-out prints it next to the write target it used, so a launch/readback
 * disagreement (the write went to another page/aperture than the reader
 * resolves) is one line instead of a forensics session.
 */
bool gsp_sema_gr_va_snap(u64 va, u64 *pa, u32 *ap, u64 *val8);
/*
 * GRWD (gsp_phys_verbatim_grwd bit 1): read/author a semaphore word through
 * the same verified resolver and write guard as the release machinery
 * (svc_sem_read/svc_sem_write). The verbatim watchdog uses these to name and
 * satisfy an acquire the replayed GR push left the FE waiting on. The write
 * is read-back verified; *back receives the post-write word (0xffffffff
 * when the read-back itself failed).
 */
int gsp_sema_service_sem_read_va(struct nv_vgpu_device *vgpu, u64 va,
				 u32 *val);
int gsp_sema_service_sem_write_va(struct nv_vgpu_device *vgpu, u32 h, u64 va,
				  u32 val, u32 *back);

u8 *gsp_sema_gr_shadow_base(void);

#endif /* _GSP_SEMA_SERVICE_H_ */
