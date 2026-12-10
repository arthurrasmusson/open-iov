/*
 * GSP-RM Emulation (physical-path) for Host-Side vGPU
 *
 * Emulates the GSP-RM firmware's msgq-based RPC channel for a guest driver
 * that believes it is driving a real physical GPU. The guest driver:
 *   - boots the "GSP" (falcon stages emulated in gsp_emulation.c)
 *   - programs libos init args address into GSP MAILBOX0/1
 *   - expects GSP-RM to msgqInit the status queue in *guest system memory*
 *     (shared command/status queue buffer described by GSP_ARGUMENTS_CACHED)
 *   - polls the status queue for NV_VGPU_MSG_EVENT_GSP_INIT_DONE and then
 *     issues the RM RPC sequence on the command queue.
 *
 * Since there is no real GSP engine, this module performs the "virtual DMA"
 * on behalf of the device using vfio_dma_rw() (CPU copies through the VFIO
 * container's IOMMU mappings, IOVA == guest physical address).
 */

#ifndef _GSP_RM_EMULATION_H_
#define _GSP_RM_EMULATION_H_

#include <linux/types.h>

#include "nvidia-vgpu-vfio.h"

struct gsp_emu_context;

/* Wire constants (from NVIDIA OpenRM 570.144 msgq/rpc headers - the guest
 * driver is the 570.144 stock runfile, whose GSP_MSG_QUEUE_ELEMENT has NO
 * MCTP/NVDM transport headers: authTag[16]+aad[16]+checkSum+seqNum+elemCount
 * +rpc@0x30). */
#define GSPRM_MSGQ_VERSION		0
#define GSPRM_MSGQ_FLAGS_SWAP_RX	1
#define GSPRM_RPC_SIGNATURE		0x43505256  /* NV_VGPU_MSG_SIGNATURE_VALID */
#define GSPRM_RPC_HEADER_VERSION	0x03000000  /* MAJOR_TOT(3)<<24|MINOR_TOT(0)<<16 */

/* RPC function/event numbers (rpc_global_enums.h) */
#define GSPRM_RPC_FUNC_SET_GUEST_SYSTEM_INFO	1
#define GSPRM_RPC_FUNC_ALLOC_ROOT		2
#define GSPRM_RPC_FUNC_GET_GSP_STATIC_INFO	65
#define GSPRM_RPC_FUNC_GSP_SET_SYSTEM_INFO	72
#define GSPRM_RPC_FUNC_SET_REGISTRY		73
#define GSPRM_RPC_FUNC_CONTINUATION_RECORD	71
#define GSPRM_RPC_FUNC_SET_PAGE_DIRECTORY	54
#define GSPRM_RPC_FUNC_UNSET_PAGE_DIRECTORY	79
#define GSPRM_RPC_FUNC_GSP_RM_CONTROL		76
#define GSPRM_RPC_FUNC_GSP_RM_ALLOC		103
#define GSPRM_RPC_FUNC_FREE			10
#define GSPRM_RPC_FUNC_DUP_OBJECT		21
#define GSPRM_RPC_FUNC_UNLOADING_GUEST_DRIVER	47
#define GSPRM_RPC_FUNC_UPDATE_BAR_PDE		70
/*
 * vGPU display RPCs (NV_VGPU_MSG_FUNCTION_*): the guest kernel's NVA080
 * control implementation (vgpuapiCtrlCmdVgpuDisplay*) forwards the X
 * driver's virtual-display surface through these messages.  The payloads
 * are rpc_set_surface_properties_v07_07 / rpc_cleanup_surface_v03_00.
 */
#define GSPRM_RPC_FUNC_SET_SURFACE_PROPERTIES	45
#define GSPRM_RPC_FUNC_CLEANUP_SURFACE		46
#define GSPRM_RPC_EVENT_POST_EVENT		0x1003
#define GSPRM_MAX_EVENTS			512
/*
 * CONT.438: bounded client memory-object table. GSP-client kernel channels
 * pass a client-allocated USERD as hUserdMemory[subdev] (NV_CHANNEL_ALLOC_PARAMS
 * @32), not as the userdMem memdesc (@168), so the channel alloc alone cannot
 * name the USERD PA. Remember the memory-object ALLOCs by (hClient, hObject)
 * and resolve the channel's handle later. Sized well above the handful of
 * USERD objects live at once; retired slots are reused.
 */
