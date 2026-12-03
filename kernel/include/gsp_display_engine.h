/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _GSP_DISPLAY_ENGINE_H_
#define _GSP_DISPLAY_ENGINE_H_

/*
 * Minimal host-side display (EVO) engine emulation for the emulated vGPU.
 *
 * The guest's nvidia-modeset programs the display channels through a small
 * push buffer per channel and kicks it by writing the channel's PUT register
 * in BAR0 (the UDISP channel control window).  On real hardware the display
 * engine consumes the methods, advances GET, and - when the push carries an
 * UPDATE (NVC37D/NVC57D_UPDATE 0x200) with the completion notifier armed -
 * writes an NV_DISP_NOTIFIER (status FINISHED) to the notifier surface the
 * guest allocated for the channel.  The driver then stops polling.
 *
 * This engine implements exactly that contract from the host side:
 *   - display channel registration from the RM control
 *     NV2080_CTRL_CMD_INTERNAL_DISPLAY_CHANNEL_PUSHBUFFER (0x20800a58),
 *     which carries the push-buffer guest physical address, size, class and
 *     instance;
 *   - the NVC57D method parser (METHOD/JUMP/NONINC/SET_SUBDEVICE_MASK),
 *     including the wrap JUMP the driver writes at the end of the ring;
 *   - GET emulation (write consumed offset into the channel control page);
 *   - SET_CONTEXT_DMA_NOTIFIER / SET_NOTIFIER_CONTROL tracking and the
 *     FINISHED notifier write on UPDATE;
 *   - a free-running raster line counter for NVC57E_GET_LINE so the driver's
 *     vblank/scanline reads make progress;
 *   - a vblank tick that posts the display event (best-effort; the mode set
 *     itself only needs the notifier).
 *
 * Everything here is host-side emulation of hardware behaviour; the guest
 * driver is unmodified.
 */

struct nv_vgpu_device;

#define GSP_DISP_CLASS_CORE	0xc57d
#define GSP_DISP_CLASS_WINDOW	0xc57e
#define GSP_DISP_CLASS_WINDOW_IMM	0xc57b	/* immediate-mode window */
#define GSP_DISP_CLASS_CURSOR_PIO	0xc57a	/* PIO cursor (valid=0) */

/*
 * Channel was announced by NV2080_CTRL_CMD_INTERNAL_DISPLAY_CHANNEL_PUSHBUFFER.
 * @src_handle is the RM control's hObject (diagnostics only): the 0xa58
 * control is sent by the kernel RM on channel alloc and on grab, i.e. every
 * time the channel's push buffer is (re)programmed at offset 0.
 */
void gsp_disp_engine_channel_add(struct nv_vgpu_device *vgpu, u32 hclass,
				 u32 instance, u64 pb_pa, u64 limit,
				 u32 address_space, bool valid, u32 src_handle);

/*
 * A display channel object was allocated (RM handle).  The push buffer's
 * SET_CONTEXT_DMA_NOTIFIER carries a context-DMA handle, and the guest's
 * display instance memory hash table maps that handle to the notifier
 * surface address; the channel's own hObject is needed to post the
 * completion event the driver registered on it.
 */
void gsp_disp_engine_note_object(struct nv_vgpu_device *vgpu, u32 hclass,
				 u32 instance, u32 h_object);

/*
 * r1765 flip-event shield predicate: is @h_object a registered display
 * channel object of @vgpu?  The event-post fallback paths consult this to
 * keep display events under the display engine's 1:1 posts while
 * disp_events_strict is enabled.  Returns false while the parameter is 0
 * (the legacy default), so the call sites are inert in legacy mode.
 */
bool gsp_disp_engine_owns_object(struct nv_vgpu_device *vgpu, u32 h_object);

/* Run one pass for a guest (called from the sema service thread). */
void gsp_disp_engine_pump(struct nv_vgpu_device *vgpu);

/*
 * Display instance memory location from
 * NV2080_CTRL_CMD_INTERNAL_DISPLAY_WRITE_INST_MEM (0x20800a49):
 * instMemPhysAddr / instMemSize / instMemAddrSpace.  The notifier
 * context-DMA handles resolve through this block's hash table.
 */
void gsp_disp_engine_inst_mem(struct nv_vgpu_device *vgpu, u64 pa, u64 size,
			      u32 addr_space);

/*
 * vGPU virtual-display scanout surface (NVA080 VGPU_DISPLAY_SET_SURFACE_
 * PROPERTIES).  The X driver's virtual display HAL hands its scanout
 * surface to us instead of programming a physical head; we record the
 * surface and, when the backing guest memory is resolvable, present it
 * through the emulated BAR1 scanout window (the same window the DDX's 2D
 * engine draws into on the physical path).
 */
struct gsp_disp_surface {
	u32 head;
	u32 is_primary;
	u32 h_memory;
	u32 offset;
	u32 layout;		/* 0 = blocklinear, 1 = pitch */
	u32 block_height;
	u32 pitch;
	u32 format;
	u32 width;
	u32 height;
	u32 rect_width;
	u32 rect_height;
	u32 size;
	u64 gpa;		/* resolved guest physical base, 0 = unknown */
	/*
	 * NVA080 SET_SURFACE_PROPERTIES arrives through the vGPU RPC (function
	 * 45) with a physical offset into the vGPU frame buffer, not a guest
	 * physical address.  In this emulation the vGPU frame buffer is the
	 * BAR1 shadow (vgpu->bars[1].vaddr), so from_fb selects that backing
	 * for present/capture instead of the vfio_dma_rw() GPA path.
	 */
	u64 fb_offset;
	bool from_fb;
};

bool gsp_disp_engine_vgpu_enabled(void);
void gsp_disp_engine_surface_set(struct nv_vgpu_device *vgpu,
				 const struct gsp_disp_surface *s);
void gsp_disp_engine_surface_cleanup(struct nv_vgpu_device *vgpu, u32 head);

/* Drop all display channels of one guest (mdev cleanup). */
void gsp_disp_engine_vgpu_cleanup(struct nv_vgpu_device *vgpu);

int gsp_disp_engine_init(void);
void gsp_disp_engine_fini(void);

#endif /* _GSP_DISPLAY_ENGINE_H_ */
