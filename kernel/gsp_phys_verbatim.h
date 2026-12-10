/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _GSP_PHYS_VERBATIM_H_
#define _GSP_PHYS_VERBATIM_H_

#include <linux/types.h>

struct nv_vgpu_device;
struct sema_channel_desc;

/*
 * M0.1 Verbatim-Replay Engine: runs qualifying guest GR0 channels verbatim on
 * dedicated USER-privilege host GR0 lanes backed by a 128 TiB mirrored VAS.
 * All behavior is gated behind gsp_phys_verbatim_gl (default 0 = OFF).
 */
extern uint gsp_phys_verbatim_gl;
extern uint gsp_phys_verbatim_ce;
extern uint gsp_phys_verbatim_cuda;
extern bool gsp_sema_verbatim_fast_poll;

/* Fast lockless/leaf-locked queries (safe from any context). */
bool gsp_phys_verbatim_active(void);
bool gsp_phys_verbatim_thread_running(void);
bool gsp_phys_verbatim_has_inflight(struct nv_vgpu_device *vgpu);
bool gsp_phys_verbatim_busy_ms(struct nv_vgpu_device *vgpu, u32 window_ms);
bool gsp_phys_verbatim_busy(struct nv_vgpu_device *vgpu);
int gsp_phys_verbatim_read_chan_va(struct nv_vgpu_device *vgpu, u32 h_channel,
				   u64 va, void *buf, u32 len);
/*
 * Return the BAR1 USERD block a verbatim lane latched for a guest channel
 * (lockless: lane fields are published under verbatim_lock and read with
 * READ_ONCE + a read barrier; a lane being torn down returns false). Safe
 * from the service thread while svc.chan_lock is held.
 */
bool gsp_phys_verbatim_userd_lookup(struct nv_vgpu_device *vgpu,
				    u32 h_channel, u64 *pa, u32 *as);
bool gsp_phys_verbatim_fb_userd_owned(struct nv_vgpu_device *vgpu,
				      u32 h_client, u32 h_channel, u64 fb_off);
/*
 * Translate a channel's declared FBMEM USERD page through a promoted lane's
 * learned BAR1 window when no lane is latched for the channel itself.  The
 * guest RM maps one USERD page into BAR1 for a whole channel family (the
 * direct-GL GR owner plus its CE siblings share the declared 4K page), and
 * the client writes GP_GET/GP_PUT through that alias rather than the wire
 * page.  The lane supplies the page translation; the requesting channel's
 * own 512-byte alloc slot is preserved.  Lockless like the lookup above.
 */
bool gsp_phys_verbatim_userd_alias_lookup(struct nv_vgpu_device *vgpu,
					  u32 h_client, u32 h_vaspace,
					  u32 h_channel, u64 wire_pa,
					  u64 *pa, u32 *as, u32 *owner);

bool gsp_phys_verbatim_chan_exempt(struct nv_vgpu_device *vgpu,
				   u32 h_client, u32 h_object);
bool gsp_phys_verbatim_gpa_owned(struct nv_vgpu_device *vgpu, u64 gpa);
bool gsp_phys_verbatim_page_owned(struct nv_vgpu_device *vgpu, u64 pa, u32 ap);

/* Guest RM lifecycle hooks (called on gsp_emu_%u thread, zero locks held). */
void gsp_phys_verbatim_vas_note(struct nv_vgpu_device *vgpu, u32 h_client,
				u32 h_vaspace, u64 pdb_pa, u32 num_entries,
				bool vidmem);
void gsp_phys_verbatim_vas_unset(struct nv_vgpu_device *vgpu, u32 h_client,
				 u32 h_vaspace);
void gsp_phys_verbatim_vas_alias(struct nv_vgpu_device *vgpu,
				 u32 h_dst_client, u32 h_dst_obj,
				 u32 h_src_client, u32 h_src_obj);
void gsp_phys_verbatim_on_chan_alloc(const struct sema_channel_desc *desc);
bool gsp_phys_verbatim_on_child_alloc(struct nv_vgpu_device *vgpu,
				      u32 h_client, u32 h_parent,
				      u32 h_object, u32 class_id,
				      const void *params, u32 params_size);
void gsp_phys_verbatim_on_free(struct nv_vgpu_device *vgpu, u32 h_root,
			       u32 h_obj_old);

/* Synchronous guest MMU_INVALIDATE hook (called before clearing TRIGGER). */
void gsp_phys_verbatim_on_mmu_invalidate(struct nv_vgpu_device *vgpu,
					 u64 pdb_gpa, bool pdb_sys,
					 bool all_pdb);
/* Mark guest page tables potentially modified (UFLUSH / UVM CE vidmem write). */
void gsp_phys_verbatim_note_pte_dirty(void);
/* Sync all active host VASes for @vgpu if guest page tables changed (WDDM paging fence). */
void gsp_phys_verbatim_sync_all_vas(struct nv_vgpu_device *vgpu);

/* Pump tick (called on gsp-sema-svc thread) & optional doorbell counter. */
bool gsp_phys_verbatim_tick(struct nv_vgpu_device *vgpu, u32 h_client,
			    u32 h_channel);
bool gsp_phys_verbatim_tick_all(struct nv_vgpu_device *vgpu);
void gsp_phys_verbatim_doorbell_note(struct nv_vgpu_device *vgpu, u32 token);

/* Teardown hooks (mdev close/remove before BAR cleanup, and physical release). */
void gsp_phys_verbatim_dma_unmap(struct nv_vgpu_device *vgpu, u64 iova,
				 u64 length);
void gsp_phys_verbatim_vgpu_cleanup(struct nv_vgpu_device *vgpu);
void gsp_phys_verbatim_quiesce_all(void);

/*
 * Physical host GDDR6 VRAM coherence hooks (for gsp_phys_gddr6_vram=1):
 * - fb_needs_sysmem*: fast lockless check if any 64 KiB block in [fb_off, +len)
 *   is currently resident in GDDR6 (or needs a BAR1 pin / epoch refresh).
 * - fb_require_sysmem*: quiesce GPU, demote GDDR6 blocks back to bars[1].vaddr,
 *   flip host VAS PTEs to SYSMEM, and optionally pin against re-promotion.
 * - fb_zero_if_gddr6: fast CE fill=0 directly in GDDR6 without demoting.
 * - fb_unpin_bar1_before: clear BAR1 pins stamped before @epoch after bar1_mmu
 *   zaps all BAR1 VMAs (MMU_INVALIDATE).
 */
bool gsp_phys_verbatim_fb_needs_sysmem(struct nv_vgpu_device *vgpu, u64 fb_off,
				       size_t len, bool pin_bar1);
bool gsp_phys_verbatim_fb_needs_sysmem_epoch(struct nv_vgpu_device *vgpu,
					     u64 fb_off, size_t len,
					     bool pin_bar1, u64 bar1_epoch);
void gsp_phys_verbatim_fb_require_sysmem(struct nv_vgpu_device *vgpu,
					 u64 fb_off, size_t len, bool pin_bar1);
void gsp_phys_verbatim_fb_require_sysmem_epoch(struct nv_vgpu_device *vgpu,
					       u64 fb_off, size_t len,
					       bool pin_bar1, u64 bar1_epoch);
bool gsp_phys_verbatim_fb_zero_if_gddr6(struct nv_vgpu_device *vgpu,
					u64 fb_off, size_t len);
void gsp_phys_verbatim_fb_unpin_bar1_before(struct nv_vgpu_device *vgpu,
					    u64 epoch);

#endif /* _GSP_PHYS_VERBATIM_H_ */