#define GSPRM_MAX_MEM_OBJECTS			2048

/* Address-space tag for a remembered memory object (NV_ADDR_* values). */
enum gsp_rm_mem_as {
	GSPRM_MEM_AS_UNKNOWN = 0,
	GSPRM_MEM_AS_SYSMEM = 1,	/* NV_ADDR_SYSMEM: base is a guest PA */
	GSPRM_MEM_AS_VIDMEM = 2,	/* NV_ADDR_FBMEM: base is an FB offset */
	GSPRM_MEM_AS_VIRTUAL = 3,	/* VA range only; never a physical base */
};

struct gsp_rm_mem_object {
	u32	h_object;
	u32	h_client;
	u32	h_parent;
	u32	class_id;
	u64	base;		/* PA (sysmem), FB offset (vidmem), or VA */
	u64	size;
	u8	address_space;	/* enum gsp_rm_mem_as */
	bool	valid;
};

/* Max event records written between two replies (status-ring safety). */
#define GSPRM_EVENT_BURST_MAX			24
#define GSPRM_RPC_EVENT_GSP_INIT_DONE		0x1001

/* rpc_set_guest_system_info_v03_00: version fields the driver reads back
 * from the reply to negotiate the RPC interface version (ipVersion). */
#define GSPRM_SET_GUEST_INFO_SIZE	0x324
#define GSPRM_VGX_VERSION_MAJOR		0x29
#define GSPRM_VGX_VERSION_MINOR		0x0C

/* "RMARGS" packed big-endian into u64 by _kgspGenerateInitArgId() */
#define GSPRM_LIBOS_ID_RMARGS		0x524D41524753ULL

#define GSPRM_MAX_LIBOS_REGIONS		32
#define GSPRM_QUEUE_ELEMENT_SIZE	0x1000
#define GSPRM_STATUS_QUEUE_SIZE		0x40000

/* msgqTxHeader (msgq_priv.h) */
struct gsprm_msgq_tx_header {
	u32 version;
	u32 size;
	u32 msgSize;
	u32 msgCount;
	u32 writePtr;
	u32 flags;
	u32 rxHdrOff;
	u32 entryOff;
};

/* rpc_message_header_v03_00 (g_rpc-message-header.h) */
struct gsprm_rpc_header {
	u32 header_version;
	u32 signature;
	u32 length;
	u32 function;
	u32 rpc_result;
	u32 rpc_result_private;
	u32 sequence;
	u32 spare;		/* rpc_message_rpc_union_field_v (spare/cpuRmGfid) */
};

/* LibosMemoryRegionInitArgument (libos_init_args.h) - natural alignment, 32B */
struct gsprm_libos_region {
	u64 id8;
	u64 pa;
	u64 size;
	u8  kind;
	u8  loc;
	u8  pad[6];
};

/* MESSAGE_QUEUE_INIT_ARGUMENTS (gsp_init_args.h), x86_64 NvLength=u64 */
struct gsprm_mq_init_args {
	u64 sharedMemPhysAddr;
	u32 pageTableEntryCount;
	u32 pad0;
	u64 cmdQueueOffset;
	u64 statQueueOffset;
	u64 queueElementHdrSize;
	u64 queueElementSizeMin;
	u64 queueElementSizeMax;
	u32 queueHeaderAlign;
	u32 queueElementAlign;
};

struct gsp_rm_emu {
	struct nv_vgpu_device *vgpu;

	bool		parsed;		/* queue chain parsed + status queue linked */
	bool		active;

	unsigned long	last_parse_retry;	/* jiffies of last on_booter_done retry */

	u64		libos_args_gpa;	/* from GSP MAILBOX0/1 */
	u64		gsp_args_gpa;	/* RMARGS region pa */

	/* queue buffer description (from GSP_ARGUMENTS_CACHED) */
	struct gsprm_mq_init_args mq;
	u64		*ptes;		/* pageTableEntryCount guest-phys addrs */

	/* computed queue geometry. cmd_off/stat_off are offsets into the shared
	 * buffer (linear); GPAs must be computed per-access via the page table
	 * (buffer is NV_MEMORY_NONCONTIGUOUS). */
	u64		cmd_off;
	u64		stat_off;
	u64		cmd_gpa;	/* GPA of command queue base (diagnostic) */
	u64		stat_gpa;	/* GPA of status queue base (diagnostic) */
	struct page	*cmd_hdr_page;	/* GB10B pinned cmd queue TX header page */
	u64		cmd_hdr_gpa;	/* page-aligned GPA of cmd_hdr_page */
	u32		cmd_size;	/* bytes */
	u32		stat_size;	/* bytes */
	u32		cmd_msgcount;
	u32		stat_msgcount;
	u32		entry_off;	/* 0x1000 (msgq entryOff, both queues) */

	/* GSP-side cursors */
	u32		cmd_read;	/* elements consumed from command queue */
	u32		stat_write;	/* elements written to status queue */
	u32		stat_seq;	/* status record sequence numbers */
	bool		init_done_sent;

	/*
	 * Client page-table geometry, learned from
	 * NV90F1_CTRL_CMD_VASPACE_COPY_SERVER_RESERVED_PDES (0x90f10106):
	 * the client hands us the PHYSICAL addresses of its page-table
	 * levels (root PDE ... leaf PTE) plus the VA range/page shifts.
	 * Used to translate client GPU VAs (e.g. semaphore/pushbuffer VAs)
	 * to guest physical addresses.
	 */
	struct {
		u64	va_lo;
		u64	va_hi;
		u64	page_size;	/* coverage of the root level */
		u32	num_levels;
		struct {
			u64 phys;
			u64 size;
			u32 aperture;	/* 1=sysmem(PA), 2=vidmem(offset) */
			u8  page_shift;
		} levels[6];
	} pt;

	/* stats */
	u64		rpcs_seen;
	u64		rpcs_replied;
	u64		unknown_rpcs;
	u32		alloc_dumps;	/* raw GSP_RM_ALLOC dumps emitted */
	u32		alloc_param_dumps;	/* alloc param dumps emitted */
	u32		gr3d_alloc_log;	/* CONT.406 c597 alloc-reply witness lines */
	u32		gr3d_free_log;	/* CONT.406 c597 free-after witness lines */
	u32		ctrl_param_dumps;	/* control param dumps emitted */
	u64		static_live;	/* static-info replies carrying live identity */
	u64		static_fallback;	/* overlay requested, no snapshot served */
	u64		static_timeout;	/* fallbacks caused by the bounded wait */
	u64		ctrl_fwd_ok;	/* whitelisted controls answered live */
	u64		ctrl_fwd_fallback;	/* forward attempt used emulation */
	u64		ctrl_fwd_timeout;	/* fallbacks caused by a backend timeout */

	/* NV2080_CTRL_CMD_INTERNAL_INIT_USER_SHARED_DATA bookkeeping */
	u64		rusd_phys_addr;	/* last registered RUSD phys address */
	bool		rusd_init_seen;	/* a registration was acknowledged */

	/*
	 * NV01_EVENT objects (class 0x5, allocated via class 0x79 in the
	 * guest ABI). Each carries {hSrcResource, notifyIndex, data}; the
	 * driver allocates one per channel and waits for the GPU to post the
	 * event before it considers submitted work complete.
	 */
	struct mutex	stat_lock;	/* serializes status-queue writers */
	struct {
		u32	h_src;		/* source object (channel handle) */
		u32	h_event;	/* event handle */
		u32	h_client;	/* owning client */
		u32	notify_index;
		u32	data;
		bool	valid;
		unsigned long last_post;	/* m171: jiffies of the last posted record */
	} events[GSPRM_MAX_EVENTS];
	u32		events_n;
	u64		events_posted;
	u64		events_dropped;
	u32		event_burst;	/* event records written in the current window */
	unsigned long event_burst_at;	/* m171: burst window start (time-based reset) */

	/*
	 * CONT.438: client memory objects observed through GSP_RM_ALLOC,
	 * keyed by (hClient, hObject), used to turn a channel's
	 * hUserdMemory[subdev] into a physical USERD base. All alloc/free
	 * handling is serialized on the emulation thread, so no lock.
	 */
	struct gsp_rm_mem_object mem_objects[GSPRM_MAX_MEM_OBJECTS];
	u32		mem_objects_n;
	u32		mem_objects_next;	/* eviction cursor when full */
	u32		mem_object_logs;	/* bounded mem-object witness budget */
	u32		mem_object_evictions;	/* bounded diagnostic counter */
	u32		gb10b_carveout_queries;	/* FB_GET_CARVEOUT_REGION_INFO count */
	u64		bar2_test_bar3_off;	/* kbusVerifyBar2 BAR3 page offset (~0ULL = none) */
	u64		bar2_test_fb_off;	/* kbusVerifyBar2 VIDMEM offset */
	bool		bar2_test_armed;
};

/*
 * r576 DIAG: per-boot witness budget for GSP event-post payloads (default 0
 * = off). Nonzero logs every EVENT_POST_EVENT record actually sent (slot,
 * hClient, hEvent, notifyIndex, data, send rc) and the sentinel case of a
 * post_all_events call that found nothing postable - the evidence needed
 * when a client parks waiting for a completion wake-up that never arrives.
 */
extern unsigned gsp_rm_ev_log_max;

/*
 * r577 experiment knobs (runtime-writable; default 0 = legacy). See the
 * definitions in gsp_rm_emulation.c: event record sequence, bNotifyList,
 * hClient override - the A/B space for the guest-RM event drop.
 */
extern unsigned gsp_rm_ev_seq;
extern unsigned gsp_rm_ev_nlist;
extern unsigned gsp_rm_ev_cl;
extern unsigned gsp_rm_ev_func;

int  gsp_rm_emu_init(struct nv_vgpu_device *vgpu, struct gsp_emu_context *ctx);
void gsp_rm_emu_fini(struct gsp_emu_context *ctx);
int  gsp_rm_post_channel_event(struct nv_vgpu_device *vgpu, u32 h_src);
int  gsp_rm_post_channel_event_force(struct nv_vgpu_device *vgpu, u32 h_src);
int  gsp_rm_post_channel_event_client_force(struct nv_vgpu_device *vgpu,
					    u32 h_client, u32 h_src);
int  gsp_rm_post_channel_event_client_force_alt(struct nv_vgpu_device *vgpu,
						u32 h_client, u32 h_src,
						u32 h_alt_src);
/*
 * r1765 strict variants: post only to events registered on h_src; a miss
 * returns -ENOENT instead of running the all-events fallback (the display
 * engine's retry pump re-posts a refused completion).
 */
int  gsp_rm_post_channel_event_strict(struct nv_vgpu_device *vgpu, u32 h_src);
int  gsp_rm_post_channel_event_force_strict(struct nv_vgpu_device *vgpu,
					    u32 h_src);
int  gsp_rm_force_post(struct nv_vgpu_device *vgpu, u32 idx);
/*
 * r623: deliver a synthetic OS_ERROR_LOG (0x1006) record to the guest's RM
 * queue (the engine-fault report a real GSP sends). Debug/experiment only.
 */
int  gsp_rm_send_os_error_log(struct nv_vgpu_device *vgpu, u32 except_type,
			      u32 runlist_id, u32 chid, const char *engine);
int  gsp_rm_post_all_events(struct nv_vgpu_device *vgpu);
int  gsp_rm_dump_state(struct nv_vgpu_device *vgpu);
int  gsp_rm_scan_guest_ram(struct nv_vgpu_device *vgpu, u64 needle,
			   u64 start, u64 end, u32 max_hits);
int  gsp_rm_scan_guest_ram_seq(struct nv_vgpu_device *vgpu, const u32 *pat,
			       u32 npat, u64 start, u64 end, u32 max_hits);
int  gsp_rm_scan_guest_ram_pt(struct nv_vgpu_device *vgpu, u64 pa,
			      u64 start, u64 end, u32 max_hits);
int  gsp_rm_scan_guest_ram_masked(struct nv_vgpu_device *vgpu, u64 value,
				  u64 mask, u64 start, u64 end, u32 max_hits);
void gsp_rm_emu_reset(struct gsp_emu_context *ctx);
void gsp_rm_emu_on_booter_done(struct gsp_emu_context *ctx);
void gsp_rm_emu_on_gb10b_cot_done(struct gsp_emu_context *ctx,
				  u64 libos_args_gpa);
bool gsp_rm_emu_poll(struct gsp_emu_context *ctx);
void gsp_rm_emu_dma_unmap(struct nv_vgpu_device *vgpu, u64 iova, u64 length);

#endif /* _GSP_RM_EMULATION_H_ */
