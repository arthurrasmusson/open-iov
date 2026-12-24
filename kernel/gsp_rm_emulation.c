// SPDX-License-Identifier: GPL-2.0
/*
 * GSP-RM Emulation (physical-path) for Host-Side vGPU
 *
 * Emulates the GSP-RM msgq RPC channel in guest system memory.
 * See gsp_rm_emulation.h for the design overview.
 */

#include <linux/module.h>
#include "vgsp_debug.h"
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/vfio.h>
#include <linux/iommu.h>
#include <linux/highmem.h>
#include <linux/delay.h>
#include <linux/string.h>

#include "nvidia-vgpu-vfio.h"
#include "gsp_emulation.h"
#include "gsp_rm_emulation.h"
#define GSP_RM_TU104_DEFINE_TABLES
#include "gsp_rm_tu104.h"
#include "gsp_sema_service.h"
#include "gsp_phys_booter.h"
#include "gsp_phys_gpu.h"
#include "gsp_phys_verbatim.h"
#include "gsp_display_engine.h"
#include "vgsp_host_video.h"

/* Debug: log every RM alloc and forwarded control, not just the first ones. */
static bool vgsp_rm_log_all;
vgsp_dbg_param_named(vgsp_rm_log_all, vgsp_rm_log_all, bool, 0644);
vgsp_dbg_param_desc(vgsp_rm_log_all,
		    "Log every RM alloc and GA10x RM control with its status (debug, default off)");

/*
 * ============================================================
 * Guest-memory access ("virtual DMA" on behalf of the device)
 * ============================================================
 */

static int gsp_rm_read(struct gsp_emu_context *ctx, u64 gpa, void *buf,
		       size_t len)
{
	struct nv_vgpu_device *vgpu = ctx->vgpu;

	if (vgsp_is_host_client(vgpu))
		return vgsp_host_mem_rw(gpa, buf, len, false);

	if (atomic_read(&vgpu->vfio_dev_open_count) <= 0)
		return -ENODEV;

	return vfio_dma_rw(&vgpu->vfio_dev, gpa, buf, len, false);
}

static int gsp_rm_read_dev(struct nv_vgpu_device *vgpu, u64 gpa, void *buf,
			   size_t len)
{
	if (vgsp_is_host_client(vgpu))
		return vgsp_host_mem_rw(gpa, buf, len, false);

	if (atomic_read(&vgpu->vfio_dev_open_count) <= 0)
		return -ENODEV;

	return vfio_dma_rw(&vgpu->vfio_dev, gpa, buf, len, false);
}

static int gsp_rm_write(struct gsp_emu_context *ctx, u64 gpa, void *buf,
			size_t len)
{
	struct nv_vgpu_device *vgpu = ctx->vgpu;

	if (vgsp_is_host_client(vgpu))
		return vgsp_host_mem_rw(gpa, buf, len, true);

	if (atomic_read(&vgpu->vfio_dev_open_count) <= 0)
		return -ENODEV;

	return vfio_dma_rw(&vgpu->vfio_dev, gpa, buf, len, true);
}

/*
 * Debug helper: scan guest RAM for a 64-bit value (8-byte aligned) and/or a
 * 32-bit value (4-byte aligned), reporting the GPAs where they are found.
 * Used to locate guest structures (e.g. the UVM pushbuffer) without knowing
 * the guest's GPU page tables. Triggered via the module parameter
 * scan_guest_ram=<hex needle>.
 */
int gsp_rm_scan_guest_ram(struct nv_vgpu_device *vgpu, u64 needle,
			  u64 start, u64 end, u32 max_hits)
{
	u8 *buf;
	u64 gpa;
	u32 hits = 0;

	if (atomic_read(&vgpu->vfio_dev_open_count) <= 0)
		return -ENODEV;

	buf = kmalloc(PAGE_SIZE, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	for (gpa = start; gpa < end && hits < max_hits; gpa += PAGE_SIZE) {
		u32 off;

		if (gsp_rm_read_dev(vgpu, gpa, buf, PAGE_SIZE))
			continue;

		for (off = 0; off + 8 <= PAGE_SIZE; off += 4) {
			u64 v;
			u32 v32;

			memcpy(&v, buf + off, 8);
			memcpy(&v32, buf + off, 4);

			if (v == needle) {
				pr_info("vgsp-rm: scan: u64 0x%llx at gpa 0x%llx (page off 0x%x)\n",
					needle, gpa + off, off);
				if (++hits >= max_hits)
					break;
			}
			if (v32 == (u32)needle && needle <= 0xffffffffULL) {
				pr_info("vgsp-rm: scan: u32 0x%x at gpa 0x%llx (page off 0x%x)\n",
					(u32)needle, gpa + off, off);
				if (++hits >= max_hits)
					break;
			}
		}
	}

	kfree(buf);
	pr_info("vgsp-rm: scan: needle=0x%llx range=0x%llx..0x%llx hits=%u\n",
		needle, start, end, hits);
	return hits;
}

/*
 * Debug helper: scan guest RAM for values matching (v & mask) == value.
 * Used to find a stored page-base VA when only "base + index*size" is known.
 */
int gsp_rm_scan_guest_ram_masked(struct nv_vgpu_device *vgpu, u64 value,
				 u64 mask, u64 start, u64 end, u32 max_hits)
{
	u8 *buf;
	u64 gpa;
	u32 hits = 0;

	if (atomic_read(&vgpu->vfio_dev_open_count) <= 0)
		return -ENODEV;

	buf = kmalloc(PAGE_SIZE, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	for (gpa = start; gpa < end && hits < max_hits; gpa += PAGE_SIZE) {
		u32 off;

		if (gsp_rm_read_dev(vgpu, gpa, buf, PAGE_SIZE))
			continue;

		for (off = 0; off + 8 <= PAGE_SIZE; off += 4) {
			u64 v64;
			u32 v32;

			memcpy(&v64, buf + off, 8);
			memcpy(&v32, buf + off, 4);
			if ((v64 & mask) == value) {
				pr_info("vgsp-rm: masked scan: u64 0x%llx at gpa 0x%llx (off 0x%x)\n",
					v64, gpa + off, off);
				if (++hits >= max_hits)
					break;
			}
			if ((v32 & (u32)mask) == (u32)value) {
				pr_info("vgsp-rm: masked scan: u32 0x%x at gpa 0x%llx (off 0x%x)\n",
					v32, gpa + off, off);
				if (++hits >= max_hits)
					break;
			}
		}
	}

	kfree(buf);
	pr_info("vgsp-rm: masked scan: value=0x%llx mask=0x%llx hits=%u\n",
		value, mask, hits);
	return hits;
}

/*
 * Debug helper: scan guest RAM for page-table entries pointing at a given
 * physical address (matches v & 0xfffff000 == pa for u32 and the 64-bit
 * equivalent). Used to locate the guest's GPU page tables.
 */
int gsp_rm_scan_guest_ram_pt(struct nv_vgpu_device *vgpu, u64 pa,
			     u64 start, u64 end, u32 max_hits)
{
	u8 *buf;
	u64 gpa;
	u32 hits = 0;
	u64 pa_page = pa & ~0xfffULL;

	if (atomic_read(&vgpu->vfio_dev_open_count) <= 0)
		return -ENODEV;

	buf = kmalloc(PAGE_SIZE, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	for (gpa = start; gpa < end && hits < max_hits; gpa += PAGE_SIZE) {
		u32 off;

		if (gsp_rm_read_dev(vgpu, gpa, buf, PAGE_SIZE))
			continue;

		for (off = 0; off + 8 <= PAGE_SIZE; off += 4) {
			u64 v64;
			u32 v32;

			memcpy(&v64, buf + off, 8);
			memcpy(&v32, buf + off, 4);
			if ((v64 & 0xfffffffffffff000ULL) == pa_page) {
				pr_info("vgsp-rm: pt scan: u64 pte 0x%llx at gpa 0x%llx (off 0x%x)\n",
					v64, gpa + off, off);
				if (++hits >= max_hits)
					break;
			}
			if ((v32 & 0xfffff000U) == (u32)pa_page) {
				pr_info("vgsp-rm: pt scan: u32 pte 0x%x at gpa 0x%llx (off 0x%x)\n",
					v32, gpa + off, off);
				if (++hits >= max_hits)
					break;
			}
		}
	}

	kfree(buf);
	pr_info("vgsp-rm: pt scan: pa=0x%llx hits=%u\n", pa, hits);
	return hits;
}

/*
 * Debug helper: scan guest RAM for a sequence of up to 4 u32 values.
 * Used to locate a CE semaphore-release method sequence in a pushbuffer.
 */
int gsp_rm_scan_guest_ram_seq(struct nv_vgpu_device *vgpu, const u32 *pat,
			      u32 npat, u64 start, u64 end, u32 max_hits)
{
	u8 *buf;
	u64 gpa;
	u32 hits = 0;

	if (atomic_read(&vgpu->vfio_dev_open_count) <= 0)
		return -ENODEV;
	if (!npat || npat > 4)
		return -EINVAL;

	buf = kmalloc(PAGE_SIZE, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	for (gpa = start; gpa < end && hits < max_hits; gpa += PAGE_SIZE) {
		u32 off;

		if (gsp_rm_read_dev(vgpu, gpa, buf, PAGE_SIZE))
			continue;

		for (off = 0; off + npat * 4 <= PAGE_SIZE; off += 4) {
			u32 i, ok = 1;

			for (i = 0; i < npat; i++) {
				u32 v;

				memcpy(&v, buf + off + i * 4, 4);
				if (v != pat[i]) {
					ok = 0;
					break;
				}
			}
			if (ok) {
				pr_info("vgsp-rm: seq scan: hit in guest RAM at gpa 0x%llx (page off 0x%x)\n",
					gpa + off, off);
				if (++hits >= max_hits)
					break;
			}
		}
	}

	kfree(buf);
	pr_info("vgsp-rm: seq scan: range=0x%llx..0x%llx hits=%u\n",
		start, end, hits);
	return hits;
}

static u64 gsp_rm_off_to_gpa(struct gsp_rm_emu *rm, u64 off)
{
	u64 idx = off >> 12;

	if (idx >= rm->mq.pageTableEntryCount)
		return 0;
	return rm->ptes[idx] + (off & 0xfff);
}

/*
 * Page-aware shared-buffer I/O. The queue buffer is NV_MEMORY_NONCONTIGUOUS:
 * its 4K pages are independent guest allocations, so a range crossing a page
 * boundary is NOT contiguous in guest physical memory. Translating the start
 * and blasting a multi-page range would scribble into arbitrary guest RAM
 * (observed as guest userspace segfaults). Split at page boundaries and
 * translate each page separately.
 */
static int gsp_rm_write_buf(struct gsp_emu_context *ctx, u64 off,
			    const void *buf, size_t len)
{
	struct gsp_rm_emu *rm = ctx->rm_emu;
	const u8 *p = buf;
	int ret;

	if (rm->stopped)
		return -ESHUTDOWN;
	while (len) {
		u64 gpa = gsp_rm_off_to_gpa(rm, off);
		size_t chunk = min_t(size_t, len, 0x1000 - (off & 0xfff));

		if (!gpa)
			return -EINVAL;
		ret = gsp_rm_write(ctx, gpa, (void *)p, chunk);
		if (ret)
			return ret;
		p += chunk;
		off += chunk;
		len -= chunk;
	}
	return 0;
}

static int gsp_rm_read_buf(struct gsp_emu_context *ctx, u64 off,
			   void *buf, size_t len)
{
	struct gsp_rm_emu *rm = ctx->rm_emu;
	u8 *p = buf;
	int ret;

	while (len) {
		u64 gpa = gsp_rm_off_to_gpa(rm, off);
		size_t chunk = min_t(size_t, len, 0x1000 - (off & 0xfff));

		if (!gpa)
			return -EINVAL;
		ret = gsp_rm_read(ctx, gpa, p, chunk);
		if (ret)
			return ret;
		p += chunk;
		off += chunk;
		len -= chunk;
	}
	return 0;
}

/*
 * ============================================================
 * Status queue element construction
 * ============================================================
 */

/* XOR-fold checksum over u64s (message_queue_priv.h _checkSum32) */
static u32 gsp_rm_checksum32(const void *data, u32 len)
{
	const u64 *p = data;
	const u64 *end = (const u64 *)((const u8 *)data + len);
	u64 sum = 0;

	while (p < end)
		sum ^= *p++;

	return (u32)(sum >> 32) ^ (u32)sum;
}

/*
 * GSP_MSG_QUEUE_ELEMENT wire layouts across OpenRM 570..610+:
 *
 * Legacy (570..595, queueElementHdrSize == 0x30):
 *   0x00  authTagBuffer[16]  (zero - no CC)
 *   0x10  aadBuffer[16]      (zero - no CC)
 *   0x20  checkSum           (XOR-fold over msgLen, makes total 0)
 *   0x24  seqNum             (per-record sequence)
 *   0x28  elemCount          (elements this record spans)
 *   0x30  rpc_message_header_v (32 bytes) + payload
 *
 * MCTP/NVDM (610+, queueElementHdrSize == 0x10):
 *   0x00  mctpHeader         (0xC0000001: SOM=1, EOM=1, VER=1)
 *   0x04  nvdmHeader         (0x2510DE7E: NVDM_TYPE_RM_RPC=0x25, VID=0x10DE, TYPE=0x7E)
 *   0x08  checkSum           (XOR-fold over msgLen, makes total 0)
 *   0x0c  seqNum             (per-record sequence)
 *   0x10  rpc_message_header_v (32 bytes) + payload (elemCount derived from length)
 */
#define GSPRM_ELEM_HDR_SIZE		0x30u
#define GSPRM_ELEM_HDR_SIZE_MCTP	0x10u
#define GSPRM_ELEM_HDR_SIZE_MCTP_V2	0x18u
#define GSPRM_GSP_ARGS_MAGIC		0x20505347u /* "GSP " (OpenRM 620+) */
#define GSPRM_MCTP_MAGIC		0x4D435450u /* "MCTP" (OpenRM 620+) */
#define GSPRM_MCTP_TRANSPORT_HDR	0xC0000001u
#define GSPRM_NVDM_TYPE_RM_RPC		0x25u
#define GSPRM_NVDM_TYPE_GMCAPI		0x26u
#define GSPRM_NVDM_RM_RPC_HDR		0x2510DE7Eu
#define GSPRM_NVDM_GMCAPI_HDR		0x2610DE7Eu
#define GSPRM_GMCAPI_CMD_GSP_INIT	0x00010001u
#define GSPRM_GMCAPI_CMD_GSP_SUSPEND	0x00010004u
#define GSPRM_GMCAPI_FLAG_RESPONSE	0x01000000u
#define GSPRM_GMCAPI_HDR_SIZE		40u

/*
 * rpc_gsp_rm_alloc_v03_00 fixed header: hClient, hParent, hObject, hClass,
 * status, paramsSize, flags, reserved[4].
 */
#define GSPRM_ALLOC_HDR_SIZE	32

/*
 * Max RPC data that fits in one queue element (legacy 0x30 header default):
 * 4096 (element) - 0x30 (element hdr) - 32 (rpc hdr) = 4016 bytes.
 */
#define GSPRM_MAX_SINGLE_ELEM_DATA	(GSPRM_QUEUE_ELEMENT_SIZE - \
					 GSPRM_ELEM_HDR_SIZE - \
					 sizeof(struct gsprm_rpc_header))

static inline u32 gsp_rm_elem_hdr_size(const struct gsp_rm_emu *rm)
{
	return (rm && rm->elem_hdr_size) ? rm->elem_hdr_size : GSPRM_ELEM_HDR_SIZE;
}

static inline u32 gsp_rm_max_single_elem_data(const struct gsp_rm_emu *rm)
{
	return GSPRM_QUEUE_ELEMENT_SIZE - gsp_rm_elem_hdr_size(rm) -
	       sizeof(struct gsprm_rpc_header);
}

/*
 * Build a multi-element record into a contiguous buffer.
 *
 * The record spans elem_count consecutive queue elements:
 *   [0]: element header (0x30 legacy or 0x10 MCTP) + rpc header (32) + data
 *   [1..N-1]: continuation data only (no headers)
 *
 * Returns the total record size in bytes (elem_count * 4096).
 * Sets *out_elem_count to the number of elements used.
 */
static u32 gsp_rm_build_record(struct gsp_rm_emu *rm, u8 *buf, u32 buf_size,
				u32 function, u32 sequence, u32 result,
				const void *data, u32 data_len,
				u32 *out_elem_count)
{
	u32 ehdr = gsp_rm_elem_hdr_size(rm);
	struct gsprm_rpc_header *hdr =
		(struct gsprm_rpc_header *)(buf + ehdr);
	u32 rpc_len = sizeof(*hdr) + data_len;
	u32 msg_len = ehdr + rpc_len;
	u32 aligned_len;
	u32 elem_count;
	u32 max_single = GSPRM_QUEUE_ELEMENT_SIZE - ehdr - sizeof(*hdr);
	u32 first_data;
	u32 remaining;
	u32 i;

	/* How many elements does this record span? */
	elem_count = (msg_len + GSPRM_QUEUE_ELEMENT_SIZE - 1) /
		     GSPRM_QUEUE_ELEMENT_SIZE;
	if (elem_count == 0)
		elem_count = 1;

	if (elem_count * GSPRM_QUEUE_ELEMENT_SIZE > buf_size) {
		pr_err("vgsp-rm: build_record overflow: need %u have %u\n",
		       elem_count * GSPRM_QUEUE_ELEMENT_SIZE, buf_size);
		return 0;
	}

	memset(buf, 0, elem_count * GSPRM_QUEUE_ELEMENT_SIZE);

	/* First element: transport header + rpc header + start of data */
	if (rm->elem_is_mctp_v2) {
		u32 magic = GSPRM_MCTP_MAGIC;
		u32 mctp = GSPRM_MCTP_TRANSPORT_HDR;
		u32 nvdm = GSPRM_NVDM_RM_RPC_HDR;

		memcpy(buf + 0x00, &magic, 4);
		memcpy(buf + 0x04, &msg_len, 4);	/* mctpPayloadSize */
		memcpy(buf + 0x08, &mctp, 4);
		memcpy(buf + 0x0c, &nvdm, 4);
		memcpy(buf + 0x10, &rpc_len, 4);	/* nvdmPayloadSize */
	} else if (rm->elem_is_mctp) {
		u32 mctp = GSPRM_MCTP_TRANSPORT_HDR;
		u32 nvdm = GSPRM_NVDM_RM_RPC_HDR;

		memcpy(buf + 0x00, &mctp, 4);
		memcpy(buf + 0x04, &nvdm, 4);
		memcpy(buf + 0x0c, &rm->stat_seq, 4);	/* seqNum */
	} else {
		memcpy(buf + 0x24, &rm->stat_seq, 4);	/* seqNum */
		memcpy(buf + 0x28, &elem_count, 4);	/* elemCount */
	}

	hdr->header_version = GSPRM_RPC_HEADER_VERSION;
	hdr->signature = GSPRM_RPC_SIGNATURE;
	hdr->length = rpc_len;
	hdr->function = function;
	hdr->rpc_result = result;
	hdr->rpc_result_private = result;
	hdr->sequence = sequence;
	hdr->spare = 0;

	/* Copy data across element boundaries */
	first_data = min(data_len, max_single);
	if (data && first_data)
		memcpy((u8 *)(hdr + 1), data, first_data);

	remaining = data_len - first_data;
	if (remaining > 0 && data) {
		const u8 *src = (const u8 *)data + first_data;
		u8 *dst = buf + GSPRM_QUEUE_ELEMENT_SIZE;

		for (i = 1; i < elem_count && remaining > 0; i++) {
			u32 chunk = min_t(u32, remaining,
					  GSPRM_QUEUE_ELEMENT_SIZE);

			memcpy(dst, src, chunk);
			src += chunk;
			dst += GSPRM_QUEUE_ELEMENT_SIZE;
			remaining -= chunk;
		}
	}

	/* checksum covers msg_len zero-padded to 8 (MCTP v2 has no checksum) */
	if (!rm->elem_is_mctp_v2) {
		aligned_len = (msg_len + 7) & ~7U;
		if (rm->elem_is_mctp)
			*(u32 *)(buf + 0x08) = gsp_rm_checksum32(buf, aligned_len);
		else
			*(u32 *)(buf + 0x20) = gsp_rm_checksum32(buf, aligned_len);
	}

	*out_elem_count = elem_count;
	return elem_count * GSPRM_QUEUE_ELEMENT_SIZE;
}

/*
 * Write a status queue record (1+ elements) and advance the writePtr.
 */
/*
 * m171: the event burst budget is a rate over a short time window, not a
 * monotonic session counter. Without the time reset a flood left the counter
 * pinned at the cap and silently dropped the completion post of a client
 * that only started waiting later - a minimal cudaEventSynchronize repro sat
 * forever while its registrations were valid and 'completion hint rc=-22'
 * repeated. Channel-completion posts get headroom over hint re-posts: a hint
 * can be retried a moment later, a completion wake-up cannot.
 */
#define GSPRM_EVENT_BURST_CRIT_MAX	48
#define GSPRM_EVENT_BURST_WINDOW	(HZ)
/*
 * Always reserve tail slots in the 63-slot status queue strictly for
 * synchronous RPC replies so sustained 100+ FPS / multi-client POST_EVENT
 * bursts can never exhaust free space (free=0) and force a reply overwrite
 * that desynchronizes the guest's msgq sequence stream.
 */
#define GSPRM_STAT_REPLY_RESERVE	24u
#define GSPRM_STAT_REPLY_RESERVE_CRIT	12u
/*
 * Strictly shorter than the service's 0.5 s hint cadence: an equal window
 * races the boundary and every later hint skips forever (observed r181:
 * 'completion hint rc=-2' forever after one success and the stream client
 * still stalled - the late-waiter wake-up never fired again).
 */
#define GSPRM_EVENT_HINT_DEDUP		(HZ / 4)

static int gsp_rm_send_flags(struct gsp_emu_context *ctx, u32 function,
			     u32 sequence, u32 result, const void *data,
			     u32 data_len, bool critical)
{
	struct gsp_rm_emu *rm = ctx->rm_emu;
	u8 *buf;
	u32 slot;
	u32 new_wp;
	u32 elem_count;
	u32 record_size;
	u32 buf_size;
	int ret;

	/* Allocate buffer for worst-case multi-element record */
	buf_size = GSPRM_QUEUE_ELEMENT_SIZE *
		   ((data_len + gsp_rm_elem_hdr_size(rm) +
		     sizeof(struct gsprm_rpc_header) +
		     GSPRM_QUEUE_ELEMENT_SIZE - 1) /
		    GSPRM_QUEUE_ELEMENT_SIZE);
	if (buf_size < GSPRM_QUEUE_ELEMENT_SIZE)
		buf_size = GSPRM_QUEUE_ELEMENT_SIZE;

	buf = kvzalloc(buf_size, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	/*
	 * The status queue is shared: RPC replies run on the GSP emulation
	 * thread, channel-completion events are posted from the progress
	 * service's thread.
	 */
	mutex_lock(&rm->stat_lock);

	/*
	 * Bound the number of event records written between replies. Events are
	 * only wake-ups (the client re-reads channel state), so dropping some is
	 * harmless, but an unbounded event burst can wrap the status ring while
	 * a client is blocked waiting for its reply - the read then returns a
	 * newer record and the client aborts with "Bad sequence number".
	 */
	if (function == GSPRM_RPC_EVENT_POST_EVENT) {
		bool is_host = vgsp_is_host_client(ctx->vgpu);
		u32 cap = critical ? (is_host ? 256u : GSPRM_EVENT_BURST_CRIT_MAX)
				   : GSPRM_EVENT_BURST_MAX;

		/*
		 * m171: expire the budget by wall time so a long-ago
		 * flood can never starve a fresh completion post.  Only an
		 * admitted record moves the window: a refused attempt that
		 * retried (the display completion retry runs every 250 ms)
		 * must not keep the window perpetually fresh, or the budget
		 * would never expire and the retry would livelock.
		 */
		if (time_after(jiffies, rm->event_burst_at +
			       GSPRM_EVENT_BURST_WINDOW))
			rm->event_burst = 0;
		if (rm->event_burst >= cap) {
			rm->events_dropped++;
			if (rm->events_dropped <= 8 ||
			    (rm->events_dropped % 1000) == 0)
				nv_vgpu_info(ctx->vgpu,
					     "vgsp-rm: event burst capped (%u/%u), dropped total=%llu",
					     rm->event_burst, cap,
					     rm->events_dropped);
			mutex_unlock(&rm->stat_lock);
			kvfree(buf);
			return -EAGAIN;
		}
		if (!is_host || rm->event_burst == 0)
			rm->event_burst_at = jiffies;
		rm->event_burst++;
	} else {
		rm->event_burst = 0;
		rm->event_burst_at = jiffies;
	}

	record_size = gsp_rm_build_record(rm, buf, buf_size, function,
					   sequence, result, data, data_len,
					   &elem_count);
	if (!record_size) {
		kvfree(buf);
		mutex_unlock(&rm->stat_lock);
		return -EOVERFLOW;
	}

	/* Check we don't overflow the status queue */
	if (elem_count > rm->stat_msgcount) {
		nv_vgpu_err(ctx->vgpu, "vgsp-rm: record too large: %u elements > queue %u",
			    elem_count, rm->stat_msgcount);
		kvfree(buf);
		mutex_unlock(&rm->stat_lock);
		return -EOVERFLOW;
	}

	/*
	 * fail4: free-space discipline. The guest's consumption cursor for
	 * the status queue (msgqRxHeader.readPtr, at stat+rxHdrOff under the
	 * queue's SWAP_RX layout - same location msgqTxGetFreeSpace polls)
	 * gates this write. Overwriting unread records mixes entries in the
	 * guest's RPC stream: under a completion burst the guest then runs
	 * garbage RM callbacks (rm_run_rc_callback+0x0) and dies. Events are
	 * wake-ups and drop freely; a reply waits briefly for the ring to
	 * drain and is dropped (never overwritten) if it stays full.
	 */
	{
		u32 peer_read = 0;
		bool have_peer = false;
		int w;
		int wait_iters = 500;
		u32 need_space = elem_count;

		if (function == GSPRM_RPC_EVENT_POST_EVENT) {
			u32 reserve = critical ? GSPRM_STAT_REPLY_RESERVE_CRIT
					       : GSPRM_STAT_REPLY_RESERVE;

			if (rm->stat_msgcount > elem_count + 1u) {
				u32 max_rsv = rm->stat_msgcount - elem_count - 1u;

				need_space = elem_count + min(reserve, max_rsv);
			}
			/*
			 * Never sleep inside event posting: if the guest status
			 * ring is already full of unread events, sleeping 20 ms
			 * per event on the verbatim completion thread stalls
			 * GPU submission by 180-350 ms while accomplishing
			 * nothing (an unread wake-up is already queued).
			 */
			wait_iters = 0;
		}

		for (w = 0; w <= wait_iters; w++) {
			u32 used, space, rxoff = 0;
			u8 shdr[32];

			/*
			 * r332 SWAP_RX cursor fix: the guest's consumption
			 * cursor for the STATUS queue lives in the COMMAND
			 * queue's RX header, not in the status queue's own
			 * rxHdrOff. Under MSGQ_FLAGS_SWAP_RX (both sides set
			 * it: flags=1 in both headers) the driver's
			 * msgqRxMarkConsumed writes its status readPtr to
			 * pOurRxHdr->readPtr, and the driver's pOurRxHdr is
			 * the COMMAND-queue buffer's RX header (msgq.c
			 * msgqRxLink swap branch: pReadOutgoing =
			 * &pOurRxHdr->readPtr with pOurRxHdr from
			 * msgqTxCreate's pBackingStore = pCommandQueue). The
			 * status queue's own +rxHdrOff is the mirror we
			 * publish: OUR command-queue read position
			 * (written below after every consumed command
			 * record). Reading that mirror here made the
			 * free-space math track our own writes: the ring was
			 * declared "full" with the guest mid-drain, replies
			 * were written into it anyway, unread records were
			 * overwritten, and the guest RM read a newer record
			 * ("Bad sequence number. Expected N got N+63") - the
			 * first-client cudaMalloc then fails with "device
			 * busy or unavailable" (the boot lottery) and every
			 * later RPC fails until a fresh boot.
			 */
			if (rm->elem_is_mctp_v2) {
				peer_read = gsp_emu_shadow_read32(ctx, 0x110c84u);
				have_peer = true;
				used = (u32)(rm->stat_write - peer_read);
				space = (used < rm->stat_msgcount) ?
					(rm->stat_msgcount - used) : 0u;
				if (need_space <= space)
					break;
			} else {
				if (gsp_rm_read_buf(ctx, rm->cmd_off, shdr, sizeof(shdr)))
					break;
				memcpy(&rxoff, shdr + 24, 4);
				if (!rxoff || rxoff >= 0x1000)
					break;
				if (gsp_rm_read_buf(ctx, rm->cmd_off + rxoff, &peer_read, 4) ||
				    peer_read >= rm->stat_msgcount)
					break;	/* no usable cursor: blind write */
				have_peer = true;
				used = (rm->stat_write + rm->stat_msgcount -
					peer_read) % rm->stat_msgcount;
				space = rm->stat_msgcount - used - 1u;
				if (need_space <= space)
					break;
			}
			/*
			 * Only event wake-ups drop freely; a reply waits
			 * (bounded) and then proceeds - dropping replies
			 * breaks the guest's RM init handshake (observed:
			 * two fn=0x1 replies dropped at boot -> the device
			 * never comes up).
			 */
			if (w == wait_iters)
				break;
			mutex_unlock(&rm->stat_lock);
			/*
			 * r1668: a full status ring means the guest's RM
			 * consumer is blocked, and the usual cause is the
			 * CeUtils scrub wait holding the RM lock the event
			 * callback needs. Authoring the scrubber's finish
			 * payload is the only way out, but the pump cannot
			 * reach its next pass while this post waits, so run
			 * the scrub step here (service thread only; no-op
			 * elsewhere).
			 */
			gsp_sema_service_scrub_pump(ctx->vgpu);
			usleep_range(1000, 1500);
			mutex_lock(&rm->stat_lock);
		}
		if (have_peer) {
			u32 used, space;

			if (rm->elem_is_mctp_v2) {
				used = (u32)(rm->stat_write - peer_read);
				space = (used < rm->stat_msgcount) ?
					(rm->stat_msgcount - used) : 0u;
			} else {
				used = (rm->stat_write + rm->stat_msgcount -
					peer_read) % rm->stat_msgcount;
				space = rm->stat_msgcount - used - 1u;
			}

			if (need_space > space &&
			    function == GSPRM_RPC_EVENT_POST_EVENT) {
				rm->events_dropped++;
				if (rm->events_dropped <= 8 ||
				    (rm->events_dropped % 1000) == 0)
					nv_vgpu_info(ctx->vgpu,
						     "vgsp-rm: status ring full (free=%u need=%u peer=%u write=%u mc=%u); event dropped, total=%llu",
						     space, need_space,
						     peer_read, rm->stat_write,
						     rm->stat_msgcount,
						     rm->events_dropped);
				kvfree(buf);
				mutex_unlock(&rm->stat_lock);
				return -EAGAIN;
			}
			if (elem_count > space)
				nv_vgpu_warn(ctx->vgpu,
					     "vgsp-rm: status ring full for reply fn=0x%x (free=%u need=%u peer=%u write=%u mc=%u); writing anyway after wait",
					     function, space, elem_count,
					     peer_read, rm->stat_write,
					     rm->stat_msgcount);
		}
	}

	/*
	 * Write all elements to consecutive queue slots. Page-aware: the
	 * queue buffer is non-contiguous, so translate per page.
	 */
	slot = rm->stat_write % rm->stat_msgcount;

	/* Handle wrap-around: write may span the end of the circular queue */
	{
		u32 elems_to_end = rm->stat_msgcount - slot;
		u32 first_chunk = min(elem_count, elems_to_end);
		u32 second_chunk = elem_count - first_chunk;
		u64 rec_off = rm->stat_off + rm->entry_off +
			      (u64)slot * GSPRM_QUEUE_ELEMENT_SIZE;

		ret = gsp_rm_write_buf(ctx, rec_off, buf,
				       first_chunk * GSPRM_QUEUE_ELEMENT_SIZE);
		if (ret) {
			nv_vgpu_err(ctx->vgpu, "vgsp-rm: status write failed off=0x%llx ret=%d",
				    rec_off, ret);
			kvfree(buf);
			mutex_unlock(&rm->stat_lock);
			return ret;
		}

		if (second_chunk > 0) {
			ret = gsp_rm_write_buf(ctx, rm->stat_off + rm->entry_off,
					       buf + first_chunk * GSPRM_QUEUE_ELEMENT_SIZE,
					       second_chunk * GSPRM_QUEUE_ELEMENT_SIZE);
			if (ret) {
				nv_vgpu_err(ctx->vgpu, "vgsp-rm: status wrap write failed ret=%d",
					    ret);
				kvfree(buf);
				mutex_unlock(&rm->stat_lock);
				return ret;
			}
		}
	}

	kvfree(buf);

	/* Advance writePtr: monotonic in MSGQ v2.0 (R620+), wrapped at msgCount in v0. */
	if (rm->elem_is_mctp_v2) {
		rm->stat_write += elem_count;
		rm->stat_seq++;
		gsp_emu_shadow_write32(ctx, 0x110c80u, rm->stat_write);
		ret = 0;
	} else {
		rm->stat_write = (rm->stat_write + elem_count) % rm->stat_msgcount;
		rm->stat_seq++;
		new_wp = rm->stat_write;
		ret = gsp_rm_write_buf(ctx, rm->stat_off + 0x10,
				       &new_wp, sizeof(new_wp));
	}
	if (ret) {
		nv_vgpu_err(ctx->vgpu, "vgsp-rm: status writePtr update failed ret=%d", ret);
		mutex_unlock(&rm->stat_lock);
		return ret;
	}

	/*
	 * Notify the guest. An event must also raise the GSP engine interrupt
	 * (falcon SWGEN0 + CPU_INTR leaf/top) so the guest's ISR drains the
	 * status queue and nv_post_event() wakes a client blocked in poll() on
	 * /dev/nvidia0 (e.g. a GLX swap). Replies only need the MSI-X ping
	 * because the client polls the queue for them.
	 */
	if (function == GSPRM_RPC_EVENT_POST_EVENT)
		gsp_emu_raise_gsp_event_irq(ctx);
	else
		gsp_emu_inject_completion_interrupt(ctx, rm->stat_seq);

	mutex_unlock(&rm->stat_lock);
	return 0;
}

/* Non-event sends: the historical entry point, budget untouched. */
static int gsp_rm_send(struct gsp_emu_context *ctx, u32 function,
		       u32 sequence, u32 result, const void *data, u32 data_len)
{
	return gsp_rm_send_flags(ctx, function, sequence, result, data,
				 data_len, false);
}

#ifdef CONFIG_VFIO_VGSP_EXP_HOST_VIDEO
int gsp_rm_emu_send_reply(struct gsp_emu_context *ctx, u32 function,
			  u32 sequence, u32 result, const void *data,
			  u32 data_len)
{
	return gsp_rm_send(ctx, function, sequence, result, data, data_len);
}
#endif

/*
 * Send an OpenRM 620+ NVDM_TYPE_GMCAPI response over the status queue
 * (MCTP v2 0x18 header + 40-byte GMCAPI_HEADER + payload).
 */
static int gsp_rm_send_gmcapi(struct gsp_emu_context *ctx, u32 cmd_id,
			      u64 sequence, u32 status, const void *data,
			      u32 data_len)
{
	struct gsp_rm_emu *rm = ctx->rm_emu;
	u32 ehdr = gsp_rm_elem_hdr_size(rm);
	u32 gmc_len = GSPRM_GMCAPI_HDR_SIZE + data_len;
	u32 msg_len = ehdr + gmc_len;
	u32 elem_count = DIV_ROUND_UP(msg_len, GSPRM_QUEUE_ELEMENT_SIZE);
	u32 buf_size, slot;
	u32 magic = GSPRM_MCTP_MAGIC;
	u32 mctp = GSPRM_MCTP_TRANSPORT_HDR;
	u32 nvdm = GSPRM_NVDM_GMCAPI_HDR;
	u32 resp_cmd = (cmd_id & 0x00ffffffu) | GSPRM_GMCAPI_FLAG_RESPONSE;
	u8 *buf;
	int ret;

	if (!elem_count)
		elem_count = 1;
	buf_size = elem_count * GSPRM_QUEUE_ELEMENT_SIZE;
	buf = kvzalloc(buf_size, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	memcpy(buf + 0x00, &magic, 4);
	memcpy(buf + 0x04, &msg_len, 4);
	memcpy(buf + 0x08, &mctp, 4);
	memcpy(buf + 0x0c, &nvdm, 4);
	memcpy(buf + 0x10, &gmc_len, 4);

	memcpy(buf + ehdr + 0,  &resp_cmd, 4);
	memcpy(buf + ehdr + 4,  &data_len, 4);
	memcpy(buf + ehdr + 8,  &sequence, 8);
	memcpy(buf + ehdr + 16, &status, 4);
	if (data && data_len)
		memcpy(buf + ehdr + GSPRM_GMCAPI_HDR_SIZE, data, data_len);

	mutex_lock(&rm->stat_lock);
	if (elem_count > rm->stat_msgcount) {
		kvfree(buf);
		mutex_unlock(&rm->stat_lock);
		return -EOVERFLOW;
	}
	slot = rm->stat_write % rm->stat_msgcount;
	{
		u32 elems_to_end = rm->stat_msgcount - slot;
		u32 first_chunk = min(elem_count, elems_to_end);
		u32 second_chunk = elem_count - first_chunk;
		u64 rec_off = rm->stat_off + rm->entry_off +
			      (u64)slot * GSPRM_QUEUE_ELEMENT_SIZE;

		ret = gsp_rm_write_buf(ctx, rec_off, buf,
				       first_chunk * GSPRM_QUEUE_ELEMENT_SIZE);
		if (!ret && second_chunk > 0)
			ret = gsp_rm_write_buf(ctx, rm->stat_off + rm->entry_off,
					       buf + first_chunk * GSPRM_QUEUE_ELEMENT_SIZE,
					       second_chunk * GSPRM_QUEUE_ELEMENT_SIZE);
	}
	kvfree(buf);
	if (ret) {
		mutex_unlock(&rm->stat_lock);
		return ret;
	}
	rm->stat_write += elem_count;
	rm->stat_seq++;
	gsp_emu_shadow_write32(ctx, 0x110c80u, rm->stat_write);
	gsp_emu_inject_completion_interrupt(ctx, rm->stat_seq);
	mutex_unlock(&rm->stat_lock);
	return 0;
}

/*
 * r576 DIAG: event-post payload witness (gsp_rm_ev_log=N budget per boot).
 * Every EVENT_POST_EVENT record actually sent is logged with its full
 * payload and send result: when a client parks waiting for a completion
 * wake-up that never arrives, this shows whether the post was generated,
 * with which hClient/hEvent, and whether the status-queue write accepted it
 * (rc=0) or dropped it (burst cap / ring full => rc<0). The companion
 * sentinel fires only when post_all_events found valid events but could not
 * post any of them while none were dedup-skipped - the "client waits, host
 * thinks it posted" anomaly. 0 (default) = off.
 */
unsigned int gsp_rm_ev_log_max;
static unsigned int gsp_rm_ev_log;

static void gsp_rm_evlog_post(struct nv_vgpu_device *vgpu,
			      const struct gsp_rm_emu *rm, u32 idx,
			      const char *src, int rc)
{
	if (!gsp_rm_ev_log_max || gsp_rm_ev_log >= gsp_rm_ev_log_max)
		return;
	gsp_rm_ev_log++;
	nv_vgpu_info(vgpu,
		     "vgsp-rm: EVPOST %s ev[%u] cl=0x%x ev=0x%x nidx=0x%x data=0x%x rc=%d",
		     src, idx, rm->events[idx].h_client,
		     rm->events[idx].h_event, rm->events[idx].notify_index,
		     rm->events[idx].data, rc);
}

/*
 * r577 experiment knobs (runtime-writable; default 0 = legacy behaviour).
 * The r576 live experiment showed the guest consumes our POST_EVENT records
 * (rmstate cursors match) yet never enters nv_post_event (clean single-probe
 * window, forced rmpost rounds -> entries-written 0): the guest RM drops
 * them somewhere between the status-queue read and osNotifyEvent. These
 * knobs let one boot A/B the record contents without rebuilding:
 *   gsp_rm_ev_seq   - when nonzero, event records carry the status-queue
 *                     sequence as the RPC-level sequence (legacy: 0)
 *   gsp_rm_ev_nlist - when nonzero, bNotifyList (payload byte 28) is set,
 *                     selecting the driver's notifier-list dispatch path
 *   gsp_rm_ev_cl    - when nonzero, overrides the payload hClient (e.g. to
 *                     the kernel RM client) for the CliGetEventInfo lookup
 */
unsigned int gsp_rm_ev_seq;
unsigned int gsp_rm_ev_nlist;
unsigned int gsp_rm_ev_cl;
/*
 * r578: reachability probe for the guest-RM event drop. When nonzero, event
 * records carry this RPC function instead of POST_EVENT (0x1003). Posting a
 * function with an unmistakable guest-side side effect (e.g.
 * NV_VGPU_MSG_EVENT_UCODE_LIBOS_PRINT 0x100C with an unsupported ucodeEngDesc
 * trips NV_ASSERT_FAILED in _kgspRpcUcodeLibosPrint, or
 * NV_VGPU_MSG_EVENT_OS_ERROR_LOG 0x1006 logs an errString) proves whether
 * the guest ever DISPATCHES our status-queue event records: visible side
 * effect => the dispatch works and POST_EVENT is dropped inside
 * _kgspRpcPostEvent; no side effect => the records are consumed without
 * dispatch.
 */
unsigned int gsp_rm_ev_func;
/*
 * r1765 flip-event association (hSrcResource == 0 -> alloc-header hParent).
 * Default was 0 (pre-r1766 semantics) pending through r1771 A/B validation;
 * r1771 measured on the live stack: assoc=1 alone -> flip WARNs + burst
 * storms, assoc=1 + disp_events_strict=1 -> 0 flip WARNs (the r1771 X death
 * was the separate DDX channel-idle wall, since fixed by 13a0c5d6/acb51d53).
 * r1780 rationale (c160 receipts, eng5 session): NVKMS/kernel-callback
 * events register hSrc=0, so every completion rode the all-events shotgun
 * (6-7 POST_EVENT records per completion).  The guest stat-queue read
 * cursor sat 20-44 slots behind our write pointer, rc=-11 (ring full)
 * refusals burst during X starts, and flip-event records reached the guest
 * long after the 3 s NvDrm flip window -> "Flip event timeout on head 0"
 * x7 per X start with zero nvidia-modeset kthread delivery.  With the
 * association the display UPDATE post (h_object=0x1001b) exact-matches only
 * the NVKMS flip events registered on that channel: 1:1 delivery, no flood.
 * Still runtime-writable for A/B.
 */
static bool gsp_rm_ev_assoc = true;	/* r1780: default 1 (validated r1771+r1780) */
module_param_named(ev_assoc, gsp_rm_ev_assoc, bool, 0644);
MODULE_PARM_DESC(ev_assoc,
	"associate hSrcResource==0 events with their alloc parent (r1765 flip-event fix; default 1)");

static void gsp_rm_fill_ev_payload(const struct gsp_rm_emu *rm, u32 i,
				   u8 *payload)
{
	u32 h_client = rm->events[i].h_client;
	/*
	 * r579 THE EVENT-DROP ROOT CAUSE: NV0005_ALLOC_PARAMETERS.notifyIndex
	 * is OVERLOADED (cl0005.h): INDEX=bits[15:0], SUBDEVICE=bits[23:16],
	 * FLAGS=bits[31:24]. The registration word (e.g. 0x3c00000c) must not
	 * be posted verbatim: the guest's _kgspRpcPostEvent hands the payload
	 * notifyIndex straight to gpuNotifySubDeviceEvent_IMPL, which indexes
	 * its notifier array by it - posting 0x3c00000c produced a wild
	 * pointer (base + 0x3c00000c*4 + 0x1508) and a kernel Oops
	 * ("BUG: unable to handle page fault ... gpuNotifySubDeviceEvent_IMPL
	 * +0x21f", RAX=0x3c00000c) on every dispatched event, which is why
	 * nv_post_event never fired and clients waiting on event wakes
	 * wedged. Post the INDEX field only.
	 */
	u32 notify_index = rm->events[i].notify_index & 0xffffu;

	memset(payload, 0, 32);
	if (gsp_rm_ev_cl)
		h_client = gsp_rm_ev_cl;
	memcpy(payload + 0, &h_client, 4);
	memcpy(payload + 4, &rm->events[i].h_event, 4);
	memcpy(payload + 8, &notify_index, 4);
	memcpy(payload + 12, &rm->events[i].data, 4);
	/* info16@16, status@20, eventDataSize@24 = 0 */
	if (gsp_rm_ev_nlist)
		payload[28] = 1;	/* bNotifyList */
}

static u32 gsp_rm_ev_sequence(const struct gsp_rm_emu *rm)
{
	return gsp_rm_ev_seq ? rm->stat_seq : 0;
}

static u32 gsp_rm_ev_function(void)
{
	return gsp_rm_ev_func ? gsp_rm_ev_func : GSPRM_RPC_EVENT_POST_EVENT;
}

/*
 * Post the GPU event that tells the guest's CPU-side RM a channel's
 * submitted work is complete. A real GPU raises an interrupt, the host GSP
 * turns it into an NV_VGPU_MSG_EVENT_POST_EVENT record for the client's
 * event object, and the client's RM signals the OS event (eventfd) the
 * submitting thread polls - this is what makes libcuda's work waits finish.
 *
 * Safe to call from the progress service's thread: the status queue write is
 * serialized by rm->stat_lock and the guest is woken with MSI-X vector 0.
 */
static int gsp_rm_post_channel_event_common(struct nv_vgpu_device *vgpu,
					    u32 h_src, bool force, bool strict)
{
	struct gsp_emu_context *ctx = vgpu ? vgpu->gsp_comm_ctx : NULL;
	struct gsp_rm_emu *rm;
	u8 payload[32];
	u32 i;
	int posted = 0;

	if (vgpu && vgpu->is_wddm_guest)
		return 0;
	if (!ctx)
		return -ENODEV;
	rm = ctx->rm_emu;
	if (!rm || !h_src)
		return -ENODEV;
	/*
	 * Never post across a queue reset: the guest has freed the old queue
	 * and re-parses on the next Booter completion.
	 */
	if (!rm->parsed)
		return -EAGAIN;

	for (i = 0; i < rm->events_n; i++) {
		if (!rm->events[i].valid || rm->events[i].h_src != h_src)
			continue;

		/*
		 * r1780: the directly-associated post is the flood path. The
		 * X channel's completion edge fires per consumed submission and
		 * the 48/s burst cap then drops the wake-ups a blocked client is
		 * waiting for (live: "event burst capped (48/48), dropped
		 * total=3000", DDX "Failed to idle DMA"). A re-post within
		 * GSPRM_EVENT_HINT_DEDUP adds no wake-up - the client re-reads
		 * channel state on any event and the 0.5 s hint re-posts late
		 * waiters - so apply the dedup the fallback loop already uses.
		 */
		if (!force &&
		    time_before(jiffies,
				rm->events[i].last_post +
				GSPRM_EVENT_HINT_DEDUP))
			continue;

		gsp_rm_fill_ev_payload(rm, i, payload);
		{
			int rc = gsp_rm_send_flags(ctx, gsp_rm_ev_function(),
						   gsp_rm_ev_sequence(rm), 0,
						   payload, sizeof(payload),
						   true);

			gsp_rm_evlog_post(vgpu, rm, i, "chan", rc);
			if (rc)
				continue;
		}
		rm->events[i].last_post = jiffies;
		posted++;
	}

	/*
	 * r1765: strict mode is the display engine's 1:1 contract - a
	 * channel-scoped completion posts ONLY the events registered on the
	 * channel (a real RM fires the channel's own event list on AWAKEN).
	 * Never fall through to the all-events shotgun for such a post: the
	 * shotgun coalesces flip completions and lets unrelated completions
	 * nudge the flip event (stray FLIP_OCCURRED -> the nvidia-drm
	 * dequeue WARN).  The caller's retry pump re-posts a refused edge.
	 */
	if (!posted && strict)
		return -ENOENT;

	/*
	 * Fallback when the event's source object could not be associated with
	 * the channel: nudge every registered event. The client's dispatcher
	 * re-reads each channel's state on any event, so a spurious wake-up is
	 * harmless (and this only runs when a submission was consumed).
	 */
	if (!posted) {
		for (i = 0; i < rm->events_n; i++) {
			if (!rm->events[i].valid)
				continue;
			/*
			 * r1765: display-channel events are driven 1:1 by
			 * the display engine and must not be nudged by
			 * unrelated completions.  The predicate answers
			 * false in the legacy default mode (gated on
			 * disp_events_strict), so this is inert unless the
			 * strict path is enabled.
			 */
			if (gsp_disp_engine_owns_object(vgpu,
							rm->events[i].h_src))
				continue;
			/*
			 * r580: apply the hint dedup to the per-completion
			 * shotgun. Every completion posts ALL registered
			 * events (the ABI gives no source association), so a
			 * completion burst burns the burst budget 8 records
			 * per completion and real wake-ups get dropped
			 * (r579 boot: events_dropped=724). A redundant
			 * re-post within 250 ms adds no wake-up - the
			 * client's dispatcher re-reads channel state on any
			 * event - and the 0.5 s hint re-posts late waiters.
			 */
			if (!force &&
			    time_before(jiffies, rm->events[i].last_post +
					GSPRM_EVENT_HINT_DEDUP))
				continue;
			gsp_rm_fill_ev_payload(rm, i, payload);
			{
				int rc = gsp_rm_send_flags(ctx,
							   gsp_rm_ev_function(),
							   gsp_rm_ev_sequence(rm),
							   0, payload,
							   sizeof(payload),
							   true);

				gsp_rm_evlog_post(vgpu, rm, i, "chanfb", rc);
				if (rc)
					continue;
			}
			rm->events[i].last_post = jiffies;
			posted++;
		}
	}

	if (posted) {
		rm->events_posted += posted;
		if (gsp_sema_dbg &&
		    (rm->events_posted <= 32 || (rm->events_posted % 5000) == 0))
			nv_vgpu_info(vgpu,
				     "vgsp-rm: post_event hSrc=0x%x posted=%d total=%llu",
				     h_src, posted, rm->events_posted);
	}
	return posted ? 0 : -ENOENT;
}

int gsp_rm_post_channel_event(struct nv_vgpu_device *vgpu, u32 h_src)
{
	return gsp_rm_post_channel_event_common(vgpu, h_src, false, false);
}

/*
 * r1765 strict variants (display engine, disp_events_strict=1): exact-match
 * only - no all-events fallback; -ENOENT rather than a shotgun when the
 * channel has no registered event (yet).
 */
int gsp_rm_post_channel_event_strict(struct nv_vgpu_device *vgpu, u32 h_src)
{
	return gsp_rm_post_channel_event_common(vgpu, h_src, false, true);
}

/*
 * Force a completion wake-up past the hint dedup.  The 250 ms dedup assumes a
 * recent post already woke the client, but a waiter that arrived after that
 * post misses it, and a busy event stream keeps refreshing every event's
 * stamp so the coalesced completion is never delivered (r1649: the X server's
 * display UPDATE completion was refused - the coincident hint returned
 * -EAGAIN because every event was inside the window - and the flip wait spun
 * in the nvidia ioctl forever).  Callers use this only for a refused
 * completion edge, rate-limited by their own retry window; the event burst
 * cap and the status-ring free-space discipline still apply inside
 * gsp_rm_send_flags().
 */
int gsp_rm_post_channel_event_force(struct nv_vgpu_device *vgpu, u32 h_src)
{
	return gsp_rm_post_channel_event_common(vgpu, h_src, true, false);
}

int gsp_rm_post_channel_event_client_force_alt(struct nv_vgpu_device *vgpu,
					       u32 h_client, u32 h_src,
					       u32 h_alt_src)
{
	struct gsp_emu_context *ctx = vgpu ? vgpu->gsp_comm_ctx : NULL;
	struct gsp_rm_emu *rm;
	u8 payload[32];
	u32 i;
	int posted = 0;

	if (vgpu && vgpu->is_wddm_guest)
		return 0;
	if (!h_client)
		return gsp_rm_post_channel_event_force(vgpu, h_src);
	if (!ctx)
		return -ENODEV;
	rm = ctx->rm_emu;
	if (!rm || !h_src)
		return -ENODEV;
	if (!rm->parsed)
		return -EAGAIN;

	/* Pass 1: exact match on channel handle (or wildcard h_src == 0). */
	for (i = 0; i < rm->events_n; i++) {
		int rc;

		if (!rm->events[i].valid || rm->events[i].h_client != h_client)
			continue;
		if (rm->events[i].h_src && rm->events[i].h_src != h_src)
			continue;
		if (gsp_disp_engine_owns_object(vgpu, rm->events[i].h_src))
			continue;
		gsp_rm_fill_ev_payload(rm, i, payload);
		rc = gsp_rm_send_flags(ctx, gsp_rm_ev_function(),
				       gsp_rm_ev_sequence(rm), 0,
				       payload, sizeof(payload), true);
		gsp_rm_evlog_post(vgpu, rm, i, "vchan", rc);
		if (rc == -EAGAIN)
			break;
		if (rc)
			continue;
		rm->events[i].last_post = jiffies;
		posted++;
	}

	/*
	 * Pass 2: exact match on the channel's 3D child object (e.g. Xorg DDX
	 * allocates its 0x79 completion event on child 0xc597 hSrc=0x19700
	 * rather than on the parent channel 0x1000014).
	 */
	if (!posted && h_alt_src && h_alt_src != h_src) {
		for (i = 0; i < rm->events_n; i++) {
			int rc;

			if (!rm->events[i].valid ||
			    rm->events[i].h_client != h_client)
				continue;
			if (rm->events[i].h_src != h_alt_src)
				continue;
			if ((rm->events[i].notify_index & 0xffffu) != 0u)
				continue;
			if (gsp_disp_engine_owns_object(vgpu,
							rm->events[i].h_src))
				continue;
			gsp_rm_fill_ev_payload(rm, i, payload);
			rc = gsp_rm_send_flags(ctx, gsp_rm_ev_function(),
					       gsp_rm_ev_sequence(rm), 0,
					       payload, sizeof(payload), true);
			gsp_rm_evlog_post(vgpu, rm, i, "vchan3d", rc);
			if (rc == -EAGAIN)
				break;
			if (rc)
				continue;
			rm->events[i].last_post = jiffies;
			posted++;
		}
	}

	/*
	 * Pass 3: same-client fallback for valid non-display channel/engine
	 * completion events (low 16-bit notify_index == 0 excludes subdevice,
	 * VBLANK and hotplug notifiers; display channels are shielded by
	 * gsp_disp_engine_owns_object). Never cross clients: when h_client
	 * registered zero events (e.g. a direct-GL client), return -ENOENT
	 * instead of spamming unrelated clients.
	 */
	if (!posted) {
		for (i = 0; i < rm->events_n; i++) {
			int rc;

			if (!rm->events[i].valid ||
			    rm->events[i].h_client != h_client)
				continue;
			if (gsp_disp_engine_owns_object(vgpu,
							rm->events[i].h_src))
				continue;
			if ((rm->events[i].notify_index & 0xffffu) != 0u)
				continue;
			gsp_rm_fill_ev_payload(rm, i, payload);
			rc = gsp_rm_send_flags(ctx, gsp_rm_ev_function(),
					       gsp_rm_ev_sequence(rm), 0,
					       payload, sizeof(payload), true);
			gsp_rm_evlog_post(vgpu, rm, i, "vchanfb", rc);
			if (rc == -EAGAIN)
				break;
			if (rc)
				continue;
			rm->events[i].last_post = jiffies;
			posted++;
		}
	}

	if (posted) {
		rm->events_posted += posted;
		return 0;
	}
	return -ENOENT;
}

int gsp_rm_post_channel_event_client_force(struct nv_vgpu_device *vgpu,
					   u32 h_client, u32 h_src)
{
	return gsp_rm_post_channel_event_client_force_alt(vgpu, h_client,
							  h_src, 0);
}

int gsp_rm_post_channel_event_force_strict(struct nv_vgpu_device *vgpu,
					   u32 h_src)
{
	return gsp_rm_post_channel_event_common(vgpu, h_src, true, true);
}

/*
 * r623 experiment: deliver a synthetic OS_ERROR_LOG (0x1006) record to the
 * guest's RM queue - the error report a real GSP sends into the client's
 * message queue when an engine faults. r618's synth-fault writes the channel
 * notifier and posts a generic event; after it, the NEXT client stuck
 * pre-submission (r620 atomics; r616b saxpy/math). If the guest's fault
 * handling marks the device recoverable only when the 0x1006 report arrives,
 * this record is the missing half. Payload mirrors the GSP ABI decode in
 * gsp_phys_booter.c (GSP_PHYS_OSERR_OFF_*): exceptType u32, runlistId u32,
 * chid u32, errString[256], prevXid u32. Manual/debug only.
 */
int gsp_rm_send_os_error_log(struct nv_vgpu_device *vgpu, u32 except_type,
			     u32 runlist_id, u32 chid, const char *engine)
{
	struct gsp_emu_context *ctx = vgpu ? vgpu->gsp_comm_ctx : NULL;
	struct gsp_rm_emu *rm;
	u8 payload[272] = {0};
	int rc;

	if (!ctx)
		return -ENODEV;
	rm = ctx->rm_emu;
	if (!rm || !rm->parsed)
		return -EAGAIN;

	memcpy(payload + 0, &except_type, 4);
	memcpy(payload + 4, &runlist_id, 4);
	memcpy(payload + 8, &chid, 4);
	snprintf((char *)payload + 12, 255, "ENGINE %s",
		 engine && *engine ? engine : "GR");
	/* prevXid stays 0 */

	rc = gsp_rm_send(ctx, 0x1006, (u32)rm->stat_seq + 1, 0, payload,
			 sizeof(payload));
	if (!rc)
		nv_vgpu_info(vgpu,
			     "vgsp-rm: OS_ERROR_LOG sent (synthetic) except=0x%x rl=%u chid=%u engine=%s\n",
			     except_type, runlist_id, chid,
			     engine && *engine ? engine : "GR");
	return rc;
}

/*
 * Debug: post the event record for one registered event (or all of them with
 * idx 0xffffffff). Used to test the guest's event path on demand without
 * waiting for a channel submission.
 */
static int gsp_rm_post_event_idx(struct gsp_emu_context *ctx, u32 idx)
{
	struct gsp_rm_emu *rm = ctx->rm_emu;
	u8 payload[32];
	int rc;

	if (idx >= rm->events_n || !rm->events[idx].valid)
		return -EINVAL;

	gsp_rm_fill_ev_payload(rm, idx, payload);

	rc = gsp_rm_send(ctx, gsp_rm_ev_function(),
			 gsp_rm_ev_sequence(rm), 0, payload, sizeof(payload));
	if (!rc)
		rm->events[idx].last_post = jiffies;
	return rc;
}

int gsp_rm_force_post(struct nv_vgpu_device *vgpu, u32 idx)
{
	struct gsp_emu_context *ctx = vgpu ? vgpu->gsp_comm_ctx : NULL;
	struct gsp_rm_emu *rm;
	u32 i;
	int n = 0, last = -ENOENT;

	if (!ctx)
		return -ENODEV;
	rm = ctx->rm_emu;
	if (!rm)
		return -ENODEV;

	if (idx != 0xffffffffu) {
		int r = gsp_rm_post_event_idx(ctx, idx);

		return r ? r : 1;
	}

	for (i = 0; i < rm->events_n; i++) {
		int r;

		/*
		 * m171: retired slots are not errors - skipping them
		 * keeps the hint's rc meaningful (a valid table must not
		 * report EINVAL because the last allocated slot is dead).
		 */
		if (!rm->events[i].valid)
			continue;
		r = gsp_rm_post_event_idx(ctx, i);
		if (r)
			last = r;
		else
			n++;
	}

	return n ? 0 : last;
}

/*
 * Post the completion event to every registered OS event (the classes the
 * guest allocates carry no source object, so a per-channel association is
 * not available in the ABI). Used by the service's completion hint so a
 * client that starts waiting after the event fired still gets a wake-up.
 *
 * m171: this is a HINT, and hints repeat every 0.5 s while the window is
 * open. Re-posting an event that a real completion post already woke moments
 * ago burns the burst budget and floods the status ring without adding a
 * wake-up, so skip events posted within GSPRM_EVENT_HINT_DEDUP. A waiter
 * that arrives after the edge still gets a re-post within half a second.
 */
int gsp_rm_post_all_events(struct nv_vgpu_device *vgpu)
{
	struct gsp_emu_context *ctx = vgpu ? vgpu->gsp_comm_ctx : NULL;
	struct gsp_rm_emu *rm;
	u8 payload[32];
	u32 i;
	int n = 0, skipped = 0;

	if (vgpu && vgpu->is_wddm_guest)
		return 0;
	if (!ctx)
		return -ENODEV;
	rm = ctx->rm_emu;
	if (!rm)
		return -ENODEV;

	for (i = 0; i < rm->events_n; i++) {
		if (!rm->events[i].valid)
			continue;
		/*
		 * r1765: the hint must not nudge display-channel events -
		 * they are driven 1:1 by the display engine's UPDATE
		 * completions.  False in the legacy default mode (the
		 * predicate is gated on disp_events_strict), so the hint is
		 * unchanged unless the strict path is enabled.
		 */
		if (gsp_disp_engine_owns_object(vgpu, rm->events[i].h_src))
			continue;
		if (time_before(jiffies, rm->events[i].last_post +
				GSPRM_EVENT_HINT_DEDUP)) {
			skipped++;
			continue;
		}

		gsp_rm_fill_ev_payload(rm, i, payload);
		{
			int rc = gsp_rm_send(ctx, gsp_rm_ev_function(),
					     gsp_rm_ev_sequence(rm), 0,
					     payload, sizeof(payload));

			gsp_rm_evlog_post(vgpu, rm, i, "all", rc);
			if (rc)
				continue;
		}
		rm->events[i].last_post = jiffies;
		n++;
	}

	/*
	 * r576 DIAG: the anomaly sentinel - valid events existed, none were
	 * dedup-skipped, yet not one post could be sent. Every send rc is in
	 * the EVPOST lines above (budget permitting).
	 */
	if (!n && !skipped && gsp_rm_ev_log_max &&
	    gsp_rm_ev_log < gsp_rm_ev_log_max) {
		gsp_rm_ev_log++;
		nv_vgpu_info(vgpu,
			     "vgsp-rm: EVPOST all: no postable event (events_n=%u dropped=%llu)",
			     rm->events_n, rm->events_dropped);
	}

	if (n)
		return 0;
	/*
	 * -EAGAIN: valid events existed but every one was dedup-skipped
	 * (normal during an active post burst); -ENOENT: nothing to post.
	 */
	return skipped ? -EAGAIN : -ENOENT;
}

/*
 * Debug: dump the msgq cursors (ours and the guest's) and the event table.
 * The guest's consumption cursor of the status queue lives in its own
 * command-queue buffer at the rxHdrOff it advertised (SWAP_RX queues store
 * the peer read pointer in the local buffer).
 */
int gsp_rm_dump_state(struct nv_vgpu_device *vgpu)
{
	struct gsp_emu_context *ctx = vgpu ? vgpu->gsp_comm_ctx : NULL;
	struct gsp_rm_emu *rm;
	u8 cmd_hdr[32] = {0}, stat_hdr[32] = {0};
	u32 cmd_write = 0, cmd_flags = 0, cmd_rxoff = 0, cmd_entryoff = 0;
	u32 stat_write = 0, stat_flags = 0, stat_rxoff = 0;
	u32 guest_read = 0xdeadbeef, our_cmd_read = 0xdeadbeef;
	u64 cmd_gpa_now = 0, stat_gpa_now = 0;
	int cmd_ret = -1, stat_ret = -1, gr_ret = -1;
	u32 i;

	if (!ctx)
		return -ENODEV;
	rm = ctx->rm_emu;
	if (!rm || !rm->parsed)
		return -ENODEV;

	cmd_gpa_now = gsp_rm_off_to_gpa(rm, rm->cmd_off);
	stat_gpa_now = gsp_rm_off_to_gpa(rm, rm->stat_off);

	cmd_ret = gsp_rm_read_buf(ctx, rm->cmd_off, cmd_hdr, sizeof(cmd_hdr));
	if (cmd_ret == 0) {
		memcpy(&cmd_write, cmd_hdr + 16, 4);
		memcpy(&cmd_flags, cmd_hdr + 20, 4);
		memcpy(&cmd_rxoff, cmd_hdr + 24, 4);
		memcpy(&cmd_entryoff, cmd_hdr + 28, 4);
	}
	stat_ret = gsp_rm_read_buf(ctx, rm->stat_off, stat_hdr, sizeof(stat_hdr));
	if (stat_ret == 0) {
		memcpy(&stat_write, stat_hdr + 16, 4);
		memcpy(&stat_flags, stat_hdr + 20, 4);
		memcpy(&stat_rxoff, stat_hdr + 24, 4);
	}

	if (cmd_rxoff && cmd_rxoff < 0x1000)
		gr_ret = gsp_rm_read_buf(ctx, rm->cmd_off + cmd_rxoff,
					 &guest_read, 4);
	if (stat_rxoff && stat_rxoff < 0x1000)
		gsp_rm_read_buf(ctx, rm->stat_off + stat_rxoff, &our_cmd_read, 4);

	nv_vgpu_info(vgpu,
		     "vgsp-rm: rmstate cmd{gpa=0x%llx->0x%llx off=0x%llx size=0x%x mc=%u ptes=%u read=%d our_read=%u hdr{wr=%u fl=0x%x rxoff=0x%x entryoff=0x%x}} stat{gpa=0x%llx->0x%llx off=0x%llx size=0x%x mc=%u read=%d our_write=%u seq=%u hdr{wr=%u fl=0x%x rxoff=0x%x ours_written=%u} guest_read=%u gr_ret=%d}",
		     rm->cmd_gpa, cmd_gpa_now, rm->cmd_off, rm->cmd_size,
		     rm->cmd_msgcount, rm->mq.pageTableEntryCount, cmd_ret,
		     rm->cmd_read, cmd_write, cmd_flags, cmd_rxoff, cmd_entryoff,
		     rm->stat_gpa, stat_gpa_now, rm->stat_off, rm->stat_size,
		     rm->stat_msgcount, stat_ret, rm->stat_write, rm->stat_seq,
		     stat_write, stat_flags, stat_rxoff, our_cmd_read,
		     guest_read, gr_ret);


	nv_vgpu_info(vgpu, "vgsp-rm: rmstate events_n=%u posted=%llu",
		     rm->events_n, rm->events_posted);

	for (i = 0; i < rm->events_n && i < GSPRM_MAX_EVENTS; i++) {
		if (!rm->events[i].valid)
			continue;
		nv_vgpu_info(vgpu,
			     "vgsp-rm:   event[%u] hClient=0x%x hEvent=0x%x hSrc=0x%x notifyIndex=0x%x data=0x%x",
			     i, rm->events[i].h_client, rm->events[i].h_event,
			     rm->events[i].h_src, rm->events[i].notify_index,
			     rm->events[i].data);
	}

	return 0;
}

/*
 * ============================================================
 * Queue-chain discovery (libos args -> RMARGS -> GSP_ARGUMENTS_CACHED)
 * ============================================================
 */

static int gsp_rm_parse_queue_chain(struct gsp_emu_context *ctx)
{
	struct gsp_rm_emu *rm = ctx->rm_emu;
	struct gsprm_libos_region *regions;
	int ret, i;
	u64 gsp_args_gpa = 0;
	u32 total_size;

	regions = kmalloc_array(GSPRM_MAX_LIBOS_REGIONS, sizeof(*regions),
				GFP_KERNEL);
	if (!regions)
		return -ENOMEM;

	/* 1. Read the libos init args array */
	ret = gsp_rm_read(ctx, rm->libos_args_gpa, regions,
			  GSPRM_MAX_LIBOS_REGIONS * sizeof(*regions));
	if (ret) {
		nv_vgpu_err(ctx->vgpu, "vgsp-rm: libos args read failed gpa=0x%llx ret=%d",
			    rm->libos_args_gpa, ret);
		goto out;
	}

	/* 2. Find the RMARGS region -> GSP_ARGUMENTS_CACHED */
	for (i = 0; i < GSPRM_MAX_LIBOS_REGIONS; i++) {
		if (regions[i].id8 == 0)
			break;
		nv_vgpu_info(ctx->vgpu, "vgsp-rm: libos region[%d] id8=0x%llx pa=0x%llx size=0x%llx kind=%u loc=%u",
			     i, regions[i].id8, regions[i].pa, regions[i].size,
			     regions[i].kind, regions[i].loc);
		if (regions[i].id8 == GSPRM_LIBOS_ID_RMARGS)
			gsp_args_gpa = regions[i].pa;
	}
	if (!gsp_args_gpa) {
		nv_vgpu_err(ctx->vgpu, "vgsp-rm: RMARGS region not found");
		ret = -ENOENT;
		goto out;
	}
	rm->gsp_args_gpa = gsp_args_gpa;

	/*
	 * 3. Read GSP_ARGUMENTS_CACHED:
	 *   - OpenRM 620+: starts with magic "GSP " (0x20505347) at +0, followed
	 *     by MESSAGE_QUEUE_INIT_ARGUMENTS (64 B) at +16 (flags@+0,
	 *     sharedMemPhysAddr@+8, cmdQueueOffset@+16, statQueueOffset@+24,
	 *     queueElementHdrSize@+32, Min@+36, Max@+40, hdrAlign@+44,
	 *     elemAlign@+48, pageTableEntryCount@+52).
	 * - OpenRM 570..610: starts directly with legacy MESSAGE_QUEUE_INIT_ARGUMENTS at +0.
	 */
	{
		u8 raw_args[80];
		u32 magic = 0;

		ret = gsp_rm_read(ctx, gsp_args_gpa, raw_args, sizeof(raw_args));
		if (ret) {
			nv_vgpu_err(ctx->vgpu, "vgsp-rm: GSP_ARGUMENTS_CACHED read failed ret=%d", ret);
			goto out;
		}
		memcpy(&magic, raw_args, 4);
		if (magic == GSPRM_GSP_ARGS_MAGIC) {
			u32 hdr_sz32 = 0, min32 = 0, max32 = 0, ptes32 = 0;

			memset(&rm->mq, 0, sizeof(rm->mq));
			memcpy(&rm->mq.sharedMemPhysAddr, raw_args + 24, 8);
			memcpy(&rm->mq.cmdQueueOffset,    raw_args + 32, 8);
			memcpy(&rm->mq.statQueueOffset,   raw_args + 40, 8);
			memcpy(&hdr_sz32,                 raw_args + 48, 4);
			memcpy(&min32,                    raw_args + 52, 4);
			memcpy(&max32,                    raw_args + 56, 4);
			memcpy(&rm->mq.queueHeaderAlign,  raw_args + 60, 4);
			memcpy(&rm->mq.queueElementAlign, raw_args + 64, 4);
			memcpy(&ptes32,                   raw_args + 68, 4);
			rm->mq.queueElementHdrSize = hdr_sz32;
			rm->mq.queueElementSizeMin = min32;
			rm->mq.queueElementSizeMax = max32;
			rm->mq.pageTableEntryCount = ptes32;
			rm->elem_is_mctp_v2 = true;
			rm->elem_is_mctp = true;
			rm->elem_hdr_size = (hdr_sz32 >= GSPRM_ELEM_HDR_SIZE_MCTP_V2 &&
					     hdr_sz32 <= 0x40u) ?
					    hdr_sz32 : GSPRM_ELEM_HDR_SIZE_MCTP_V2;
			rm->guest_ctrl_hdr_size = 40u;
			rm->cont_seq_inc = true;
			nv_vgpu_info(ctx->vgpu,
				     "vgsp-rm: detected OpenRM 620+ 'GSP ' MCTP v2 + GMCAPI framing (elemHdr=0x%x, ctrlHdr=40)",
				     rm->elem_hdr_size);
		} else {
			memcpy(&rm->mq, raw_args, sizeof(rm->mq));
			rm->elem_is_mctp_v2 = false;
		}
	}

	nv_vgpu_info(ctx->vgpu, "vgsp-rm: queue args sharedPA=0x%llx ptes=%u cmdOff=0x%llx statOff=0x%llx hdrSize=0x%llx elemMin=0x%llx elemMax=0x%llx hdrAlign=%u elemAlign=%u",
		     rm->mq.sharedMemPhysAddr, rm->mq.pageTableEntryCount,
		     rm->mq.cmdQueueOffset, rm->mq.statQueueOffset,
		     rm->mq.queueElementHdrSize, rm->mq.queueElementSizeMin,
		     rm->mq.queueElementSizeMax, rm->mq.queueHeaderAlign,
		     rm->mq.queueElementAlign);
	print_hex_dump(KERN_INFO, "GSPRM args raw: ", DUMP_PREFIX_OFFSET,
		       16, 8, &rm->mq, sizeof(rm->mq), false);

	if (!rm->mq.sharedMemPhysAddr || !rm->mq.pageTableEntryCount ||
	    rm->mq.pageTableEntryCount > 1024) {
		nv_vgpu_err(ctx->vgpu, "vgsp-rm: invalid queue args");
		ret = -EINVAL;
		goto out;
	}

	/*
	 * Auto-detect OpenRM 570..610 queue element framing when not R620+:
	 *   - 570..590: bytes +0x20.. are GSP_SR_INIT_ARGUMENTS (queueElementSizeMin == 0)
	 *     -> legacy 0x30 element header.
	 *   - 595: explicit queueElementSizeMin == 0x1000, queueElementHdrSize == 0x30
	 *     -> legacy 0x30 element header + 40 B control header + 580+ continuation seq.
	 *   - 610: explicit queueElementSizeMin == 0x1000, queueElementHdrSize == 0x10
	 * -> MCTP/NVDM 0x10 element header + 40 B control header + 580+ continuation seq.
	 */
	if (rm->elem_is_mctp_v2) {
		/* already configured above */
	} else if (rm->mq.queueElementSizeMin == GSPRM_QUEUE_ELEMENT_SIZE &&
	    rm->mq.queueElementHdrSize == GSPRM_ELEM_HDR_SIZE_MCTP) {
		rm->elem_hdr_size = GSPRM_ELEM_HDR_SIZE_MCTP;
		rm->elem_is_mctp = true;
		rm->guest_ctrl_hdr_size = 40u;
		rm->cont_seq_inc = true;
		nv_vgpu_info(ctx->vgpu,
			     "vgsp-rm: detected OpenRM 610+ MCTP/NVDM queue framing (elemHdr=0x10, ctrlHdr=40)");
	} else if (rm->mq.queueElementSizeMin == GSPRM_QUEUE_ELEMENT_SIZE &&
		   rm->mq.queueElementHdrSize == GSPRM_ELEM_HDR_SIZE) {
		rm->elem_hdr_size = GSPRM_ELEM_HDR_SIZE;
		rm->elem_is_mctp = false;
		rm->guest_ctrl_hdr_size = 40u;
		rm->cont_seq_inc = true;
		nv_vgpu_info(ctx->vgpu,
			     "vgsp-rm: detected OpenRM 595 explicit queue framing (elemHdr=0x30, ctrlHdr=40)");
	} else {
		rm->elem_hdr_size = GSPRM_ELEM_HDR_SIZE;
		rm->elem_is_mctp = false;
		rm->guest_ctrl_hdr_size = (ctx->vgpu && ctx->vgpu->is_gb10b) ? 40u : 0u;
		rm->cont_seq_inc = (ctx->vgpu && ctx->vgpu->is_gb10b);
	}

	/* 4. Read the page table (RmPhysAddr per 4K page of the shared buffer) */
	/* A retry (or a post-reset re-parse) must not leak the previous table. */
	kfree(rm->ptes);
	rm->ptes = kmalloc_array(rm->mq.pageTableEntryCount, sizeof(u64),
				 GFP_KERNEL);
	if (!rm->ptes) {
		ret = -ENOMEM;
		goto out;
	}
	ret = gsp_rm_read(ctx, rm->mq.sharedMemPhysAddr, rm->ptes,
			  rm->mq.pageTableEntryCount * sizeof(u64));
	if (ret) {
		nv_vgpu_err(ctx->vgpu, "vgsp-rm: page table read failed ret=%d", ret);
		goto out;
	}

	/*
	 * 5. Compute queue geometry. NOTE: the shared buffer is
	 * NV_MEMORY_NONCONTIGUOUS - only queue-offsets are linear, GPAs are
	 * not. Every access must translate through rm->ptes (gsp_rm_off_to_gpa).
	 */
	rm->cmd_off = rm->mq.cmdQueueOffset;
	rm->stat_off = rm->mq.statQueueOffset;
	rm->cmd_gpa = gsp_rm_off_to_gpa(rm, rm->cmd_off);
	rm->stat_gpa = gsp_rm_off_to_gpa(rm, rm->stat_off);
	rm->cmd_size = (u32)(rm->mq.statQueueOffset - rm->mq.cmdQueueOffset);
	total_size = rm->mq.pageTableEntryCount << 12;
	rm->stat_size = total_size - (u32)rm->mq.statQueueOffset;
	rm->entry_off = 0x1000; /* ALIGN_UP(0x20 + 4, 1 << elemAlign(12)) */
	rm->cmd_msgcount = (rm->cmd_size - rm->entry_off) / GSPRM_QUEUE_ELEMENT_SIZE;
	rm->stat_msgcount = (rm->stat_size - rm->entry_off) / GSPRM_QUEUE_ELEMENT_SIZE;

	if (!rm->cmd_gpa || !rm->stat_gpa || !rm->cmd_msgcount || !rm->stat_msgcount) {
		nv_vgpu_err(ctx->vgpu, "vgsp-rm: bad queue geometry cmd_gpa=0x%llx stat_gpa=0x%llx cmd_mc=%u stat_mc=%u",
			    rm->cmd_gpa, rm->stat_gpa, rm->cmd_msgcount,
			    rm->stat_msgcount);
		ret = -EINVAL;
		goto out;
	}

	nv_vgpu_info(ctx->vgpu, "vgsp-rm: cmd queue gpa=0x%llx size=0x%x mc=%u; status queue gpa=0x%llx size=0x%x mc=%u",
		     rm->cmd_gpa, rm->cmd_size, rm->cmd_msgcount,
		     rm->stat_gpa, rm->stat_size, rm->stat_msgcount);

	ret = 0;
out:
	kfree(regions);
	return ret;
}

/*
 * Write the status queue TX header (what GSP-RM's msgqTxCreate produces).
 */
static int gsp_rm_link_status_queue(struct gsp_emu_context *ctx)
{
	struct gsp_rm_emu *rm = ctx->rm_emu;
	struct gsprm_msgq_tx_header tx;
	u32 zero = 0;
	int ret;

	if (rm->elem_is_mctp_v2) {
		/*
		 * MSGQ Protocol v2.0 (OpenRM 620+):
		 *   +0x00 u16 versionMajor=2, u16 versionMinor=0
		 *   +0x04 u32 size
		 *   +0x08 u32 msgSize
		 *   +0x0c u32 msgCount
		 *   +0x10 u32 entryOff
		 *   +0x14 u32 reserved[3]
		 * Head/tail pointers are monotonic counters in BAR0 registers:
		 *   0x110c00 QUEUE_HEAD(0) = cmd writePtr (guest)
		 *   0x110c04 QUEUE_TAIL(0) = cmd readPtr  (host)
		 *   0x110c80 MSGQ_HEAD(0)  = stat writePtr (host)
		 * 0x110c84 MSGQ_TAIL(0)  = stat readPtr  (guest)
		 */
		u8 v2[32] = { 0 };
		u16 maj = 2u, min = 0u;
		u32 msz = GSPRM_QUEUE_ELEMENT_SIZE;

		memcpy(v2 + 0x00, &maj, 2);
		memcpy(v2 + 0x02, &min, 2);
		memcpy(v2 + 0x04, &rm->stat_size, 4);
		memcpy(v2 + 0x08, &msz, 4);
		memcpy(v2 + 0x0c, &rm->stat_msgcount, 4);
		memcpy(v2 + 0x10, &rm->entry_off, 4);
		gsp_emu_shadow_write32(ctx, 0x110c04u, 0);
		gsp_emu_shadow_write32(ctx, 0x110c80u, 0);
		ret = gsp_rm_write_buf(ctx, rm->stat_off, v2, sizeof(v2));
		if (ret) {
			nv_vgpu_err(ctx->vgpu, "vgsp-rm: status TX v2 header write failed ret=%d", ret);
			return ret;
		}
		nv_vgpu_info(ctx->vgpu, "vgsp-rm: status queue linked v2.0 (size=0x%x msgCount=%u)",
			     rm->stat_size, rm->stat_msgcount);
		return 0;
	}

	memset(&tx, 0, sizeof(tx));
	tx.version = GSPRM_MSGQ_VERSION;
	tx.size = rm->stat_size;
	tx.msgSize = GSPRM_QUEUE_ELEMENT_SIZE;
	tx.msgCount = rm->stat_msgcount;
	tx.writePtr = 0;
	tx.flags = GSPRM_MSGQ_FLAGS_SWAP_RX;
	tx.rxHdrOff = 0x20; /* ALIGN_UP(sizeof(msgqTxHeader)=32, 1<<hdrAlign(4)=16) */
	tx.entryOff = rm->entry_off;

	ret = gsp_rm_write_buf(ctx, rm->stat_off, &tx, sizeof(tx));
	if (ret) {
		nv_vgpu_err(ctx->vgpu, "vgsp-rm: status TX header write failed ret=%d", ret);
		return ret;
	}

	/* status queue RX header (our command-queue read position, swap mode) */
	ret = gsp_rm_write_buf(ctx, rm->stat_off + tx.rxHdrOff,
			       &zero, sizeof(zero));
	if (ret) {
		nv_vgpu_err(ctx->vgpu, "vgsp-rm: status RX header write failed ret=%d", ret);
		return ret;
	}

	nv_vgpu_info(ctx->vgpu, "vgsp-rm: status queue linked (size=0x%x msgCount=%u)",
		     tx.size, tx.msgCount);
	return 0;
}

/*
 * ============================================================
 * Command processing
 * ============================================================
 */

static const char *gsp_rm_rpc_name(u32 function)
{
	switch (function) {
	case GSPRM_RPC_FUNC_SET_GUEST_SYSTEM_INFO:	return "SET_GUEST_SYSTEM_INFO";
	case GSPRM_RPC_FUNC_ALLOC_ROOT:			return "ALLOC_ROOT";
	case GSPRM_RPC_FUNC_GET_GSP_STATIC_INFO:	return "GET_GSP_STATIC_INFO";
	case GSPRM_RPC_FUNC_GSP_SET_SYSTEM_INFO:	return "GSP_SET_SYSTEM_INFO";
	case GSPRM_RPC_FUNC_SET_REGISTRY:		return "SET_REGISTRY";
	case GSPRM_RPC_FUNC_CONTINUATION_RECORD:	return "CONTINUATION_RECORD";
	case GSPRM_RPC_FUNC_SET_PAGE_DIRECTORY:		return "SET_PAGE_DIRECTORY";
	case GSPRM_RPC_FUNC_UNSET_PAGE_DIRECTORY:	return "UNSET_PAGE_DIRECTORY";
	case GSPRM_RPC_FUNC_GSP_RM_CONTROL:		return "GSP_RM_CONTROL";
	case GSPRM_RPC_FUNC_UNLOADING_GUEST_DRIVER:	return "UNLOADING_GUEST_DRIVER";
	case GSPRM_RPC_FUNC_UPDATE_BAR_PDE:		return "UPDATE_BAR_PDE";
	case GSPRM_RPC_FUNC_DUP_OBJECT:			return "DUP_OBJECT";
	case GSPRM_RPC_FUNC_SET_SURFACE_PROPERTIES:	return "SET_SURFACE_PROPERTIES";
	case GSPRM_RPC_FUNC_CLEANUP_SURFACE:		return "CLEANUP_SURFACE";
	case GSPRM_RPC_EVENT_UPDATE_GRID_DISPLAYLESS_PARAMS:
							return "UPDATE_GRID_DISPLAYLESS_PARAMS";
	default:					return "UNKNOWN";
	}
}

/*
 * Push NV_VGPU_MSG_EVENT_UPDATE_GRID_DISPLAYLESS_PARAMS (0x1028) ahead of an
 * early synchronous RPC reply for WDDM guests so unmodified Windows Kernel-RM
 * updates OBJGRIDDISPLAYLESS from its 1280x1024 default to full resolution
 * before display mode enumeration on NVA083_GRID_DISPLAYLESS.
 */
static inline bool gsp_rm_vgpu_disp_enabled(const struct gsp_emu_context *ctx)
{
	return gsp_disp_engine_vgpu_enabled() &&
	       !(ctx && vgsp_is_host_client(ctx->vgpu));
}

static void gsp_rm_maybe_send_grid_displayless_params(struct gsp_emu_context *ctx)
{
	struct gsp_rm_emu *rm = ctx->rm_emu;
	struct {
		__le32 num_heads;
		__le32 max_h_res;
		__le32 max_v_res;
		__le32 pad;
		__le64 max_pixels;
	} __packed gdp;

	if (!rm || rm->grid_displayless_params_sent ||
	    !gsp_rm_vgpu_disp_enabled(ctx) ||
	    !ctx->vgpu || !ctx->vgpu->is_wddm_guest)
		return;

	gdp.num_heads  = cpu_to_le32(1u);
	gdp.max_h_res  = cpu_to_le32(7680u);
	gdp.max_v_res  = cpu_to_le32(4320u);
	gdp.pad        = 0;
	gdp.max_pixels = cpu_to_le64(7680ULL * 4320ULL);

	if (!gsp_rm_send(ctx, GSPRM_RPC_EVENT_UPDATE_GRID_DISPLAYLESS_PARAMS,
			 0, 0, &gdp, sizeof(gdp))) {
		rm->grid_displayless_params_sent = true;
		pr_info("vgsp-rm: sent UPDATE_GRID_DISPLAYLESS_PARAMS (0x%x): heads=1 max=%ux%u maxPixels=%llu\n",
			GSPRM_RPC_EVENT_UPDATE_GRID_DISPLAYLESS_PARAMS,
			7680u, 4320u, (unsigned long long)(7680ULL * 4320ULL));
	}
}

/*
 * SET_GUEST_SYSTEM_INFO: the driver negotiates the RPC interface version
 * from the reply's vgxVersionMajorNum/MinorNum fields. Without them the
 * version-gated HALs stay stubs and every subsequent RPC fails with
 * NV_VGPU_MSG_RESULT_RPC_UNKNOWN_FUNCTION (0xff100001). Echo the driver's
 * own version back (no host-guest version skew).
 */
static void gsp_rm_handle_set_guest_system_info(struct gsp_emu_context *ctx,
						const u8 *elem,
						u32 sequence)
{
	struct gsp_rm_emu *rm = ctx->rm_emu;
	const u8 *req_data = elem + gsp_rm_elem_hdr_size(rm) +
			     sizeof(struct gsprm_rpc_header);
	u8 *reply;
	u32 major, minor;

	memcpy(&major, req_data + 0, 4);
	memcpy(&minor, req_data + 4, 4);
	if (!major)
		major = GSPRM_VGX_VERSION_MAJOR;
	if (!minor && major != GSPRM_VGX_VERSION_MAJOR)
		minor = GSPRM_VGX_VERSION_MINOR;

	/*
	 * Detect Windows WDDM guests early from guestVersion/guestTitle before
	 * FIFO_GET_DEVICE_INFO_TABLE so OS-specific engine topology applies.
	 */
	if (ctx->vgpu && !ctx->vgpu->is_gb10b) {
		char gver[64], gtitle[64];

		memcpy(gver, req_data + 0x118, sizeof(gver) - 1);
		gver[sizeof(gver) - 1] = '\0';
		memcpy(gtitle, req_data + 0x218, sizeof(gtitle) - 1);
		gtitle[sizeof(gtitle) - 1] = '\0';
		if (strnstr(gver, "Windows", sizeof(gver)) ||
		    strnstr(gtitle, "Windows", sizeof(gtitle))) {
			ctx->vgpu->is_wddm_guest = true;
			nv_vgpu_info(ctx->vgpu,
				     "vgsp-rm: WDDM guest detected via SET_GUEST_SYSTEM_INFO (ver=\"%s\" title=\"%s\")",
				     gver, gtitle);
		}
	}

	reply = kzalloc(GSPRM_SET_GUEST_INFO_SIZE, GFP_KERNEL);
	if (!reply)
		return;
	memcpy(reply + 0, &major, 4);
	memcpy(reply + 4, &minor, 4);

	nv_vgpu_info(ctx->vgpu, "vgsp-rm: SET_GUEST_SYSTEM_INFO seq=%u -> VGX %u.%u",
		     sequence, major, minor);

	if (gsp_rm_send(ctx, GSPRM_RPC_FUNC_SET_GUEST_SYSTEM_INFO, sequence, 0,
			reply, GSPRM_SET_GUEST_INFO_SIZE))
		nv_vgpu_err(ctx->vgpu, "vgsp-rm: SET_GUEST_SYSTEM_INFO reply send failed");
	else
		rm->rpcs_replied++;

	kfree(reply);
}

/*
 * ============================================================
 * GET_GSP_STATIC_INFO (function 65)
 *
 * Compiler-verified GspStaticConfigInfo layouts across OpenRM 570..610+:
 *   - 570.x / 575.x: 1656 B (48 B fbRegion stride, grCaps + fb masks)
 *   - 580.x:         1792 B (56 B fbRegion stride, grCaps + fb masks)
 *   - 590.x:         1808 B (56 B fbRegion stride, +bPdiValid/pdi)
 *   - 595.x:         1592 B (56 B fbRegion stride, grCaps/fb masks/unicode removed)
 *   - 610.x:         1600 B (56 B fbRegion stride, +vbiosRevision/OemRevision)
 * Every OpenRM client sends sizeof(GspStaticConfigInfo) in rpc_hdr->length - 32.
 * ============================================================
 */

struct gsp_sci_layout {
	const char *label;
	u32 total_size;
	s32 off_grCapsBits;		/* -1 if removed (595+) */
	u32 off_gidInfo;
	u32 off_SKUInfo;
	u32 off_fbRegionInfoParams;
	u32 fb_region_params_size;	/* 776 (48B stride) or 904 (56B stride) */
	u32 fb_region_stride;		/* 48 or 56 */
	u32 off_sriovCaps;
	u32 off_sriovMaxGfid;
	u32 off_engineCaps;
	u32 off_poisonFuseEnabled;
	u32 off_fb_length;
	s32 off_fbio_mask;		/* -1 if removed (595+) */
	s32 off_fb_bus_width;
	s32 off_fb_ram_type;
	s32 off_fbp_mask;
	s32 off_l2_cache_size;
	u32 off_gpuNameString;
	u32 off_gpuShortNameString;
	u32 off_bIsMobile;
	u32 off_bar1PdeBase;
	u32 off_bar2PdeBase;
	u32 off_bVbiosValid;
	u32 off_vbiosSubVendor;
	u32 off_vbiosSubDevice;
	u32 off_hInternalClient;
	u32 off_hInternalDevice;
	u32 off_hInternalSubdevice;
	u32 off_fwWprLayoutOffset;
};

static const struct gsp_sci_layout gsp_sci_layouts[] = {
	{ /* OpenRM 570.x / 575.x */
		.label = "570/575",
		.total_size = 1656,
		.off_grCapsBits = 0,
		.off_gidInfo = 24,
		.off_SKUInfo = 292,
		.off_fbRegionInfoParams = 344,
		.fb_region_params_size = 776,
		.fb_region_stride = 48,
		.off_sriovCaps = 1120,
		.off_sriovMaxGfid = 1200,
		.off_engineCaps = 1204,
		.off_poisonFuseEnabled = 1216,
		.off_fb_length = 1224,
		.off_fbio_mask = 1232,
		.off_fb_bus_width = 1240,
		.off_fb_ram_type = 1244,
		.off_fbp_mask = 1248,
		.off_l2_cache_size = 1256,
		.off_gpuNameString = 1260,
		.off_gpuShortNameString = 1324,
		.off_bIsMobile = 1524,
		.off_bar1PdeBase = 1536,
		.off_bar2PdeBase = 1544,
		.off_bVbiosValid = 1552,
		.off_vbiosSubVendor = 1556,
		.off_vbiosSubDevice = 1560,
		.off_hInternalClient = 1600,
		.off_hInternalDevice = 1604,
		.off_hInternalSubdevice = 1608,
		.off_fwWprLayoutOffset = 1640,
	},
	{ /* OpenRM 580.x */
		.label = "580",
		.total_size = 1792,
		.off_grCapsBits = 0,
		.off_gidInfo = 24,
		.off_SKUInfo = 292,
		.off_fbRegionInfoParams = 344,
		.fb_region_params_size = 904,
		.fb_region_stride = 56,
		.off_sriovCaps = 1248,
		.off_sriovMaxGfid = 1328,
		.off_engineCaps = 1332,
		.off_poisonFuseEnabled = 1344,
		.off_fb_length = 1352,
		.off_fbio_mask = 1360,
		.off_fb_bus_width = 1368,
		.off_fb_ram_type = 1372,
		.off_fbp_mask = 1376,
		.off_l2_cache_size = 1384,
		.off_gpuNameString = 1388,
		.off_gpuShortNameString = 1452,
		.off_bIsMobile = 1652,
		.off_bar1PdeBase = 1664,
		.off_bar2PdeBase = 1672,
		.off_bVbiosValid = 1680,
		.off_vbiosSubVendor = 1684,
		.off_vbiosSubDevice = 1688,
		.off_hInternalClient = 1728,
		.off_hInternalDevice = 1732,
		.off_hInternalSubdevice = 1736,
		.off_fwWprLayoutOffset = 1768,
	},
	{ /* OpenRM 590.x */
		.label = "590",
		.total_size = 1808,
		.off_grCapsBits = 0,
		.off_gidInfo = 24,
		.off_SKUInfo = 292,
		.off_fbRegionInfoParams = 344,
		.fb_region_params_size = 904,
		.fb_region_stride = 56,
		.off_sriovCaps = 1264,
		.off_sriovMaxGfid = 1344,
		.off_engineCaps = 1348,
		.off_poisonFuseEnabled = 1360,
		.off_fb_length = 1368,
		.off_fbio_mask = 1376,
		.off_fb_bus_width = 1384,
		.off_fb_ram_type = 1388,
		.off_fbp_mask = 1392,
		.off_l2_cache_size = 1400,
		.off_gpuNameString = 1404,
		.off_gpuShortNameString = 1468,
		.off_bIsMobile = 1668,
		.off_bar1PdeBase = 1680,
		.off_bar2PdeBase = 1688,
		.off_bVbiosValid = 1696,
		.off_vbiosSubVendor = 1700,
		.off_vbiosSubDevice = 1704,
		.off_hInternalClient = 1744,
		.off_hInternalDevice = 1748,
		.off_hInternalSubdevice = 1752,
		.off_fwWprLayoutOffset = 1784,
	},
	{ /* OpenRM 595.x */
		.label = "595",
		.total_size = 1592,
		.off_grCapsBits = -1,
		.off_gidInfo = 0,
		.off_SKUInfo = 268,
		.off_fbRegionInfoParams = 320,
		.fb_region_params_size = 904,
		.fb_region_stride = 56,
		.off_sriovCaps = 1240,
		.off_sriovMaxGfid = 1320,
		.off_engineCaps = 1324,
		.off_poisonFuseEnabled = 1336,
		.off_fb_length = 1344,
		.off_fbio_mask = -1,
		.off_fb_bus_width = -1,
		.off_fb_ram_type = -1,
		.off_fbp_mask = -1,
		.off_l2_cache_size = -1,
		.off_gpuNameString = 1352,
		.off_gpuShortNameString = 1416,
		.off_bIsMobile = 1488,
		.off_bar1PdeBase = 1504,
		.off_bar2PdeBase = 1512,
		.off_bVbiosValid = 1520,
		.off_vbiosSubVendor = 1524,
		.off_vbiosSubDevice = 1528,
		.off_hInternalClient = 1536,
		.off_hInternalDevice = 1540,
		.off_hInternalSubdevice = 1544,
		.off_fwWprLayoutOffset = 1568,
	},
	{ /* OpenRM 610.x */
		.label = "610",
		.total_size = 1600,
		.off_grCapsBits = -1,
		.off_gidInfo = 0,
		.off_SKUInfo = 268,
		.off_fbRegionInfoParams = 320,
		.fb_region_params_size = 904,
		.fb_region_stride = 56,
		.off_sriovCaps = 1240,
		.off_sriovMaxGfid = 1320,
		.off_engineCaps = 1324,
		.off_poisonFuseEnabled = 1336,
		.off_fb_length = 1344,
		.off_fbio_mask = -1,
		.off_fb_bus_width = -1,
		.off_fb_ram_type = -1,
		.off_fbp_mask = -1,
		.off_l2_cache_size = -1,
		.off_gpuNameString = 1352,
		.off_gpuShortNameString = 1416,
		.off_bIsMobile = 1488,
		.off_bar1PdeBase = 1504,
		.off_bar2PdeBase = 1512,
		.off_bVbiosValid = 1520,
		.off_vbiosSubVendor = 1524,
		.off_vbiosSubDevice = 1528,
		.off_hInternalClient = 1544,
		.off_hInternalDevice = 1548,
		.off_hInternalSubdevice = 1552,
		.off_fwWprLayoutOffset = 1576,
	},
};

static const struct gsp_sci_layout *gsp_sci_layout_for_size(u32 sz)
{
	u32 i;

	for (i = 0; i < ARRAY_SIZE(gsp_sci_layouts); i++) {
		if (gsp_sci_layouts[i].total_size == sz)
			return &gsp_sci_layouts[i];
	}
	return NULL;
}

static void gsp_rm_build_static_info_layout(u8 *buf,
					    const struct gsp_sci_layout *l,
					    u64 fb_size)
{
	u64 val64;
	u32 val32;
	u8 *p;

	memset(buf, 0, l->total_size);

	if (l->off_grCapsBits >= 0)
		buf[l->off_grCapsBits] = 0x01;	/* GR present */

	/* gidInfo (268 bytes): index(4) + flags(4) + length(4) + data(256) */
	p = buf + l->off_gidInfo;
	val32 = 0;		memcpy(p + 0, &val32, 4);	/* index */
	val32 = 0x80000000;	memcpy(p + 4, &val32, 4);	/* flags: valid */
	val32 = 16;		memcpy(p + 8, &val32, 4);	/* length = 16 (UUID) */
	memcpy(p + 12, "GPU-9da5e221-18", 15);

	/* SKUInfo (48 bytes) */
	p = buf + l->off_SKUInfo;
	memcpy(p + 4, "TU104", 5);	/* chipSKU */
	memcpy(p + 13, "400", 3);	/* chipSKUMod */
	memcpy(p + 20, "N18E", 4);	/* project */
	memcpy(p + 24, "G3", 2);	/* projectSKU */

	/* fbRegionInfoParams (776 B or 904 B; region[0] layout 0..47 identical) */
	p = buf + l->off_fbRegionInfoParams;
	val32 = 1;		memcpy(p, &val32, 4);		/* numFBRegions = 1 */
	{
		struct tu104_fb_region *region = (void *)(p + 8); /* 8-aligned */

		val64 = 0;		memcpy(&region->base, &val64, 8);
		val64 = (fb_size - 1);
		memcpy(&region->limit, &val64, 8);
		val64 = 0;		memcpy(&region->reserved, &val64, 8);
		val32 = 0;		memcpy(&region->performance, &val32, 4);
		region->supportCompressed = 0;
		region->supportISO = 1;
		region->bProtected = 0;
		memset(region->blackList, 0, sizeof(region->blackList));
	}

	val32 = 0;
	memcpy(buf + l->off_sriovMaxGfid, &val32, 4);

	/* engineCaps (12 bytes): GR0|CE0-4|COPY14|NVDEC0|NVDEC1 + NVENC0|SW|SEC2|HOST|PMU|FBFLCN */
	val32 = 0x60803E02;
	memcpy(buf + l->off_engineCaps, &val32, 4);
	val32 = 0x00362020;
	memcpy(buf + l->off_engineCaps + 4, &val32, 4);
	val32 = 0;
	memcpy(buf + l->off_engineCaps + 8, &val32, 4);

	buf[l->off_poisonFuseEnabled] = 0;

	val64 = fb_size;
	memcpy(buf + l->off_fb_length, &val64, 8);

	if (l->off_fbio_mask >= 0) {
		val64 = 0xFF;
		memcpy(buf + l->off_fbio_mask, &val64, 8);
	}
	if (l->off_fb_bus_width >= 0) {
		val32 = 256;
		memcpy(buf + l->off_fb_bus_width, &val32, 4);
	}
	if (l->off_fb_ram_type >= 0) {
		val32 = 6; /* GDDR6 */
		memcpy(buf + l->off_fb_ram_type, &val32, 4);
	}
	if (l->off_fbp_mask >= 0) {
		val64 = 0x3F;
		memcpy(buf + l->off_fbp_mask, &val64, 8);
	}
	if (l->off_l2_cache_size >= 0) {
		val32 = 0x400000;
		memcpy(buf + l->off_l2_cache_size, &val32, 4);
	}

	strscpy((char *)(buf + l->off_gpuNameString),
		"NVIDIA GeForce RTX 2080 SUPER", 64);
	strscpy((char *)(buf + l->off_gpuShortNameString), "TU104", 64);

	buf[l->off_bIsMobile] = 1;	/* Mobile/Max-Q */

	val64 = (fb_size >= 0x400000ULL) ? (fb_size - 0x200000ULL) : 0;
	memcpy(buf + l->off_bar1PdeBase, &val64, 8);
	val64 = (fb_size >= 0x400000ULL) ? (fb_size - 0x1ff000ULL) : 0;
	memcpy(buf + l->off_bar2PdeBase, &val64, 8);

	buf[l->off_bVbiosValid] = 1;
	val32 = 0x1043;
	memcpy(buf + l->off_vbiosSubVendor, &val32, 4);
	val32 = 0x1F01;
	memcpy(buf + l->off_vbiosSubDevice, &val32, 4);

	val32 = TU104_H_INTERNAL_CLIENT;
	memcpy(buf + l->off_hInternalClient, &val32, 4);
	val32 = TU104_H_INTERNAL_DEVICE;
	memcpy(buf + l->off_hInternalDevice, &val32, 4);
	val32 = TU104_H_INTERNAL_SUBDEVICE;
	memcpy(buf + l->off_hInternalSubdevice, &val32, 4);

	val64 = 0;
	memcpy(buf + l->off_fwWprLayoutOffset, &val64, 8);
	val64 = fb_size - 0x200000; /* frtsOffset = fbSize - 2MB */
	memcpy(buf + l->off_fwWprLayoutOffset + 8, &val64, 8);
}

/*
 * Translate a live host GSP-RM GspStaticConfigInfo snapshot from src_lay
 * (e.g. 570 1656B or 580 1792B) into dst_lay (any 570..610 guest ABI).
 */
static bool gsp_rm_translate_static_info(const u8 *src, u32 src_len,
					 u8 *dst,
					 const struct gsp_sci_layout *dst_lay)
{
	const struct gsp_sci_layout *src_lay = gsp_sci_layout_for_size(src_len);
	u32 num_regions = 0, i;

	if (!src_lay || !dst_lay)
		return false;

	if (src_lay == dst_lay) {
		memcpy(dst, src, dst_lay->total_size);
		return true;
	}

	memset(dst, 0, dst_lay->total_size);
	if (src_lay->off_grCapsBits >= 0 && dst_lay->off_grCapsBits >= 0)
		memcpy(dst + dst_lay->off_grCapsBits,
		       src + src_lay->off_grCapsBits, 23);
	memcpy(dst + dst_lay->off_gidInfo, src + src_lay->off_gidInfo, 268);
	memcpy(dst + dst_lay->off_SKUInfo, src + src_lay->off_SKUInfo, 48);

	/* Translate fbRegionInfoParams with 48B <-> 56B region stride conversion */
	memcpy(&num_regions, src + src_lay->off_fbRegionInfoParams, 4);
	if (num_regions > 16)
		num_regions = 16;
	memcpy(dst + dst_lay->off_fbRegionInfoParams, &num_regions, 4);
	for (i = 0; i < num_regions; i++) {
		u32 copy_sz = min(src_lay->fb_region_stride,
				  dst_lay->fb_region_stride);
		memcpy(dst + dst_lay->off_fbRegionInfoParams + 8 +
		       i * dst_lay->fb_region_stride,
		       src + src_lay->off_fbRegionInfoParams + 8 +
		       i * src_lay->fb_region_stride, copy_sz);
	}

	memcpy(dst + dst_lay->off_sriovCaps, src + src_lay->off_sriovCaps, 80);
	memcpy(dst + dst_lay->off_sriovMaxGfid, src + src_lay->off_sriovMaxGfid, 4);
	memcpy(dst + dst_lay->off_engineCaps, src + src_lay->off_engineCaps, 12);
	dst[dst_lay->off_poisonFuseEnabled] = src[src_lay->off_poisonFuseEnabled];
	memcpy(dst + dst_lay->off_fb_length, src + src_lay->off_fb_length, 8);

	if (src_lay->off_fbio_mask >= 0 && dst_lay->off_fbio_mask >= 0)
		memcpy(dst + dst_lay->off_fbio_mask, src + src_lay->off_fbio_mask, 8);
	if (src_lay->off_fb_bus_width >= 0 && dst_lay->off_fb_bus_width >= 0)
		memcpy(dst + dst_lay->off_fb_bus_width, src + src_lay->off_fb_bus_width, 4);
	if (src_lay->off_fb_ram_type >= 0 && dst_lay->off_fb_ram_type >= 0)
		memcpy(dst + dst_lay->off_fb_ram_type, src + src_lay->off_fb_ram_type, 4);
	if (src_lay->off_fbp_mask >= 0 && dst_lay->off_fbp_mask >= 0)
		memcpy(dst + dst_lay->off_fbp_mask, src + src_lay->off_fbp_mask, 8);
	if (src_lay->off_l2_cache_size >= 0 && dst_lay->off_l2_cache_size >= 0)
		memcpy(dst + dst_lay->off_l2_cache_size, src + src_lay->off_l2_cache_size, 4);

	memcpy(dst + dst_lay->off_gpuNameString, src + src_lay->off_gpuNameString, 64);
	memcpy(dst + dst_lay->off_gpuShortNameString, src + src_lay->off_gpuShortNameString, 64);
	/* Copy branding flags block (14 bytes starting at bGpuInternalSku = bIsMobile - 8) */
	memcpy(dst + dst_lay->off_bIsMobile - 8, src + src_lay->off_bIsMobile - 8, 14);
	memcpy(dst + dst_lay->off_bar1PdeBase, src + src_lay->off_bar1PdeBase, 8);
	memcpy(dst + dst_lay->off_bar2PdeBase, src + src_lay->off_bar2PdeBase, 8);
	dst[dst_lay->off_bVbiosValid] = src[src_lay->off_bVbiosValid];
	memcpy(dst + dst_lay->off_vbiosSubVendor, src + src_lay->off_vbiosSubVendor, 4);
	memcpy(dst + dst_lay->off_vbiosSubDevice, src + src_lay->off_vbiosSubDevice, 4);
	memcpy(dst + dst_lay->off_hInternalClient, src + src_lay->off_hInternalClient, 4);
	memcpy(dst + dst_lay->off_hInternalDevice, src + src_lay->off_hInternalDevice, 4);
	memcpy(dst + dst_lay->off_hInternalSubdevice, src + src_lay->off_hInternalSubdevice, 4);
	memcpy(dst + dst_lay->off_fwWprLayoutOffset, src + src_lay->off_fwWprLayoutOffset, 16);
	return true;
}

/*
 * P2 static-config identity overlay: replace the emulated identity fields
 * (GPU name, short name, VBIOS valid/subvendor/subdevice) with the live
 * decode from the backend snapshot.
 */
#define GSPRM_STATIC_LIVE_WAIT_MS	2000

static void gsp_rm_apply_static_overlay_layout(struct gsp_emu_context *ctx,
					       u8 *buf,
					       const struct gsp_sci_layout *l)
{
	struct gsp_rm_emu *rm = ctx->rm_emu;
	struct gsp_phys_backend_static_config *snap;
	u16 val16;
	int ret;

	if (!gsp_phys_static_live_enabled())
		return;

	snap = kmalloc(sizeof(*snap), GFP_KERNEL);
	if (!snap)
		return;

	ret = gsp_phys_backend_static_wait(snap, GSPRM_STATIC_LIVE_WAIT_MS);
	if (ret) {
		rm->static_fallback++;
		if (ret == -ENODATA)
			rm->static_timeout++;
		kfree(snap);
		return;
	}

	if (snap->gpu_name[0])
		strscpy((char *)(buf + l->off_gpuNameString), snap->gpu_name, 64);
	if (snap->gpu_short_name[0])
		strscpy((char *)(buf + l->off_gpuShortNameString),
			snap->gpu_short_name, 64);

	if (snap->b_vbios_valid) {
		buf[l->off_bVbiosValid] = 1;
		val16 = (u16)snap->vbios_sub_vendor;
		memcpy(buf + l->off_vbiosSubVendor, &val16, sizeof(val16));
		val16 = (u16)snap->vbios_sub_device;
		memcpy(buf + l->off_vbiosSubDevice, &val16, sizeof(val16));
	}

	rm->static_live++;
	nv_vgpu_info(ctx->vgpu,
		     "vgsp-rm: static-info overlay applied (gen=%u abi=%s): name='%s' short='%s' vbiosValid=%u subVendor=0x%04x subDevice=0x%04x",
		     snap->generation, l->label, snap->gpu_name,
		     snap->gpu_short_name, snap->b_vbios_valid,
		     (u16)snap->vbios_sub_vendor, (u16)snap->vbios_sub_device);
	kfree(snap);
}

static void gsp_rm_patch_slice_static_info_layout(struct nv_vgpu_device *vgpu,
						  u8 *buf,
						  const struct gsp_sci_layout *l,
						  u64 fb_size)
{
	u64 val64;
	u32 val32;

	if (!l || fb_size < 0x02000000ULL)
		return;

	/* Expose only the guest VM's isolated VRAM slice [base .. fb_size - 1]. */
	memset(buf + l->off_fbRegionInfoParams, 0, l->fb_region_params_size);
	val32 = 1;
	memcpy(buf + l->off_fbRegionInfoParams, &val32, 4);
	{
		struct tu104_fb_region *region =
			(void *)(buf + l->off_fbRegionInfoParams + 8);
		/*
		 * Keep VIDMEM offset 0x0 free on Linux guests when
		 * VGSP_CAP_FB_ORIGIN_2M is set (matching the R620+ NVKV path):
		 * R580+ Vulkan/OpenGL guests allocate their root PD3 at the
		 * start of FB, and address 0 is treated as "unknown PDB".
		 */
		val64 = (vgpu && !vgpu->is_wddm_guest &&
			 !vgsp_is_host_client(vgpu) && fb_size > SZ_2M &&
			 vgsp_has_cap(vgpu, VGSP_CAP_FB_ORIGIN_2M)) ? SZ_2M : 0;
		memcpy(&region->base, &val64, 8);
		val64 = fb_size - 1ULL;
		memcpy(&region->limit, &val64, 8);
		val64 = 0;
		memcpy(&region->reserved, &val64, 8);
		val32 = 0;
		memcpy(&region->performance, &val32, 4);
		region->supportCompressed = 0;
		region->supportISO = 1;
		region->bProtected = 0;
	}
	val32 = 0;
	memcpy(buf + l->off_sriovMaxGfid, &val32, 4);
	val64 = fb_size;
	memcpy(buf + l->off_fb_length, &val64, 8);
	val64 = fb_size - 0x00200000ULL;
	memcpy(buf + l->off_bar1PdeBase, &val64, 8);
	val64 = fb_size - 0x001ff000ULL;
	memcpy(buf + l->off_bar2PdeBase, &val64, 8);
	val64 = fb_size - 0x01000000ULL;
	memcpy(buf + l->off_fwWprLayoutOffset, &val64, 8);
	val64 = fb_size - 0x00100000ULL;
	memcpy(buf + l->off_fwWprLayoutOffset + 8, &val64, 8);
}

static void gsp_rm_fill_gid_uuid(struct nv_vgpu_device *vgpu, u8 uuid[16])
{
	static const u8 fallback_uuid[16] = {
		0x4f, 0x50, 0x45, 0x4e, 0x49, 0x4f, 0x56, 0x31,
		0x10, 0xde, 0x1e, 0xd3, 0x00, 0x00, 0x00, 0x01,
	};

	if (vgpu && vgpu->mdev)
		memcpy(uuid, &vgpu->mdev->uuid, 16);
	else
		memcpy(uuid, fallback_uuid, 16);
}

static void gsp_rm_stamp_gid_uuid(struct nv_vgpu_device *vgpu, u8 *buf,
				  const struct gsp_sci_layout *l)
{
	u8 uuid[16];
	u8 *gp;
	u32 fl = 0x80000000u, len = 16u;

	if (!buf || !l)
		return;
	gp = buf + l->off_gidInfo;
	gsp_rm_fill_gid_uuid(vgpu, uuid);
	memset(gp, 0, 268u);
	memcpy(gp + 4, &fl, 4);
	memcpy(gp + 8, &len, 4);
	memcpy(gp + 12, uuid, 16);
}

static void gsp_rm_handle_get_static_info(struct gsp_emu_context *ctx,
					   const u8 *elem, u32 sequence)
{
	struct gsp_rm_emu *rm = ctx->rm_emu;
	const struct gsprm_rpc_header *hdr =
		(const struct gsprm_rpc_header *)(elem + gsp_rm_elem_hdr_size(rm));
	u32 req_sci_sz = (hdr->length > sizeof(*hdr)) ?
			 (hdr->length - sizeof(*hdr)) : 0u;
	const struct gsp_sci_layout *dst_lay;
	u8 *reply;

	if (req_sci_sz >= 1500 && req_sci_sz <= 4096)
		rm->guest_sci_size = req_sci_sz;
	dst_lay = gsp_sci_layout_for_size(req_sci_sz);
	if (!dst_lay)
		dst_lay = gsp_sci_layout_for_size((ctx->vgpu && ctx->vgpu->is_gb10b) ?
						  1792u : TU104_GSCI_SIZE);
	/*
	 * OpenRM 580+ (1792/1808/1592/1600) all use 40-byte control headers and
	 * increment waitSequence on CONTINUATION_RECORD frames.  Late 570
	 * builds (e.g. 570.211.01) backported RPC sequence tracking while
	 * keeping the 1656-byte static-info ABI: they send monotonic sequences
	 * (GET_GSP_STATIC_INFO arrives with seq >= 1) and expect waitSequence++
	 * on every CONTINUATION_RECORD reply.
	 */
	if (dst_lay->total_size != TU104_GSCI_SIZE) {
		rm->cont_seq_inc = true;
		if (!rm->guest_ctrl_hdr_size)
			rm->guest_ctrl_hdr_size = 40u;
	} else if (sequence != 0) {
		rm->cont_seq_inc = true;
	}

	if (ctx->vgpu && ctx->vgpu->is_gb10b) {
		struct gsp_phys_backend_static_config *snap =
			kzalloc(sizeof(*snap), GFP_KERNEL);
		int sret = snap ? gsp_phys_backend_static_wait(snap, 5000) : -ENOMEM;

		if (!sret && snap && snap->raw_sci_len >= 1592) {
			u32 out_sz = dst_lay->total_size;

			reply = kzalloc(out_sz, GFP_KERNEL);
			if (reply &&
			    gsp_rm_translate_static_info(snap->raw_sci,
							 snap->raw_sci_len,
							 reply, dst_lay)) {
				nv_vgpu_info(ctx->vgpu,
					     "vgsp-gb10b-rm: GET_GSP_STATIC_INFO seq=%u -> live %u->%u B (abi=%s name='%s' int=0x%x/0x%x/0x%x)",
					     sequence, snap->raw_sci_len, out_sz,
					     dst_lay->label, snap->gpu_name,
					     snap->h_internal_client,
					     snap->h_internal_device,
					     snap->h_internal_subdevice);
				if (gsp_rm_send(ctx, GSPRM_RPC_FUNC_GET_GSP_STATIC_INFO,
						sequence, 0, reply, out_sz))
					nv_vgpu_err(ctx->vgpu, "vgsp-gb10b-rm: GET_GSP_STATIC_INFO reply send failed");
				else
					rm->rpcs_replied++;
				kfree(reply);
				kfree(snap);
				return;
			}
			kfree(reply);
		}
		nv_vgpu_warn(ctx->vgpu,
			     "vgsp-gb10b-rm: live static-info unavailable (ret=%d len=%u); returning zeroed %uB fallback",
			     sret, snap ? snap->raw_sci_len : 0u,
			     dst_lay->total_size);
		kfree(snap);
		reply = kzalloc(dst_lay->total_size, GFP_KERNEL);
		if (!reply)
			return;
		if (!gsp_rm_send(ctx, GSPRM_RPC_FUNC_GET_GSP_STATIC_INFO,
				 sequence, 0, reply, dst_lay->total_size))
			rm->rpcs_replied++;
		kfree(reply);
		return;
	}

	if (ctx->vgpu &&
	    (vgsp_arch_is_ga10x_or_ada(ctx->vgpu->arch) ||
	     ctx->vgpu->arch == VGSP_ARCH_GB202)) {
		struct gsp_phys_backend_static_config *snap =
			kzalloc(sizeof(*snap), GFP_KERNEL);
		int sret = snap ? gsp_phys_backend_static_wait(snap, 5000) : -ENOMEM;

		if (!sret && snap && snap->raw_sci_len >= 1592) {
			u64 fb_sz = nv_vgpu_fb_emul_size(ctx->vgpu);

			reply = kzalloc(dst_lay->total_size, GFP_KERNEL);
			if (reply &&
			    gsp_rm_translate_static_info(snap->raw_sci,
							 snap->raw_sci_len,
							 reply, dst_lay)) {
				gsp_rm_patch_slice_static_info_layout(ctx->vgpu,
								      reply,
								      dst_lay,
								      fb_sz);
				nv_vgpu_info(ctx->vgpu,
					     "vgsp-rm: %s GET_GSP_STATIC_INFO seq=%u -> live %u->%u B (abi=%s fb=%lluMB name='%s')",
					     vgsp_arch_name(ctx->vgpu->arch),
					     sequence, snap->raw_sci_len,
					     dst_lay->total_size, dst_lay->label,
					     (unsigned long long)(fb_sz >> 20),
					     snap->gpu_name);
				if (gsp_rm_send(ctx, GSPRM_RPC_FUNC_GET_GSP_STATIC_INFO,
						sequence, 0, reply,
						dst_lay->total_size))
					nv_vgpu_err(ctx->vgpu, "vgsp-rm: GET_GSP_STATIC_INFO reply send failed");
				else
					rm->rpcs_replied++;
				kfree(reply);
				kfree(snap);
				return;
			}
			kfree(reply);
		}
		kfree(snap);
	}

	reply = kzalloc(dst_lay->total_size, GFP_KERNEL);
	if (!reply)
		return;

	gsp_rm_build_static_info_layout(reply, dst_lay,
					nv_vgpu_fb_emul_size(ctx->vgpu));
	gsp_rm_apply_static_overlay_layout(ctx, reply, dst_lay);
	gsp_rm_stamp_gid_uuid(ctx->vgpu, reply, dst_lay);

	nv_vgpu_info(ctx->vgpu, "vgsp-rm: GET_GSP_STATIC_INFO seq=%u -> %u bytes (abi=%s req=%u fb=%lluMB)",
		     sequence, dst_lay->total_size, dst_lay->label, req_sci_sz,
		     (unsigned long long)(nv_vgpu_fb_emul_size(ctx->vgpu) >> 20));

	if (gsp_rm_send(ctx, GSPRM_RPC_FUNC_GET_GSP_STATIC_INFO, sequence, 0,
			reply, dst_lay->total_size))
		nv_vgpu_err(ctx->vgpu, "vgsp-rm: GET_GSP_STATIC_INFO reply send failed");
	else
		rm->rpcs_replied++;

	kfree(reply);
}

/*
 * ============================================================
 * GSP_RM_CONTROL (function 76) - sub-command dispatch
 *
 * rpc_gsp_rm_control_v03_00: hClient(4) + hObject(4) + cmd(4) + status(4)
 *                            + paramsSize(4) + flags(4) + params[]
 * ============================================================
 */

struct gsp_rm_control_req {
	u32 hClient;
	u32 hObject;
	u32 cmd;
	u32 status;
	u32 paramsSize;
	u32 flags;
	/* params[] follows */
};

#define ctrl_hdr_LEGACY	24u
static void gsp_rm_handle_fifo_device_table(struct gsp_emu_context *ctx,
					     u32 sequence,
					     struct gsp_rm_control_req *req,
					     const u8 *req_params,
					     u32 *out_status,
					     u8 *out_params, u32 *out_params_size)
{
	struct tu104_fifo_get_device_info_params *fifo_params;
	u32 base, count, i, copy_count;

	bool wide_r620 = (req->paramsSize >= 3468u);
	u32 ent_stride = wide_r620 ? 108u : (u32)sizeof(struct tu104_fifo_device_entry);

	fifo_params = (struct tu104_fifo_get_device_info_params *)out_params;
	base = 0;
	if (req->paramsSize >= 4 &&
	    req->paramsSize + 40u <= GSPRM_MAX_SINGLE_ELEM_DATA)
		memcpy(&base, req_params, 4);
	if (base >= TU104_FIFO_TABLE_MAX_DEVICES)
		base = 0;

	/* How many entries to return in this page */
	count = TU104_ENGINE_TABLE_SIZE - base;
	if (count > TU104_FIFO_TABLE_MAX_ENTRIES)
		count = TU104_FIFO_TABLE_MAX_ENTRIES;

	copy_count = count;
	if (base >= TU104_ENGINE_TABLE_SIZE)
		copy_count = 0;

	fifo_params->baseIndex = base;
	fifo_params->numEntries = copy_count;
	fifo_params->bMore = (base + copy_count) < TU104_ENGINE_TABLE_SIZE;

	for (i = 0; i < copy_count; i++) {
		struct tu104_fifo_device_entry ent = tu104_engine_table[base + i];
		u8 *dst = out_params + 12u + i * ent_stride;

		/*
		 * Windows WDDM expects CE2 on GR0 runlist 0 (GRCE); Linux UVM
		 * requires CE2 on its own async runlist 2 so TSG keys
		 * (runlist_id << 32 | tsg_id) never collide with GR0.
		 */
		if (ctx->vgpu && ctx->vgpu->is_wddm_guest &&
		    base + i == 3 &&
		    ent.engineData[EI_RM_ENGINE_TYPE] == TU104_RM_ENGINE_CE2) {
			ent.engineData[EI_RUNLIST] = 0;
			ent.pbdmaIds[0] = 0;
			ent.pbdmaFaultIds[0] = TU104_PBDMA_FAULT_ID_BASE + 0;
		}
		if (wide_r620) {
			/*
			 * R620+ ENGINE_DATA_TYPES = 18: engineData[18]@0, pbdmaIds@72,
			 * pbdmaFaultIds@80, numPbdmas@88, engineName@92 (108 B).
			 */
			memset(dst, 0, 108u);
			memcpy(dst + 0,  ent.engineData, 64u);
			memcpy(dst + 72, ent.pbdmaIds, 8u);
			memcpy(dst + 80, ent.pbdmaFaultIds, 8u);
			memcpy(dst + 88, &ent.numPbdmas, 4u);
			memcpy(dst + 92, ent.engineName, 16u);
		} else {
			memcpy(dst, &ent, sizeof(ent));
		}
	}

	*out_params_size = wide_r620 ? req->paramsSize :
			   (12u + copy_count * ent_stride);
	*out_status = 0; /* NV_OK */

	nv_vgpu_info(ctx->vgpu, "vgsp-rm: FIFO_GET_DEVICE_INFO_TABLE base=%u count=%u more=%u stride=%u",
		     base, copy_count, fifo_params->bMore, ent_stride);
}

static void gsp_rm_handle_intr_kernel_table(struct gsp_emu_context *ctx,
					     u32 sequence,
					     u32 req_params_size,
					     u32 *out_status,
					     u8 *out_params, u32 *out_params_size)
{
	struct tu104_intr_get_kernel_table_params *intr_params;
	u32 copy_size;

	intr_params = (struct tu104_intr_get_kernel_table_params *)out_params;

	intr_params->tableLen = TU104_INTR_KERNEL_TABLE_SIZE;
	copy_size = TU104_INTR_KERNEL_TABLE_SIZE *
		    sizeof(struct tu104_intr_table_entry);
	memcpy(intr_params->table, tu104_intr_kernel_table, copy_size);

	/* Record Turing non-stall engine notification vectors (subtree 0) */
	if (ctx->vgpu) {
		ctx->vgpu->nonstall_vec_gr0 = 0;
		ctx->vgpu->nonstall_vec_ce[0] = 1;
		ctx->vgpu->nonstall_vec_ce[1] = 2;
		ctx->vgpu->nonstall_vec_ce[2] = 3;
		ctx->vgpu->nonstall_vec_ce[3] = 4;
		ctx->vgpu->nonstall_vec_ce[4] = 5;
		ctx->vgpu->nonstall_vec_ce_any = 1;
	}

	/*
	 * Subtree map layout changed in OpenRM 580+ and 620+:
	 *   - 570..575 (paramsSize == 2068): 7 x {u8 start, u8 end} at +2052 (INVALID=0xff)
	 *   - 580..610 (paramsSize == 2112): 7 x u64 subtreeMask (8-byte aligned at +2056)
	 *   - 620+     (paramsSize >= 2128): 8 x u64 subtreeMask at +2056 + disabledGinMessage@2120
	 */
	if (req_params_size >= 2112u) {
		u64 masks[8] = { 0 };
		u32 nmasks = (req_params_size >= 2128u) ? 8u : 7u;

		masks[TU104_INTR_CATEGORY_ESCHED_DRIVEN_ENGINE] = 1ULL << 3;
		masks[TU104_INTR_CATEGORY_ESCHED_DRIVEN_ENGINE_NOTIFICATION] = 1ULL << 0;
		masks[TU104_INTR_CATEGORY_UVM_OWNED] = 1ULL << 1;
		masks[TU104_INTR_CATEGORY_UVM_SHARED] = 1ULL << 2;
		memcpy(out_params + 2056, masks, nmasks * sizeof(u64));
		if (req_params_size >= 2128u) {
			u32 dis_gin = 511u;

			memcpy(out_params + 2120, &dis_gin, 4);
		}
		*out_params_size = req_params_size;
	} else {
		u32 c;

		for (c = 0; c < TU104_INTR_CATEGORY_ENUM_COUNT; c++) {
			intr_params->subtreeMap[c].subtreeStart = TU104_INTR_INVALID_SUBTREE;
			intr_params->subtreeMap[c].subtreeEnd   = TU104_INTR_INVALID_SUBTREE;
		}
		intr_params->subtreeMap[TU104_INTR_CATEGORY_ESCHED_DRIVEN_ENGINE].subtreeStart = 3;
		intr_params->subtreeMap[TU104_INTR_CATEGORY_ESCHED_DRIVEN_ENGINE].subtreeEnd   = 3;
		intr_params->subtreeMap[TU104_INTR_CATEGORY_ESCHED_DRIVEN_ENGINE_NOTIFICATION].subtreeStart = 0;
		intr_params->subtreeMap[TU104_INTR_CATEGORY_ESCHED_DRIVEN_ENGINE_NOTIFICATION].subtreeEnd   = 0;
		intr_params->subtreeMap[TU104_INTR_CATEGORY_UVM_OWNED].subtreeStart = 1;
		intr_params->subtreeMap[TU104_INTR_CATEGORY_UVM_OWNED].subtreeEnd   = 1;
		intr_params->subtreeMap[TU104_INTR_CATEGORY_UVM_SHARED].subtreeStart = 2;
		intr_params->subtreeMap[TU104_INTR_CATEGORY_UVM_SHARED].subtreeEnd   = 2;

		*out_params_size = offsetof(struct tu104_intr_get_kernel_table_params,
					     subtreeMap) +
				   sizeof(intr_params->subtreeMap);
	}
	*out_status = 0;

	nv_vgpu_info(ctx->vgpu, "vgsp-rm: INTR_GET_KERNEL_TABLE tableLen=%u params=%u (%s)",
		     TU104_INTR_KERNEL_TABLE_SIZE, *out_params_size,
		     (req_params_size >= 2112u) ? "u64-mask" : "u8-range");
}

static void gsp_rm_handle_constructed_falcon_info(struct gsp_emu_context *ctx,
						   u32 sequence,
						   u32 *out_status,
						   u8 *out_params,
						   u32 *out_params_size)
{
	struct tu104_get_constructed_falcon_info_params *falcon_params;

	falcon_params = (struct tu104_get_constructed_falcon_info_params *)out_params;

	falcon_params->numConstructedFalcons = TU104_FALCON_TABLE_SIZE;
	memcpy(falcon_params->constructedFalconsTable, tu104_falcon_table,
	       TU104_FALCON_TABLE_SIZE *
	       sizeof(struct tu104_constructed_falcon_info));

	*out_params_size = offsetof(struct tu104_get_constructed_falcon_info_params,
				     constructedFalconsTable) +
			   TU104_FALCON_TABLE_SIZE *
			   sizeof(struct tu104_constructed_falcon_info);
	*out_status = 0;

	nv_vgpu_info(ctx->vgpu, "vgsp-rm: GET_CONSTRUCTED_FALCON_INFO numFalcons=%u",
		     TU104_FALCON_TABLE_SIZE);
}

static void gsp_rm_handle_internal_device_table(struct gsp_emu_context *ctx,
						 u32 sequence,
						 u32 *out_status,
						 u8 *out_params,
						 u32 *out_params_size)
{
	struct tu104_internal_get_device_info_params *dev_params;
	u32 copy_size;

	dev_params = (struct tu104_internal_get_device_info_params *)out_params;

	dev_params->numEntries = TU104_INTERNAL_DEVICE_TABLE_SIZE;
	copy_size = TU104_INTERNAL_DEVICE_TABLE_SIZE *
		    sizeof(struct tu104_internal_device_info);
	memcpy(dev_params->deviceInfoTable, tu104_internal_device_table,
	       copy_size);

	*out_params_size = offsetof(struct tu104_internal_get_device_info_params,
				     deviceInfoTable) + copy_size;
	*out_status = 0;

	nv_vgpu_info(ctx->vgpu, "vgsp-rm: INTERNAL_GET_DEVICE_INFO_TABLE numEntries=%u",
		     TU104_INTERNAL_DEVICE_TABLE_SIZE);
}

/*
 * INTERNAL_GPU_GET_USER_REGISTER_ACCESS_MAP (0x20800a41)
 *
 * Returns a compressed register access map telling the guest which BAR0
 * registers are userspace-accessible. For our emulated GPU, return an
 * empty map (no compressed data, no profiling ranges).
 */
static void gsp_rm_handle_user_register_access_map(struct gsp_emu_context *ctx,
						    u32 sequence,
						    u32 *out_status,
						    u8 *out_params,
						    u32 *out_params_size)
{
	/*
	 * NV2080_CTRL_INTERNAL_GPU_GET_USER_REGISTER_ACCESS_MAP_PARAMS:
	 *   userRegisterAccessMapSize(4) + compressedSize(4) +
	 *   compressedData[4096] + profilingRangesSize(4) + profilingRanges[4096]
	 * Total: 8204 bytes
	 */
	u32 val32 = 0;

	memset(out_params, 0, 8204);
	memcpy(out_params + 0, &val32, 4);		/* userRegisterAccessMapSize */
	memcpy(out_params + 4, &val32, 4);		/* compressedSize */
	/* compressedData[4096] = zeros */
	memcpy(out_params + 4104, &val32, 4);		/* profilingRangesSize */
	/* profilingRanges[4096] = zeros */

	*out_params_size = 8204;
	*out_status = 0;

	nv_vgpu_info(ctx->vgpu, "vgsp-rm: USER_REGISTER_ACCESS_MAP -> empty map");
}

/*
 * INTERNAL_FIFO_GET_NUM_CHANNELS (0x20800a61)
 *
 * The guest asks GSP-RM how many channels each runlist supports
 * (kfifoRunlistQueryNumChannels). Returning 0 trips the driver's
 * NV_ASSERT(numChannels > 0) and kdisp can't allocate its
 * clientChannelTable. Report the consumer-Turing standard 64.
 */
static void gsp_rm_handle_fifo_get_num_channels(struct gsp_emu_context *ctx,
						u32 sequence,
						u32 *out_status,
						u8 *out_params,
						u32 *out_params_size)
{
	u32 val32;

	/* params: runlistId(4, in) + numChannels(4, out) */
	val32 = TU104_FIFO_NUM_CHANNELS_PER_RUNLIST;
	memcpy(out_params + 4, &val32, 4);

	*out_params_size = 8;
	*out_status = 0;

	nv_vgpu_info(ctx->vgpu, "vgsp-rm: FIFO_GET_NUM_CHANNELS -> %u", val32);
}

/*
 * BUS_GET_PCI_BAR_INFO (0x20801803)
 *
 * The guest caches pciBarSizes[] from this call (kern_bus.c). Reporting
 * zeros leaves BAR1/BAR2 aperture lengths at 0. Report our emulated BAR
 * layout; index 2 is the instance-memory window convention
 * (BAR0+0x700000, 1MB - gpuPhysInstAddr fallback when PCI BAR2 is absent).
 */
static void gsp_rm_handle_bus_get_pci_bar_info(struct gsp_emu_context *ctx,
					       u32 sequence,
					       u32 *out_status,
					       u8 *out_params,
					       u32 *out_params_size)
{
	struct nv_vgpu_device *vgpu = ctx->vgpu;
	u32 count = 4;
	u32 i;
	u64 sizes[4];
	u64 offsets[4];

	sizes[0] = vgpu->bars[0].size;   offsets[0] = vgpu->bars[0].gpa;
	sizes[1] = vgpu->bars[1].size;   offsets[1] = vgpu->bars[1].gpa;
	sizes[2] = 0x100000;             offsets[2] = vgpu->bars[0].gpa + 0x700000;
	sizes[3] = vgpu->bars[3].size;   offsets[3] = vgpu->bars[3].gpa;

	memset(out_params, 0, 8 + 8 * 24);
	memcpy(out_params + 0, &count, 4);

	for (i = 0; i < count; i++) {
		u8 *e = out_params + 8 + i * 24;
		u32 flags = 0;
		u32 barSizeMB = (u32)(sizes[i] >> 20);

		memcpy(e + 0, &flags, 4);
		memcpy(e + 4, &barSizeMB, 4);
		memcpy(e + 8, &sizes[i], 8);
		memcpy(e + 16, &offsets[i], 8);
	}

	*out_params_size = 8 + 8 * 24;
	*out_status = 0;

	nv_vgpu_info(ctx->vgpu, "vgsp-rm: BUS_GET_PCI_BAR_INFO -> %u BARs (BAR1=%uMB)",
		     count, (u32)(sizes[1] >> 20));
}

/*
 * INTERNAL_DISPLAY_GET_STATIC_INFO (0x20800a01)
 *
 * kdispStateInitLocked caches numHeads/numDispChannels from this call and
 * allocates clientChannelTable[numDispChannels] - a zero reply makes the
 * allocation fail and kills RmInitNvDevice. The driver's wire struct is
 * 36 bytes (observed paramsSize): feHwSysCap(0) windowPresentMask(4)
 * bFbRemapperEnabled(8) numHeads(12) i2cPort(16) internalDispActiveMask(20)
 * embeddedDisplayPortMask(24) muxSupported(28) numDispChannels(32).
 *
 * r651: this reply is also the gate for the WINDOW-channel alloc path.
 * Live gdb on the guest nvidia.ko pinned the display path 0x56 to
 * kdispGetChannelNum_v03_00: for dispChnClass_Win it requires
 * pStaticInfo->windowPresentMask & NVBIT32(instance) and returns
 * NV_ERR_NOT_SUPPORTED (0x56) when the bit is clear; the Curs class reads
 * HEAD_EXISTS bits from feHwSysCap the same way (0x49+instance channel num).
 * The previous reply left both masks zero, so nvRmApiAlloc(0xc57e) died in
 * the guest's local resource construct (clientAllocResource ->
 * resservResourceFactory -> dispchnConstruct -> kdispGetChannelNum) before
 * any GSP-RM RPC was issued. Report the same one-head / 8-window model the
 * NV0073 shim and the caps notifier expose (feHwSysCap head-0 exists,
 * windowPresentMask bits 0..7, numDispChannels covering the cursor channel
 * numbers 73..80, i.e. 81 entries).
 */
static void gsp_rm_handle_display_get_static_info(struct gsp_emu_context *ctx,
						  u32 sequence,
						  u32 req_params_size,
						  u32 *out_status,
						  u8 *out_params,
						  u32 *out_params_size)
{
	u32 val32;
	bool v610 = (req_params_size == 32u);
	u32 out_sz = v610 ? 32u : 36u;

	memset(out_params, 0, out_sz);

	/* feHwSysCap (+0): head 0 exists */
	val32 = 0x1;
	memcpy(out_params + 0, &val32, 4);

	/* windowPresentMask (+4): eight usable windows */
	val32 = 0xff;
	memcpy(out_params + 4, &val32, 4);

	/*
	 * OpenRM 610 removed bFbRemapperEnabled (+8), shifting numHeads (+8)
	 * and numDispChannels (+28) down by 4 bytes vs 570..595 (+12/+32).
	 */
	val32 = 1;	/* numHeads */
	memcpy(out_params + (v610 ? 8 : 12), &val32, 4);

	val32 = 81;	/* numDispChannels */
	memcpy(out_params + (v610 ? 28 : 32), &val32, 4);

	*out_params_size = out_sz;
	*out_status = 0;

	nv_vgpu_info(ctx->vgpu,
		     "vgsp-rm: DISPLAY_GET_STATIC_INFO -> sz=%u heads=1 dispChannels=81 winMask=0xff feHwSysCap=0x1",
		     out_sz);
}

/*
 * INTERNAL_DISPLAY_GET_ACTIVE_DISPLAY_DEVICES (0x20800a5d)
 *
 * dispswConstruct_IMPL (disp_sw.c) asks for {displayMask, numHeads} and
 * rejects every logicalHeadId >= numHeads with "invalid logical head
 * number: N" + NV_ERR_INSUFFICIENT_RESOURCES; the generic all-zero reply
 * made numHeads = 0, so nvkms' DISPLAY_SW objects could not be constructed
 * on any head (observed r653: heads 0..3 all rejected -> vkCreateDevice -3).
 * Report the same one-head model as DISPLAY_GET_STATIC_INFO: display id 0
 * active, one head.
 *
 * Params ABI (NV2080_CTRL_INTERNAL_DISPLAY_GET_ACTIVE_DISPLAY_DEVICES_PARAMS,
 * 8 bytes): displayMask(0) numHeads(4).
 */
static void gsp_rm_handle_display_active_devices(struct gsp_emu_context *ctx,
						 u32 *out_status, u8 *out_params,
						 u32 *out_params_size)
{
	u32 displayMask = 0x1;	/* display id 0 */
	u32 numHeads = 1;

	memcpy(out_params + 0, &displayMask, 4);
	memcpy(out_params + 4, &numHeads, 4);

	*out_params_size = 8;
	*out_status = 0;

	nv_vgpu_info(ctx->vgpu,
		     "vgsp-rm: DISPLAY_GET_ACTIVE_DISPLAY_DEVICES -> displayMask=0x1 numHeads=1");
}

/*
 * NVC370_CTRL_CMD_GET_CHANNEL_INFO (0xc3700104)
 *
 * nvRMSyncEvoChannel() (nvkms-rm.c) polls this control through the display
 * object after every EVO channel kickoff and waits up to 2 s for the channel
 * to report NVC370_CTRL_GET_CHANNEL_INFO_STATE_IDLE, otherwise it logs
 * "Idling display engine timed out: <class>:<instance>:<sd>:<token>" and
 * fails the whole modeset init (observed on the r652 window path: 0xc57d and
 * 0xc57e instances 0/1). The emulated display engine has no pushbuffer
 * consumer, so the state would never leave BUSY; report IDLE immediately.
 *
 * Params ABI (NVC370_CTRL_CMD_GET_CHANNEL_INFO_PARAMS, 20 bytes):
 *   subdeviceIndex(0) channelClass(4) channelInstance(8)
 *   IsChannelInDebugMode(12) channelState(16 = NVBIT(0) IDLE).
 * Echo the request so class/instance round-trip and set the state word.
 */
static void gsp_rm_handle_display_channel_info(struct gsp_emu_context *ctx,
					       const u8 *in_params, u32 in_size,
					       u32 *out_status, u8 *out_params,
					       u32 *out_params_size)
{
	u32 idle = 1;	/* NVC370_CTRL_GET_CHANNEL_INFO_STATE_IDLE */
	u32 class_id = 0, instance = 0;
	u32 size = in_size;

	if (size > 64)
		size = 64;	/* defensive cap; the real params are 20 bytes */
	if (size >= 20) {
		memcpy(out_params, in_params, size);
		memcpy(&class_id, in_params + 4, 4);
		memcpy(&instance, in_params + 8, 4);
		memcpy(out_params + 16, &idle, 4);
	} else {
		memset(out_params, 0, 20);
		memcpy(out_params + 16, &idle, 4);
		size = 20;
	}

	*out_params_size = size;
	*out_status = 0;

	nv_vgpu_info(ctx->vgpu,
		     "vgsp-rm: GET_CHANNEL_INFO class=0x%x instance=%u -> IDLE",
		     class_id, instance);
}

/*
 * NV0080_CTRL_CMD_FIFO_GET_ENGINE_CONTEXT_PROPERTIES (0x801707)
 *
 * The Vulkan/GL client queries the device for the size and alignment of an
 * engine's context save region while building its GR channel context
 * (observed: engineId 0x8 = GRAPHICS_ZCULL, one query at the end of every
 * vkCreateDevice attempt).  The generic all-zero reply handed back size = 0;
 * the client's context-buffer allocation then failed (memdesc of size 0)
 * and device creation aborted with VK_ERROR_INITIALIZATION_FAILED
 * (observed r661: four create attempts, each ending at this control, then
 * teardown and VKFAIL -3).
 *
 * The sizes below mirror the real 570.144 GSP-RM geometry captured on this
 * TU104 (rm-call golden runs); entries marked "fill" were not covered by
 * the capture and use nonzero page-aligned placeholders - revisit them when
 * a real capture for the remaining engine ids exists.
 *
 * Params ABI (NV0080_CTRL_FIFO_GET_ENGINE_CONTEXT_PROPERTIES_PARAMS,
 * 12 bytes): engineId(0, in) alignment(4, out) size(8, out).
 */
static const struct gsp_rm_engine_ctx_geom {
	u32 engine_id;
	u32 alignment;
	u32 size;
} gsp_rm_engine_ctx_geoms[] = {
	{ 0x00, 0x1000, 0xf2d00 },	/* GRAPHICS (captured) */
	{ 0x08, 0x1000, 0x10000 },	/* GRAPHICS_ZCULL (fill) */
	{ 0x09, 0x1000, 0xd100 },	/* GRAPHICS_PM (captured) */
	{ 0x0a, 0x1000, 0x1000 },	/* COMPUTE_PREEMPT (fill) */
	{ 0x0b, 0x1000, 0x1000 },	/* GRAPHICS_PREEMPT (fill) */
	{ 0x0c, 0x1000, 0x1000 },	/* GRAPHICS_SPILL (fill) */
	{ 0x0d, 0x100, 0x20000 },	/* GRAPHICS_PAGEPOOL (fill) */
	{ 0x0e, 0x100, 0x8000 },	/* GRAPHICS_BETACB (fill) */
	{ 0x0f, 0x100, 0x80000 },	/* GRAPHICS_RTV (fill) */
	{ 0x10, 0x1000, 0x5000 },	/* GRAPHICS_PATCH (captured) */
	{ 0x11, 0x100, 0x3000 },	/* GRAPHICS_BUNDLE_CB (captured) */
	{ 0x12, 0x100, 0x20000 },	/* GRAPHICS_PAGEPOOL_GLOBAL (captured) */
	{ 0x13, 0x1000, 0x7d7400 },	/* GRAPHICS_ATTRIBUTE_CB (captured) */
	{ 0x14, 0x100, 0x80000 },	/* GRAPHICS_RTV_CB_GLOBAL (captured) */
	{ 0x15, 0x100, 0x20000 },	/* GRAPHICS_GFXP_POOL (fill) */
	{ 0x16, 0x100, 0x1000 },	/* GRAPHICS_GFXP_CTRL_BLK (fill) */
	{ 0x17, 0x1000, 0x10000 },	/* GRAPHICS_FECS_EVENT (captured) */
	{ 0x18, 0x1000, 0x80000 },	/* GRAPHICS_PRIV_ACCESS_MAP (captured) */
	{ 0x19, 0x100, 0x1000 },	/* GRAPHICS_SETUP (fill) */
};

static void gsp_rm_handle_fifo_engine_ctx_props(struct gsp_emu_context *ctx,
						const u8 *in_params, u32 in_size,
						u32 *out_status, u8 *out_params,
						u32 *out_params_size)
{
	u32 engine_id = ~0u;
	u32 alignment = 0x1000, size = 0x1000;
	u32 i;
	bool found = false;

	if (in_size >= 4)
		memcpy(&engine_id, in_params + 0, 4);

	for (i = 0; i < ARRAY_SIZE(gsp_rm_engine_ctx_geoms); i++) {
		if (gsp_rm_engine_ctx_geoms[i].engine_id == engine_id) {
			alignment = gsp_rm_engine_ctx_geoms[i].alignment;
			size = gsp_rm_engine_ctx_geoms[i].size;
			found = true;
			break;
		}
	}

	if (engine_id > 0x19) {
		/*
		 * Same rejection the real RM's VF handler uses for ids
		 * outside the engine context properties range.
		 */
		*out_status = 0x56;	/* NV_ERR_NOT_SUPPORTED */
		*out_params_size = 0;
		nv_vgpu_info(ctx->vgpu,
			     "vgsp-rm: FIFO_GET_ENGINE_CONTEXT_PROPERTIES engineId=0x%x -> NOT_SUPPORTED",
			     engine_id);
		return;
	}

	memcpy(out_params + 0, &engine_id, 4);
	memcpy(out_params + 4, &alignment, 4);
	memcpy(out_params + 8, &size, 4);
	*out_params_size = 12;
	*out_status = 0;

	nv_vgpu_info(ctx->vgpu,
		     "vgsp-rm: FIFO_GET_ENGINE_CONTEXT_PROPERTIES engineId=0x%x -> alignment=0x%x size=0x%x%s",
		     engine_id, alignment, size, found ? "" : " (default)");
}

/*
 * INTERNAL_DISPLAY_GET_IP_VERSION (0x20800a4b)
 *
 * kdispStatePreInitLocked passes an UNINITIALIZED ctrlParams and feeds the
 * reply straight into gpuInitDispIpHal - it must be a real IP version.
 * Turing display is DISP v04.00 (DispIpHal halspec idx 10).
 */
static void gsp_rm_handle_display_get_ip_version(struct gsp_emu_context *ctx,
						 u32 sequence,
						 u32 *out_status,
						 u8 *out_params,
						 u32 *out_params_size)
{
	u32 val32 = TU104_DISPLAY_IP_VERSION;

	memcpy(out_params, &val32, 4);
	*out_params_size = 4;
	*out_status = 0;

	nv_vgpu_info(ctx->vgpu, "vgsp-rm: DISPLAY_GET_IP_VERSION -> 0x%x", val32);
}

/*
 * NV0073 display-common heads + one static HDMI connector
 * (0x730102 / 0x730287 / 0x7302ad / 0x730107 / 0x73028b / 0x730250 /
 *  0x731140)
 *
 * nvidia-modeset's nvkms-rm.c ProbeHeadCountAndWindowAssignment asks the
 * display-common object for the head count (NV0073_CTRL_CMD_SYSTEM_
 * GET_NUM_HEADS = 0x730102) and a zero reply makes it log "No heads found on
 * board!" and fail -- which kills Xorg's ScreenInit and every Vulkan
 * vkCreateDevice (measured: the emulated device replies all-zero through the
 * generic path, so nvkms never opens). The kernel driver already sees 1 head
 * (DISPLAY_GET_STATIC_INFO reports numHeads=1); report the same 1 head here,
 * a single-head mask for GET_ALL_HEAD_MASK (0x730287), and a fully-flexible
 * window assignment for windows 0/1 (0xFF = FLEXIBLE; windows above the head
 * count stay 0 = not present).
 *
 * The next wall after the heads (measured r643): nvRmAllocDisplays fails on
 * NoValidDisplays() - nvkms requires at least one valid display. Report one
 * static TMDS/HDMI connector on display id 0: GET_SUPPORTED (0x730107)
 * displayMask=1|DDC=1, SPECIFIC_OR_GET_INFO (0x73028b) SOR /
 * SOR_SINGLE_TMDS_A (TMDS avoids the whole DP-AUX lib), SPECIFIC_
 * GET_CONNECTOR_DATA (0x730250) one HDMI_A entry, DFP_GET_INFO (0x731140)
 * TMDS flags.
 *
 * r1617: the connector was still reported disconnected. NVKMS
 * nvRmGetConnectedDpys() polls SYSTEM_GET_CONNECT_STATE (0x730108) and a zero
 * displayMask makes it see no displays; the driver then sets the NoScanout
 * NULL mode and the NVKMS deferred display close bumps the shared nvClip
 * modeNum past the GL client's mode-switch test (which requires bit0 clear).
 * Report display 0 connected, its type as DFP (0x730240) and a 600 MHz pclk
 * limit (0x73028a); the SOR caps seed already gives 600 MHz TMDS. The EDID
 * itself is served by gsp_rm_handle_display_get_edid() (0x730245).
 */
static void gsp_rm_handle_display_heads(struct gsp_emu_context *ctx, u32 cmd,
					u32 req_size, const u8 *req_params,
					u32 *out_status, u8 *out_params,
					u32 *out_params_size)
{
	u32 one = 1;
	u32 sz = req_size ? req_size : 72;
	u32 v;
	u32 req_w0 = 0, req_w1 = 0, req_w2 = 0;

	memset(out_params, 0, sz);
	if (req_params) {
		if (req_size >= 4)
			memcpy(&req_w0, req_params, 4);
		if (req_size >= 8)
			memcpy(&req_w1, req_params + 4, 4);
		if (req_size >= 12)
			memcpy(&req_w2, req_params + 8, 4);
	}
	switch (cmd) {
	case 0x730102:	/* SYSTEM_GET_NUM_HEADS: {subDev, flags, numHeads} */
		if (sz >= 12)
			memcpy(out_params + 8, &one, 4);
		break;
	case 0x730287:	/* SPECIFIC_GET_ALL_HEAD_MASK: {subDev, headMask} */
		if (sz >= 8)
			memcpy(out_params + 4, &one, 4);
		break;
	case 0x7302ad:	/* SPECIFIC_GET_VALID_HEAD_WINDOW_ASSIGNMENT:
			 * {subDev, windowHeadMask[32]} - windows 0 and 1
			 * flexible (0xFF), the rest absent (0).
			 */
		if (sz >= 36) {
			out_params[4] = 0xff;
			out_params[5] = 0xff;
		}
		break;
	case 0x730107:	/* SYSTEM_GET_SUPPORTED: {subDev, displayMask,
			 * displayMaskDDC} - display id 0 supported + DDC.
			 */
		if (sz >= 12) {
			memcpy(out_params + 4, &one, 4);
			memcpy(out_params + 8, &one, 4);
		}
		break;
	case 0x730108:	/* SYSTEM_GET_CONNECT_STATE: {subDev, flags,
			 * displayMask, retryTimeMs} - report the requested
			 * display 0 connected (NVKMS polls this ~126x while
			 * opening the display; zero made it set NoScanout).
			 */
		if (sz >= 16) {
			u32 mask = 0;

			if (req_params)
				memcpy(&mask, req_params + 8, 4);
			mask &= 1;
			if (!mask)
				mask = 1;
			memcpy(out_params + 8, &mask, 4);
		}
		break;
	case 0x730240:	/* SPECIFIC_GET_TYPE: {subDev, displayId,
			 * displayType} - display 0 is our static DFP.
			 */
		if (sz >= 12) {
			v = 2;	/* NV0073_CTRL_SPECIFIC_DISPLAY_TYPE_DFP */
			memcpy(out_params + 8, &v, 4);
		}
		break;
	case 0x73028a:	/* SPECIFIC_GET_PCLK_LIMIT: {subDev, displayId,
			 * pclkLimit, orPclkLimit, vbPclkLimit} in kHz. The
			 * TMDS SOR caps (600 MHz) are the real limit; a sane
			 * RM value also keeps non-TMDS validation working.
			 */
		if (sz >= 20) {
			v = 600000;
			memcpy(out_params + 8, &v, 4);
			memcpy(out_params + 12, &v, 4);
			memcpy(out_params + 16, &v, 4);
		}
		break;
	case 0x73028b:	/* SPECIFIC_OR_GET_INFO: {subDev, displayId, index,
			 * type, protocol, ditherType, ditherAlgo, location,
			 * rootPortId, dcbIndex, vbiosAddress, bIsLitByVbios,
			 * bIsDispDynamic}
			 */
		if (sz >= 52) {
			v = 2;	/* NV0073_CTRL_SPECIFIC_OR_TYPE_SOR */
			memcpy(out_params + 12, &v, 4);
			v = 1;	/* SOR_SINGLE_TMDS_A (no DP aux) */
			memcpy(out_params + 16, &v, 4);
			/*
			 * location=0 (chip), remaining out-fields stay 0:
			 * not lit by vbios, not dynamic.
			 */
		}
		break;
	case 0x730250:	/* SPECIFIC_GET_CONNECTOR_DATA: {subDev,
			 * displayId, flags, DDCPartners, count,
			 * data[4]{index,type,location}, platform}
			 */
		if (sz >= 72) {
			v = 1;	/* CONNECTOR_DATA_FLAGS_PRESENT_YES */
			memcpy(out_params + 8, &v, 4);
			v = 1;	/* count */
			memcpy(out_params + 16, &v, 4);
			/* data[0].index = 0 */
			v = 0x61;	/* CONNECTOR_DATA_TYPE_HDMI_A */
			memcpy(out_params + 24, &v, 4);
			/* data[0].location = 0 */
		}
		break;
	case 0x73010b:	/* SYSTEM_GET_HEAD_ROUTING_MAP: {subDev,
			 * displayMask, oldDisplayMask, oldHeadRoutingMap,
			 * headRoutingMap} - the generic zero reply dropped
			 * displayMask (0), so the boot display init's head-
			 * routing step saw no display. Keep display 0 routed
			 * to head 0 (headRoutingMap=0).
			 */
		if (sz >= 20) {
			u32 mask = 0;

			if (req_params)
				memcpy(&mask, req_params + 4, 4);
			mask &= 1;
			if (!mask)
				mask = 1;
			memcpy(out_params + 4, &mask, 4);
			/* headRoutingMap stays 0: display 0 -> head 0 */
		}
		break;
	case 0x731140:	/* DFP_GET_INFO: {subDev, displayId, flags,
			 * UHBRSupportedByDfp} - flags signal bits = TMDS(0)
			 */
		break;	/* zeros are the TMDS signal value */
	}
	*out_params_size = sz;
	*out_status = 0;
	nv_vgpu_info(ctx->vgpu,
		     "vgsp-rm: DISPLAY shim cmd=0x%x -> 1 head / 1 HDMI connector (size %u req=%#x/%#x/%#x)",
		     cmd, sz, req_w0, req_w1, req_w2);
}

/*
 * NV0073_CTRL_CMD_SPECIFIC_GET_EDID_V2 (0x730245)
 *
 * nvidia-modeset's ReadEdidFromResman() reads the display EDID through this
 * control, not through the I2C_TRANSACTION (0x402c0105) path. A zero or
 * invalid reply leaves the DFP with no modes, so the driver falls back to
 * the NoScanout NULL mode and the NVKMS deferred close bumps the shared
 * nvClip modeNum. Serve a 128-byte EDID 1.3 base block with a 1920x1080@60
 * detailed timing plus the 640x480/800x600/1024x768 established timings
 * (checksum valid, no extension block).
 *
 * Params (NV0073_CTRL_SPECIFIC_GET_EDID_V2_PARAMS): subDeviceInstance@0,
 * displayId@4, bufferSize@8, flags@12, edidBuffer@16[2048]. Echo the whole
 * request and patch bufferSize + edidBuffer (the request is zero-initialized
 * by the caller; the reply must stay the same serialized length).
 */
static void gsp_rm_handle_display_get_edid(struct gsp_emu_context *ctx,
					   u32 req_size,
					   const u8 *req_params,
					   u32 *out_status,
					   u8 *out_params,
					   u32 *out_params_size)
{
	static const u8 edid[128] = {
		0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00,
		0x3a, 0xc4, 0x01, 0x00, 0x01, 0x00, 0x00, 0x00,
		0x01, 0x22, 0x01, 0x03, 0x80, 0x33, 0x1d, 0x78,
		0x0a, 0xee, 0x91, 0xa3, 0x54, 0x4c, 0x99, 0x26,
		0x0f, 0x50, 0x54, 0x21, 0x08, 0x00, 0x01, 0x01,
		0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01,
		0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x02, 0x3a,
		0x80, 0x18, 0x71, 0x38, 0x2d, 0x40, 0x58, 0x2c,
		0x45, 0x00, 0xfd, 0x1e, 0x11, 0x00, 0x00, 0x1a,
		0x00, 0x00, 0x00, 0x10, 0x00, 0x00, 0x00, 0x00,
		0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
		0x00, 0x00, 0x00, 0x00, 0x00, 0xfd, 0x00, 0x32,
		0x4b, 0x1e, 0x53, 0x11, 0x00, 0x0a, 0x20, 0x20,
		0x20, 0x20, 0x20, 0x20, 0x00, 0x00, 0x00, 0x10,
		0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
		0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x41,
	};
	u32 buffer_size = sizeof(edid);
	u32 display_id = 0;

	if (!req_params || req_size < 16) {
		*out_params_size = 0;
		*out_status = 0x1; /* NV_ERR_INVALID_ARGUMENT */
		return;
	}
	memcpy(out_params, req_params, req_size);
	memcpy(out_params + 8, &buffer_size, 4);
	memcpy(out_params + 16, edid, sizeof(edid));
	memcpy(&display_id, out_params + 4, 4);
	*out_params_size = req_size;
	*out_status = 0;
	nv_vgpu_info(ctx->vgpu,
		     "vgsp-rm: GET_EDID_V2 displayId=%u -> %u-byte EDID (1920x1080@60)",
		     display_id, buffer_size);
}

/*
 * CE_GET_FAULT_METHOD_BUFFER_SIZE (0x20802a08)
 *
 * kchangrpInit allocates one fault method buffer per runqueue of this
 * size; a zero reply makes the allocation fail (NV_ERR_NO_MEMORY) and
 * kills channel-group creation. GV100 formula inherited by Turing:
 * 135 * (13*totalCes + 2) page-aligned; TU104 = 5 PCEs -> 12288.
 */
static void gsp_rm_handle_ce_get_fault_method_buffer_size(
						struct gsp_emu_context *ctx,
						u32 sequence,
						u32 *out_status,
						u8 *out_params,
						u32 *out_params_size)
{
	u32 val32 = TU104_CE_FAULT_METHOD_BUFFER_SIZE;

	memcpy(out_params, &val32, 4);
	*out_params_size = 4;
	*out_status = 0;

	nv_vgpu_info(ctx->vgpu, "vgsp-rm: CE_GET_FAULT_METHOD_BUFFER_SIZE -> %u", val32);
}

/*
 * CE_GET_PHYSICAL_CAPS (0x20802a07) and friends
 *
 * kceGetDeviceCaps (kernel_ce.c) fills the CE caps the client hands to UVM
 * from NV2080_CTRL_CMD_CE_GET_PHYSICAL_CAPS, which reaches GSP-RM. UVM's
 * channel manager rejects any CE without the SYSMEM cap for its
 * CPU_TO_GPU/GPU_TO_CPU channels ("Failed to initialize the channel manager:
 * NV_ERR_NOT_SUPPORTED" in uvm_gpu.c) -- with the previous zeroed reply every
 * CE was unusable and UVM_REGISTER_GPU failed with 0x56.
 *
 * params: { ceEngineType(4), capsTbl[2] } (NV2080_CTRL_CE_GET_CAPS_V2_PARAMS
 * layout). Turing LCEs are sysmem-capable, P2P-capable and not GRCE.
 */
static void gsp_rm_handle_ce_physical_caps(struct gsp_emu_context *ctx,
					   const u8 *req_params, u32 req_size,
					   u32 *out_status, u8 *out_params,
					   u32 *out_params_size)
{
	u32 ce_type = 0;

	if (req_size >= 4)
		memcpy(&ce_type, req_params, 4);

	memset(out_params, 0, 8);
	memcpy(out_params + 0, &ce_type, 4);

	if (ce_type >= TU104_ENGINE_TYPE_COPY0 &&
	    ce_type < TU104_ENGINE_TYPE_COPY0 + TU104_NUM_CES) {
		u32 idx = ce_type - TU104_ENGINE_TYPE_COPY0;

		out_params[4] = TU104_CE_CAPS0;
		out_params[5] = TU104_CE_CAPS1;

		/*
		 * The GR-synchronous CEs (GRCE) are the ones sharing the GR
		 * PBDMA. The client picks the last GRCE as its compute
		 * companion ("ceForCompute", rm_device.c) and every non-GRCE
		 * CE becomes an async CE. Measured on the same silicon: two
		 * GRCEs (host ASYNC_ENGINE_COUNT=3 of 5); with fewer the
		 * client's context-creation walk ends with an empty
		 * secondary-engine record and the engine RM alloc is issued
		 * with class 0.
		 */
		if (TU104_IS_GRCE(idx))
			out_params[4] |= TU104_CE_CAPS0_GRCE;
	} else {
		*out_status = 0x56;	/* NV_ERR_NOT_SUPPORTED */
		*out_params_size = req_size;
		nv_vgpu_info(ctx->vgpu, "vgsp-rm: CE_GET_PHYSICAL_CAPS type=0x%x -> NOT_SUPPORTED",
			     ce_type);
		return;
	}

	*out_params_size = req_size ? req_size : 8;
	*out_status = 0;

	nv_vgpu_info(ctx->vgpu, "vgsp-rm: CE_GET_PHYSICAL_CAPS type=0x%x -> caps=%02x %02x",
		     ce_type, out_params[4], out_params[5]);
}

/*
 * CE_GET_ALL_PHYSICAL_CAPS (0x20802a0b) / CE_GET_ALL_CAPS (0x20802a0a)
 *
 * params: NvU8 capsTbl[64][2] + NvU64 present (136 bytes). Report the five
 * Turing CEs as present with the same caps as the per-CE query.
 */
static void gsp_rm_handle_ce_all_caps(struct gsp_emu_context *ctx,
				      u32 *out_status, u8 *out_params,
				      u32 *out_params_size)
{
	u64 present = 0;
	u32 i;

	memset(out_params, 0, 136);
	for (i = 0; i < TU104_NUM_CES; i++) {
		out_params[i * 2 + 0] = TU104_CE_CAPS0;
		out_params[i * 2 + 1] = TU104_CE_CAPS1;
		if (TU104_IS_GRCE(i))
			out_params[i * 2 + 0] |= TU104_CE_CAPS0_GRCE;
		present |= 1ULL << i;
	}
	memcpy(out_params + 128, &present, 8);

	*out_params_size = 136;
	*out_status = 0;

	nv_vgpu_info(ctx->vgpu, "vgsp-rm: CE_GET_ALL(_PHYSICAL)_CAPS -> %u CEs present=0x%llx",
		     TU104_NUM_CES, present);
}

/*
 * CE_GET_CE_PCE_MASK (0x20802a02)
 *
 * params: { ceEngineType(4), pceMask(4) }. Each Turing LCE has its own PCE,
 * so every CE maps to exactly one PCE bit. UVM's queryCopyEngines stores this
 * in UvmGpuCopyEngineCaps.cePceMask.
 */
static void gsp_rm_handle_ce_pce_mask(struct gsp_emu_context *ctx,
				      const u8 *req_params, u32 req_size,
				      u32 *out_status, u8 *out_params,
				      u32 *out_params_size)
{
	u32 ce_type = 0, mask = 0;

	if (req_size >= 4)
		memcpy(&ce_type, req_params, 4);

	if (ce_type >= TU104_ENGINE_TYPE_COPY0 &&
	    ce_type < TU104_ENGINE_TYPE_COPY0 + TU104_NUM_CES)
		mask = 1u << (ce_type - TU104_ENGINE_TYPE_COPY0);

	memset(out_params, 0, 8);
	memcpy(out_params + 0, &ce_type, 4);
	memcpy(out_params + 4, &mask, 4);

	*out_params_size = req_size ? req_size : 8;
	*out_status = 0;

	nv_vgpu_info(ctx->vgpu, "vgsp-rm: CE_GET_CE_PCE_MASK type=0x%x -> 0x%x",
		     ce_type, mask);
}

/*
 * INTERNAL_GMMU_GET_STATIC_INFO (0x20800a59)
 *
 * The guest asks GSP-RM (us) for the GMMU static info; kgmmu. pStaticInfo->
 * replayableFaultBufferSize feeds kgmmuFaultBufferReplayableAllocate (called
 * from faultbufConstruct when UVM opens the device). Zero -> 0-page alloc ->
 * NV_ERR_NO_MEMORY -> faultbufConstruct fails and cuInit aborts.
 * params: replayableFaultBufferSize(4) + replayableShadowFaultBufferMetadata
 * Size(4) + nonReplayableFaultBufferSize(4) + nonReplayableShadowFaultBuffer
 * MetadataSize(4). Shadow metadata is only used with confidential computing,
 * so it stays 0.
 */
static void gsp_rm_handle_gmmu_get_static_info(struct gsp_emu_context *ctx,
					       u32 sequence,
					       u32 *out_status,
					       u8 *out_params,
					       u32 *out_params_size)
{
	u32 replay = TU104_GMMU_REPLAYABLE_FAULT_BUFFER_SIZE;
	u32 nonreplay = TU104_GMMU_NONREPLAYABLE_FAULT_BUFFER_SIZE;
	u32 zero = 0;

	memcpy(out_params + 0, &replay, 4);
	memcpy(out_params + 4, &zero, 4);
	memcpy(out_params + 8, &nonreplay, 4);
	memcpy(out_params + 12, &zero, 4);

	*out_params_size = 16;
	*out_status = 0;

	nv_vgpu_info(ctx->vgpu, "vgsp-rm: GMMU_GET_STATIC_INFO -> replayFaultBuf=0x%x nonReplayFaultBuf=0x%x",
		     replay, nonreplay);
}

/*
 * INTERNAL_MEMSYS_GET_STATIC_CONFIG (0x20800a1c)
 *
 * kmemsysInitStaticConfig_KERNEL() asks the physical RM (us) for the memory
 * system static config. The guest's memmgrAllocDetermineAlignment_GM107()
 * uses comprPageSize from it: with the historical generic zero reply,
 * comprPageSize-1 == 0xFFFFFFFF becomes the alignment for every compressed
 * 4KB-page surface, so a 48 KB client sysmem surface is rounded up to
 * exactly 4 GiB (the V_Init 7 x 4 GiB nv_alloc_pages wave). Serve the TU104
 * values instead; 64 KiB comprPageSize aligns such surfaces normally.
 * Param memsys_static_config=0 restores the legacy zero reply.
 */
static bool gsp_rm_memsys_static_config = true;
vgsp_dbg_param_named(memsys_static_config, gsp_rm_memsys_static_config, bool, 0644);
vgsp_dbg_param_desc(memsys_static_config,
	"Serve the TU104 MEMSYS_GET_STATIC_CONFIG (comprPageSize=64K) instead of the legacy zero reply (default 1)");

static void gsp_rm_handle_memsys_get_static_config(struct gsp_emu_context *ctx,
						   u8 *out_params,
						   u32 out_len,
						   u32 *out_status,
						   u32 *out_params_size)
{
	u64 l2 = TU104_MEMSYS_L2_CACHE_SIZE;
	u32 compr = TU104_MEMSYS_COMPR_PAGE_SIZE;
	u32 shift = TU104_MEMSYS_COMPR_PAGE_SHIFT;
	u32 ram = TU104_MEMSYS_RAM_TYPE_GDDR6;
	u32 ltc = TU104_MEMSYS_LTC_COUNT;
	u32 lts = TU104_MEMSYS_LTS_PER_LTC;

	if (out_len < 40)
		return;

	memset(out_params, 0, 40);
	/*
	 * Declare compbit backing disabled (offset 3 = bDisableCompbitBacking
	 * in NV2080_CTRL_INTERNAL_MEMSYS_GET_STATIC_CONFIG_PARAMS): without it,
	 * guest OpenGL/Vulkan VID_HEAP ALLOC_SIZE requests with
	 * LOCATION=VIDMEM + COMPR=ANY enter kmemsysAllocComprResources_KERNEL()
	 * and fail NV_ERR_INVALID_STATE (0x40), forcing every 3D color/depth
	 * buffer and texture to fall back to PCIe SYSMEM (7.3 GB/s) instead of
	 * uncompressed GDDR6 VIDMEM (313 GB/s).
	 */
	out_params[3] = 1; /* bDisableCompbitBacking */
	memcpy(out_params + 8, &l2, 8);
	memcpy(out_params + 20, &compr, 4);
	memcpy(out_params + 24, &shift, 4);
	memcpy(out_params + 28, &ram, 4);
	memcpy(out_params + 32, &ltc, 4);
	memcpy(out_params + 36, &lts, 4);

	*out_params_size = 40;
	*out_status = 0;

	nv_vgpu_info(ctx->vgpu,
		     "vgsp-rm: MEMSYS_GET_STATIC_CONFIG -> disableCbc=1 comprPageSize=0x%x shift=%u l2=0x%llx ltc=%u lts/ltc=%u",
		     compr, shift, (unsigned long long)l2, ltc, lts);
}

/*
 * STATIC_KGR_GET_GLOBAL_SM_ORDER (0x20800a22)
 *
 * kgrStaticInit copies globalSmOrder[grIdx] into the GR engine's static
 * info - init-critical (NV_CHECK_OK_OR_GOTO, cannot fail). Zeros leave
 * numSm=0 and the driver/nvidia-smi spin on empty topology. Report the
 * TU104 layout: 6 GPCs x 4 TPCs x 2 SMs = 48 SMs on GR0, engines 1-7 empty.
 * params: globalSmOrder[8] x (globalSmId[240]x12B + numSm(2) + numTpc(2)).
 */
/*
 * STATIC_KGR_GET_GLOBAL_SM_ORDER (0x20800a22)
 *
 * Adapts to every OpenRM 570..610+ globalSmOrder[8] layout from req_params_size:
 *   - 570.x (23072 B): 8 x (240 x 12 B + numSm + numTpc)
 *   - 575.x (26912 B): 8 x (240 x 14 B + numSm + numTpc)
 *   - 580..595 (30752 B): 8 x (240 x 16 B + numSm + numTpc)
 *   - 610.x (73760 B): 8 x (512 x 18 B + numSm + numTpc)
 */
static void gsp_rm_handle_kgr_get_global_sm_order(struct gsp_emu_context *ctx,
						  u32 sequence,
						  u32 req_params_size,
						  u32 *out_status,
						  u8 *out_params,
						  u32 *out_params_size)
{
	u32 def_sz = TU104_GR_MAX_ENGINES * sizeof(struct tu104_gr_global_sm_order);
	u32 out_sz = (req_params_size >= def_sz && (req_params_size % TU104_GR_MAX_ENGINES) == 0) ?
		     req_params_size : def_sz;
	u32 per_gr = out_sz / TU104_GR_MAX_ENGINES;
	u32 sm_bytes = (per_gr > 4u) ? (per_gr - 4u) : 0u;
	u32 max_sm = (sm_bytes >= 512u * 12u && (sm_bytes % 512u) == 0u) ? 512u : 240u;
	u32 ent_sz = (max_sm && sm_bytes >= max_sm * 12u) ? (sm_bytes / max_sm) : 12u;
	u32 idx = 0;
	u32 gpc, tpc, sm;
	u16 num_sm = TU104_NUM_SM;
	u16 num_tpc = TU104_NUM_TPC;

	memset(out_params, 0, out_sz);

	for (gpc = 0; gpc < TU104_NUM_GPC; gpc++) {
		for (tpc = 0; tpc < TU104_TPC_PER_GPC; tpc++) {
			for (sm = 0; sm < TU104_SM_PER_TPC; sm++) {
				u8 *ep = out_params + idx * ent_sz;
				u16 g_tpc = (u16)(gpc * TU104_TPC_PER_GPC + tpc);
				u16 v;

				idx++;
				v = (u16)gpc;   memcpy(ep + 0, &v, 2);  /* gpcId */
				v = (u16)tpc;   memcpy(ep + 2, &v, 2);  /* localTpcId */
				v = (u16)sm;    memcpy(ep + 4, &v, 2);  /* localSmId */
				v = g_tpc;      memcpy(ep + 6, &v, 2);  /* globalTpcId */
				v = (u16)gpc;   memcpy(ep + 8, &v, 2);  /* virtualGpcId */
				v = g_tpc;      memcpy(ep + 10, &v, 2); /* migratableTpcId */
				if (ent_sz == 18u) {
					v = g_tpc;
					memcpy(ep + 16, &v, 2);         /* virtualTpcId (610) */
				} else if (ent_sz >= 20u) {
					v = g_tpc;
					memcpy(ep + 18, &v, 2);         /* virtualTpcId (620+) */
				}
			}
		}
	}
	memcpy(out_params + per_gr - 4u, &num_sm, 2);
	memcpy(out_params + per_gr - 2u, &num_tpc, 2);

	*out_params_size = out_sz;
	*out_status = 0;

	nv_vgpu_info(ctx->vgpu,
		     "vgsp-rm: KGR_GET_GLOBAL_SM_ORDER -> %u SMs, %u TPCs on GR0 (sz=%u ent=%uB maxSm=%u)",
		     TU104_NUM_SM, TU104_NUM_TPC, out_sz, ent_sz, max_sm);
}

/*
 * STATIC_KGR_GET_INFO (0x20800a2a)
 *
 * Adapts to 570..610+ NV0080_CTRL_GR_INFO_MAX_SIZE (3712 B -> 4032 B).
 */
static void gsp_rm_handle_kgr_get_info(struct gsp_emu_context *ctx,
				       u32 sequence,
				       u32 req_params_size,
				       u32 *out_status,
				       u8 *out_params,
				       u32 *out_params_size)
{
	u32 def_sz = TU104_GR_INFO_MAX_ENGINES * sizeof(struct tu104_gr_static_info);
	u32 out_sz = (req_params_size >= def_sz && (req_params_size % TU104_GR_INFO_MAX_ENGINES) == 0) ?
		     req_params_size : def_sz;
	u32 per_gr = out_sz / TU104_GR_INFO_MAX_ENGINES;
	u32 max_entries = per_gr / sizeof(struct tu104_gr_info_entry);
	struct tu104_gr_static_info *info =
		(struct tu104_gr_static_info *)out_params; /* engine 0 */
	struct tu104_gr_info_entry *entries =
		(struct tu104_gr_info_entry *)out_params;
	u32 i;

	memset(out_params, 0, out_sz);

	/* positional array: index field = position for every entry */
	for (i = 0; i < max_entries; i++)
		entries[i].index = i;

	/* TU104 litter topology: 6 GPC x 4 TPC x 2 SM = 48 SMs */
	info->infoList[TU104_GR_INFO_IDX_LITTER_NUM_GPCS].data = TU104_NUM_GPC;
	info->infoList[TU104_GR_INFO_IDX_LITTER_NUM_TPC_PER_GPC].data =
		TU104_GR_INFO_LITTER_NUM_TPC_PER_GPC;
	info->infoList[TU104_GR_INFO_IDX_GPU_CORE_COUNT].data = TU104_NUM_SM;
	info->infoList[TU104_GR_INFO_IDX_LITTER_NUM_SM_PER_TPC].data = TU104_SM_PER_TPC;
	info->infoList[TU104_GR_INFO_IDX_FAMILY_MAX_TPC_PER_GPC].data = TU104_TPC_PER_GPC;

	/*
	 * Indices libcuda fetches via NV2080_CTRL_CMD_GR_GET_INFO when it
	 * builds the ucode-image clock table (GR_GET_INFO copies
	 * pGrInfo->infoList[index].data). Observed on real TU104: index 9
	 * -> 24 (devstate+0xe94 TPC count; 0 makes FUN_003e35f0 return
	 * NV_ERR_INVALID_ARGUMENT and cuCtxCreate fail 999), index 7 -> 6,
	 * index 0x17 -> 6 (devstate+0xb0/+0xb4 SM/TPC), index 0x22 -> 48.
	 */
	info->infoList[TU104_GR_INFO_IDX_SHADER_PIPE_COUNT].data =
		TU104_GR_INFO_SHADER_PIPE_COUNT;
	info->infoList[TU104_GR_INFO_IDX_SHADER_PIPE_SUB_COUNT].data =
		TU104_GR_INFO_SHADER_PIPE_SUB_COUNT;
	info->infoList[TU104_GR_INFO_IDX_RT_CORE_COUNT].data =
		TU104_GR_INFO_RT_CORE_COUNT;

	/* subcontext (VEID) counts: 64 per hw */
	info->infoList[TU104_GR_INFO_IDX_MAX_SUBCONTEXT_COUNT].data = TU104_MAX_SUBCONTEXT_COUNT;
	info->infoList[TU104_GR_INFO_IDX_MAX_LEGACY_SUBCONTEXT_COUNT].data = TU104_MAX_SUBCONTEXT_COUNT;
	info->infoList[TU104_GR_INFO_IDX_MAX_PER_ENGINE_SUBCONTEXT_COUNT].data = TU104_MAX_SUBCONTEXT_COUNT;

	/*
	 * GR identity for the nvidia-3d library.  SM_VERSION in particular
	 * gates nv3dAllocDevice (GetSpaVersion -> FALSE on
	 * SM_VERSION_NONE), which makes nvHsAllocDevice fail silently and
	 * nvidia-drm report "Failed to allocate NvKmsKapiDevice".
	 */
	info->infoList[TU104_GR_INFO_IDX_SM_VERSION].data = TU104_GR_INFO_SM_VERSION_7_5;
	info->infoList[TU104_GR_INFO_IDX_MAX_WARPS_PER_SM].data = TU104_MAX_WARPS_PER_SM;
	info->infoList[TU104_GR_INFO_IDX_MAX_THREADS_PER_WARP].data = TU104_MAX_THREADS_PER_WARP;
	info->infoList[TU104_GR_INFO_IDX_THREAD_STACK_SCALING_FACTOR].data =
		TU104_THREAD_STACK_SCALING_FACTOR;

	/*
	 * Complete TU104 GR static info fields queried by D3D11/D3D12 UMD
	 * (nvwgf2umx.dll divides by litter/register/SP counts during
	 * D3D11CreateDevice and faults with 0xc0000094 if left zero).
	 */
	info->infoList[0x00].data = 8;		/* MAXCLIPS */
	info->infoList[0x02].data = 16;		/* XBUF_MAX_PSETS_PER_BANK */
	info->infoList[0x03].data = 256;	/* BUFFER_ALIGNMENT */
	info->infoList[0x04].data = 256;	/* SWIZZLE_ALIGNMENT */
	info->infoList[0x05].data = 16;		/* VERTEX_CACHE_SIZE */
	info->infoList[0x06].data = 1;		/* VPE_COUNT */
	info->infoList[0x0a].data = 4;		/* SM_REG_BANK_COUNT */
	info->infoList[0x0b].data = 256;	/* SM_REG_BANK_REG_COUNT */
	info->infoList[0x0f].data = 160;	/* GEOM_GS_OBUF_ENTRIES */
	info->infoList[0x10].data = 160;	/* GEOM_XBUF_ENTRIES */
	info->infoList[0x11].data = 32;		/* FB_MEMORY_REQUEST_GRANULARITY */
	info->infoList[0x12].data = 32;		/* HOST_MEMORY_REQUEST_GRANULARITY */
	info->infoList[0x13].data = 4;		/* MAX_SP_PER_SM */
	info->infoList[0x15].data = 4;		/* LITTER_NUM_FBPS */
	info->infoList[0x16].data = 4;		/* LITTER_NUM_ZCULL_BANKS */
	info->infoList[0x18].data = 4;		/* LITTER_NUM_MIN_FBPS */
	info->infoList[0x19].data = 4;		/* LITTER_NUM_MXBAR_FBP_PORTS */
	info->infoList[0x1a].data = 1;		/* TIMESLICE_ENABLED */
	info->infoList[0x1b].data = 4;		/* LITTER_NUM_FBPAS */
	info->infoList[0x1c].data = 2;		/* LITTER_NUM_PES_PER_GPC */
	info->infoList[0x1e].data = 2;		/* LITTER_NUM_TPCS_PER_PES */
	info->infoList[0x1f].data = 2;		/* LITTER_NUM_MXBAR_HUB_PORTS */
	info->infoList[0x21].data = 1;		/* LITTER_NUM_HSHUB_FBP_PORTS */
	info->infoList[0x23].data = 384;	/* TENSOR_CORE_COUNT */
	info->infoList[0x24].data = 1;		/* LITTER_NUM_GRS */
	info->infoList[0x25].data = 8;		/* LITTER_NUM_LTCS */
	info->infoList[0x26].data = 32;		/* LITTER_NUM_LTC_SLICES */
	info->infoList[0x27].data = 1;		/* LITTER_NUM_GPCMMU_PER_GPC */
	info->infoList[0x28].data = 2;		/* LITTER_NUM_LTC_PER_FBP */
	info->infoList[0x2b].data = 1;		/* LITTER_NUM_FBPA_PER_FBP */
	info->infoList[0x32].data = 4;		/* LITTER_NUM_SLICES_PER_LTC */

	*out_params_size = out_sz;
	*out_status = 0;

	nv_vgpu_info(ctx->vgpu, "vgsp-rm: KGR_GET_INFO -> GR0 litter %uGPC/%uTPC/%uSM, maxSubctx=%u (sz=%u)",
		     TU104_NUM_GPC, TU104_TPC_PER_GPC, TU104_NUM_SM,
		     TU104_MAX_SUBCONTEXT_COUNT, out_sz);
}

/*
 * STATIC_KGR_GET_FLOORSPEEPING_MASKS (0x20800a26)
 *
 * Driver computes numGpcs from floorsweepingMasks.gpcMask; zero kills
 * krcWatchdogInit ("numGpcs > 0" assert -> RmInitAdapter bails). Fill
 * TU104's present-GPC/TPC masks: 6 GPCs (bits 0-5), 4 TPCs per GPC.
 */
static void gsp_rm_handle_kgr_get_floorsweeping_masks(
						struct gsp_emu_context *ctx,
						u32 sequence,
						u32 *out_status,
						u8 *out_params,
						u32 *out_params_size)
{
	struct tu104_gr_floorsweeping_masks *m =
		(struct tu104_gr_floorsweeping_masks *)out_params; /* engine 0 */
	u32 g;

	memset(out_params, 0, TU104_GR_INFO_MAX_ENGINES *
	       sizeof(struct tu104_gr_floorsweeping_masks));

	m->gpcMask = (1U << TU104_NUM_GPC) - 1;		/* bits 0-5 = 6 GPCs */
	m->physGpcMask = m->gpcMask;
	m->physGfxGpcMask = m->gpcMask;
	m->numGfxTpc = TU104_NUM_TPC;
	for (g = 0; g < TU104_NUM_GPC; g++) {
		m->tpcMask[g] = (1U << TU104_TPC_PER_GPC) - 1;	/* 4 TPCs */
		m->tpcCount[g] = TU104_TPC_PER_GPC;
		m->mmuPerGpc[g] = 1;
		m->numPesPerGpc[g] = 1;
		m->zcullMask[g] = (1U << TU104_TPC_PER_GPC) - 1;
	}

	*out_params_size = TU104_GR_INFO_MAX_ENGINES *
			   sizeof(struct tu104_gr_floorsweeping_masks);
	*out_status = 0;

	nv_vgpu_info(ctx->vgpu, "vgsp-rm: KGR_GET_FLOORSWEEPING_MASKS -> gpcMask=0x%x tpc/gpc=%u",
		     m->gpcMask, TU104_TPC_PER_GPC);
}

/*
 * STATIC_KGR_GET_CONTEXT_BUFFERS_INFO (0x20800a32)
 *
 * kgraphicsInitializeDeferredStaticData() asks the physical RM (GSP-RM) for
 * the per-engine context buffer sizes; kgrctxAllocMainCtxBuffer() then sizes
 * the golden image ctx buffer from engine[GRAPHICS].size. The zeroed generic
 * reply left size == 0 -> a 0-page allocation -> NV_ERR_NO_MEMORY at
 * mem_desc.c:1353 (kgrctxAllocMainCtxBuffer -> kgraphicsCreateGoldenImageChannel).
 *
 * The real physical RM probes these from the ctxsw ucode
 * (grSetupInitialCtxState -> grDiscoverCtxBufferSize) and reports NV_U32_MAX
 * for unsupported engine IDs. The client skips NV_U32_MAX entries in
 * kgraphicsCreateGoldenImageChannel's VA reservation, so the emulated layout
 * below mirrors that: page-aligned scratch sizes for the buffers the client
 * allocates, NV_U32_MAX for the engine IDs Turing does not support.
 */
static void gsp_rm_handle_kgr_get_context_buffers_info(
					struct gsp_emu_context *ctx,
					u32 sequence,
					u32 *out_status,
					u8 *out_params,
					u32 *out_params_size)
{
	static const struct tu104_ctx_buffer_info sizes[TU104_CTX_ENGINE_ID_COUNT] = {
		[TU104_CTX_ENG_GRAPHICS] = { TU104_CTX_SIZE_MAIN, 0x1000 },
		[TU104_CTX_ENG_GRAPHICS_ZCULL] = { TU104_CTX_SIZE_ZCULL, 0x1000 },
		[TU104_CTX_ENG_GRAPHICS_PM] = { TU104_CTX_SIZE_PM, 0x1000 },
		[TU104_CTX_ENG_GRAPHICS_PREEMPT] = { TU104_CTX_SIZE_PREEMPT, 0x1000 },
		[TU104_CTX_ENG_GRAPHICS_SPILL] = { TU104_CTX_SIZE_SPILL, 0x1000 },
		[TU104_CTX_ENG_GRAPHICS_PAGEPOOL] = { TU104_CTX_SIZE_PAGEPOOL, 0x1000 },
		[TU104_CTX_ENG_GRAPHICS_BETACB] = { TU104_CTX_SIZE_BETACB, 0x1000 },
		[TU104_CTX_ENG_GRAPHICS_RTV] = { TU104_CTX_SIZE_RTV, 0x1000 },
		[TU104_CTX_ENG_GRAPHICS_PATCH] = { TU104_CTX_SIZE_PATCH, 0x1000 },
		[TU104_CTX_ENG_GRAPHICS_BUNDLE_CB] = { TU104_CTX_SIZE_BUNDLE_CB, 0x1000 },
		[TU104_CTX_ENG_GRAPHICS_PAGEPOOL_GLOBAL] = { TU104_CTX_SIZE_PAGEPOOL, 0x1000 },
		[TU104_CTX_ENG_GRAPHICS_ATTRIBUTE_CB] = { TU104_CTX_SIZE_ATTRIBUTE_CB, 0x1000 },
		[TU104_CTX_ENG_GRAPHICS_RTV_CB_GLOBAL] = { TU104_CTX_SIZE_RTV_CB_GLOBAL, 0x1000 },
		[TU104_CTX_ENG_GRAPHICS_FECS_EVENT] = { TU104_CTX_SIZE_FECS_EVENT, 0x1000 },
		[TU104_CTX_ENG_GRAPHICS_PRIV_ACCESS_MAP] = { TU104_CTX_SIZE_PRIV_ACCESS_MAP, 0x1000 },
	};
	struct tu104_gr_get_context_buffers_info_params *info =
		(struct tu104_gr_get_context_buffers_info_params *)out_params;
	u32 e, i;

	memset(out_params, 0, sizeof(*info));

	for (e = 0; e < TU104_CTX_GPU_MAX_ENGINES; e++) {
		for (i = 0; i < TU104_CTX_ENGINE_ID_COUNT; i++) {
			/*
			 * r1781/CONT.435: use 0 (not NV_U32_MAX) for buffer
			 * kinds this chip does not support.  kgraphics treats
			 * size==0 as "not supported" and skips the buffer
			 * (kernel_graphics.c:1785); an NV_U32_MAX byte length
			 * would instead round up to exactly 4 GiB in the
			 * page-count computation.  The reserve-size sum also
			 * guards on NV_U32_MAX, so 0 is both safe and honest.
			 */
			if (sizes[i].size == 0) {
				info->engineContextBuffersInfo[e].engine[i].size = 0;
				info->engineContextBuffersInfo[e].engine[i].alignment = 0;
				continue;
			}
			info->engineContextBuffersInfo[e].engine[i].size = sizes[i].size;
			info->engineContextBuffersInfo[e].engine[i].alignment = sizes[i].alignment;
		}
	}

	*out_params_size = sizeof(*info);
	*out_status = 0;

	nv_vgpu_info(ctx->vgpu, "vgsp-rm: KGR_GET_CONTEXT_BUFFERS_INFO -> main ctx 0x%x, patch 0x%x, pm 0x%x (engines=%u x %u)",
		     TU104_CTX_SIZE_MAIN, TU104_CTX_SIZE_PATCH, TU104_CTX_SIZE_PM,
		     TU104_CTX_GPU_MAX_ENGINES, TU104_CTX_ENGINE_ID_COUNT);
}

/*
 * FB_GET_INFO_V2 (0x20801303)
 *
 * The client (kern_mem_sys_ctrl.c _fbGetFbInfos) sends a list of FB info
 * indices to the physical RM and expects the same indices back with data
 * populated. A zeroed reply trips "pFbInfos[i].index == ..." asserts and
 * leaves all FB info zero - CUDA/UVM read total/usable memory, BAR1 size,
 * L2/LTC topology from here. Echo the requested indices and fill in the
 * emulated TU104 values.
 */
/*
 * m113: FB_GET_INFO_V2 COMPRESSION_SIZE (index 0x01, bytes). The header:
 * "A return value of 0 indicates the GPU does not support compression" -
 * but the guest driver still attempts a COMPR-enabled, 64 KB-aligned
 * comptag allocation (vendor VidHeap alloc, attr COMPR=2) and fails it
 * NV_ERR_NO_MEMORY (0x51) when the comptag pool has no space, which
 * libcuda maps to VK_ERROR_OUT_OF_DEVICE_MEMORY (the vkAllocateMemory -2
 * gate). Report a comptag pool sized like the real Turing parts (~fb/16).
 * 0 = the historic "no compression" reply.
 */
static uint gsp_rm_fb_compr_mb = 128;
vgsp_dbg_param_named(wall2_fb_compr_mb, gsp_rm_fb_compr_mb, uint, 0644);
vgsp_dbg_param_desc(wall2_fb_compr_mb, "FB_GET_INFO_V2 COMPRESSION_SIZE in MiB (default 128, 0 = none)");

static u32 tu104_fb_info_data(struct gsp_emu_context *ctx, u32 index)
{
	u64 fb = nv_vgpu_fb_emul_size(ctx->vgpu);

	switch (index) {
	case TU104_FB_INFO_IDX_TILE_REGION_COUNT:
		return 0;
	case TU104_FB_INFO_IDX_COMPRESSION_SIZE:
		/* m113: non-zero comptag pool (bytes) - see gsp_rm_fb_compr_mb. */
		return gsp_rm_fb_compr_mb << 20;
	case TU104_FB_INFO_IDX_PARTITION_COUNT:
		return 1;
	/*
	 * r1781/CONT.435: every size index below is documented in KB
	 * (ctrl2080fb.h: RAM_SIZE/TOTAL_RAM_SIZE/USABLE_RAM_SIZE/HEAP_SIZE/
	 * MAPPABLE_HEAP_SIZE/HEAP_FREE/BAR1_SIZE/BAR1_AVAIL_SIZE are all
	 * "in kilobytes").  Returning the byte count over-reported the
	 * emulated FB size by 1024x to the X DDX (FbTotalSizeKb =
	 * 0x20000000 = 512 GB).  COMPRESSION_SIZE and L2CACHE_SIZE stay
	 * in bytes per the same header.
	 */
	case TU104_FB_INFO_IDX_BAR1_SIZE:
		return (u32)(fb >> 10);
	case TU104_FB_INFO_IDX_RAM_SIZE:
	case TU104_FB_INFO_IDX_TOTAL_RAM_SIZE:
	case TU104_FB_INFO_IDX_USABLE_RAM_SIZE:
		return (u32)(fb >> 10);
	case TU104_FB_INFO_IDX_HEAP_SIZE:
	case TU104_FB_INFO_IDX_MAPPABLE_HEAP_SIZE:
		return (u32)(fb >> 10);
	case TU104_FB_INFO_IDX_BUS_WIDTH:
		return 256;
	case TU104_FB_INFO_IDX_RAM_TYPE:
		return TU104_RAM_TYPE_GDDR6;
	case TU104_FB_INFO_IDX_BANK_COUNT:
		return 8;
	case TU104_FB_INFO_IDX_FB_TAX_SIZE_KB:
		return 0;
	case TU104_FB_INFO_IDX_LARGEST_FREE_REGION_SIZE_KB:
		return (u32)(fb >> 10);
	case TU104_FB_INFO_IDX_PARTITION_MASK:
		return 1;
	case TU104_FB_INFO_IDX_HEAP_FREE:
		return (u32)(fb >> 10);
	case TU104_FB_INFO_IDX_RAM_LOCATION:
		return TU104_RAM_LOCATION_GPU_DEDICATED;
	case TU104_FB_INFO_IDX_FBP_COUNT:
		return 1;
	case TU104_FB_INFO_IDX_FBP_MASK:
		return 1;
	case TU104_FB_INFO_IDX_L2CACHE_SIZE:
		return TU104_L2CACHE_SIZE;
	case TU104_FB_INFO_IDX_MEMORYINFO_VENDOR_ID:
		return TU104_MEMORYINFO_VENDOR_ID_SAMSUNG;
	case TU104_FB_INFO_IDX_BAR1_AVAIL_SIZE:
	case TU104_FB_INFO_IDX_BAR1_MAX_CONTIG_AVAIL_SIZE:
		return (u32)(fb >> 10);
	case TU104_FB_INFO_IDX_LTC_COUNT:
		return TU104_LTC_COUNT;
	case TU104_FB_INFO_IDX_LTS_COUNT:
		return TU104_LTS_COUNT;
	case TU104_FB_INFO_IDX_PSEUDO_CHANNEL_MODE:
		return TU104_PSEUDO_CHANNEL_MODE_DISABLED;
	case TU104_FB_INFO_IDX_ALLOW_PAGE_RETIREMENT:
		return 0;
	case TU104_FB_INFO_IDX_LTC_MASK:
		return (1U << TU104_LTC_COUNT) - 1;
	default:
		return 0;
	}
}

static void gsp_rm_handle_fb_get_info_v2(struct gsp_emu_context *ctx,
					 const u8 *req_params,
					 u32 req_params_size,
					 u32 *out_status,
					 u8 *out_params,
					 u32 out_capacity,
					 u32 *out_params_size)
{
	struct tu104_fb_get_info_v2_params *reply =
		(struct tu104_fb_get_info_v2_params *)out_params;
	u32 count = 0;
	u32 i;

	if (!tu104_fb_info_v2_prepare(req_params, req_params_size,
				      out_params, out_capacity, &count)) {
		*out_params_size = 0;
		*out_status = 0x1fu; /* NV_ERR_INVALID_ARGUMENT */
		return;
	}

	for (i = 0; i < count; i++) {
		u32 index;

		memcpy(&index, req_params + sizeof(count) +
		       i * sizeof(struct tu104_fb_info_entry), sizeof(index));
		reply->fbInfoList[i].index = index;
		reply->fbInfoList[i].data = tu104_fb_info_data(ctx, index);
	}

	*out_params_size = out_capacity;
	*out_status = 0;

	nv_vgpu_info(ctx->vgpu, "vgsp-rm: FB_GET_INFO_V2 -> %u entries populated (first idx=0x%x)",
		     count, count ? reply->fbInfoList[0].index : 0);
}

/*
 * CLK legacy domain queries (0x20809001 / 0x20809009 / 0x20809064)
 *
 * libcuda's clock-domain helper (libcuda+0xe8c410) walks these three queries
 * before it will report clock/ECC/perf data. It requires:
 *   - 0x20809009: bits 32 and 34 set in the 8-byte reply (domain presence);
 *   - 0x20809064: non-zero domain entries at reply offsets 12, 20, 28, 36;
 *   - 0x20809001: a selector mask overlapping those entries.
 * With the generic zero reply the helper returns CUDA_ERROR_NOT_FOUND, which
 * makes the dependent device-attribute queries (ECC_ENABLED = attr 36,
 * TOTAL_CONSTANT_MEMORY = attr 13) abort device initialization with
 * cudaErrorInitializationError. Populate only the fields the checks read;
 * clock rates stay zero (no fabricated frequencies).
 */
static void gsp_rm_handle_clk_domain_info(struct gsp_emu_context *ctx, u32 cmd,
					  u32 req_size,
					  u32 *out_status,
					  u8 *out_params,
					  u32 *out_params_size)
{
	u32 n = req_size ? req_size : 8;
	u32 one = 1;

	if (n > 4096)
		n = 4096;
	memset(out_params, 0, n);

	if (cmd == TU104_CTRL_CLK_DOMAIN_MASK) {
		u64 mask = (1ULL << 32) | (1ULL << 34);

		if (n >= sizeof(mask))
			memcpy(out_params, &mask, sizeof(mask));
	} else if (cmd == TU104_CTRL_CLK_DOMAIN_DATA) {
		if (n >= 16)
			memcpy(out_params + 12, &one, sizeof(one));
		if (n >= 24)
			memcpy(out_params + 20, &one, sizeof(one));
		if (n >= 32)
			memcpy(out_params + 28, &one, sizeof(one));
		if (n >= 40)
			memcpy(out_params + 36, &one, sizeof(one));
	} else { /* TU104_CTRL_CLK_DOMAIN_SEL */
		if (n >= sizeof(one))
			memcpy(out_params, &one, sizeof(one));
	}

	*out_params_size = n;
	*out_status = 0;

	if (gsp_sema_dbg)
		nv_vgpu_info(ctx->vgpu, "vgsp-rm: CLK domain info cmd=0x%x size=%u",
			     cmd, n);
}

/*
 * BUS_GET_INFO_V2 (0x20801823)
 *
 * Same flat index/data list pattern as FB_GET_INFO_V2. UVM's
 * gpuGetSysmemLinkInfo() asks for SYSMEM_CONNECTION_TYPE and then
 * PCIE_GPU_LINK_CAPS to compute the sysmem link bandwidth; a zeroed reply
 * makes getPCIELinkRateMBps() return NV_ERR_INVALID_STATE ("Unsupported
 * sysmem connection type"). Report a PCIe Gen3 x16 link for the emulated
 * vGPU and echo every requested index.
 */
static u32 gsp_rm_bus_gart_mb = 256;
module_param_named(bus_gart_mb, gsp_rm_bus_gart_mb, uint, 0644);
MODULE_PARM_DESC(bus_gart_mb,
	"BUS_GET_INFO_V2 GPU_GART_SIZE in MiB (default 256; 0 = historical zero reply, A/B). 4096 made the guest allocate a 4 GiB GART sysmem object at GL init (c15-c22 OOM/crash); 256 keeps the GART well below guest RAM.");

static u32 tu104_bus_info_data(u32 index)
{
	switch (index) {
	case TU104_BUS_INFO_IDX_TYPE:
		return TU104_BUS_INFO_TYPE_PCI_EXPRESS;
	case TU104_BUS_INFO_IDX_INTLINE:
		return 0;
	case TU104_BUS_INFO_IDX_PCIE_GPU_LINK_CAPS:
	case TU104_BUS_INFO_IDX_PCIE_ROOT_LINK_CAPS:
	case TU104_BUS_INFO_IDX_PCIE_UPSTREAM_LINK_CAPS:
	case TU104_BUS_INFO_IDX_PCIE_DOWNSTREAM_LINK_CAPS:
	case TU104_BUS_INFO_IDX_PCIE_GEN_INFO:
		return TU104_PCIE_LINK_CAP_GEN3_X16;
	case TU104_BUS_INFO_IDX_PCIE_GPU_LINK_CTRL_STATUS:
	case TU104_BUS_INFO_IDX_PCIE_ROOT_LINK_CTRL_STATUS:
	case TU104_BUS_INFO_IDX_PCIE_UPSTREAM_LINK_CTRL:
	case TU104_BUS_INFO_IDX_PCIE_DOWNSTREAM_LINK_CTRL:
		return TU104_PCIE_LINK_CTRL_STATUS_GEN3_X16;
	case TU104_BUS_INFO_IDX_SYSMEM_CONNECTION_TYPE:
		return TU104_BUS_INFO_SYSMEM_CONN_PCIE;
	case TU104_BUS_INFO_IDX_GPU_GART_SIZE:
		return READ_ONCE(gsp_rm_bus_gart_mb);
	case TU104_BUS_INFO_IDX_GPU_GART_SIZE_ALT:
		return 0;
	case TU104_BUS_INFO_IDX_GPU_GART_DMA_FLAGS_0:
	case TU104_BUS_INFO_IDX_GPU_GART_DMA_FLAGS_1:
		/* GPUGART | CTXDMA (bits 0 | 2). */
		return 0x5u;
	default:
		return 0;
	}
}

static void gsp_rm_handle_bus_get_info_v2(struct gsp_emu_context *ctx,
					  const u8 *req_params,
					  u32 req_params_size,
					  u32 *out_status,
					  u8 *out_params,
					  u32 *out_params_size)
{
	struct tu104_bus_get_info_v2_params *reply =
		(struct tu104_bus_get_info_v2_params *)out_params;
	u32 count = 0;
	u32 i;

	if (req_params_size >= sizeof(count))
		memcpy(&count, req_params, sizeof(count));
	if (count > TU104_BUS_INFO_MAX_LIST_SIZE)
		count = TU104_BUS_INFO_MAX_LIST_SIZE;

	memset(out_params, 0, sizeof(*reply));
	reply->busInfoListSize = count;

	for (i = 0; i < count; i++) {
		const u8 *in = req_params + sizeof(count) +
			       i * sizeof(struct tu104_bus_info_entry);
		u32 index = 0;

		if (sizeof(count) + (i + 1) * sizeof(struct tu104_bus_info_entry) <=
		    req_params_size)
			memcpy(&index, in, sizeof(index));

		reply->busInfoList[i].index = index;
		reply->busInfoList[i].data = tu104_bus_info_data(index);
	}

	*out_params_size = sizeof(*reply);
	*out_status = 0;

	nv_vgpu_info(ctx->vgpu, "vgsp-rm: BUS_GET_INFO_V2 -> %u entries populated (first idx=0x%x)",
		     count, count ? reply->busInfoList[0].index : 0);
	for (i = 0; i < count; i++)
		nv_vgpu_info(ctx->vgpu, "vgsp-rm:   bus[%u] idx=0x%x data=0x%x",
			     i, reply->busInfoList[i].index,
			     reply->busInfoList[i].data);
}

/*
 * NV90F1_CTRL_CMD_VASPACE_COPY_SERVER_RESERVED_PDES (0x90f10106)
 *
 * The client tells the server (us) the physical addresses of its GPU page
 * table levels together with the VA range they cover:
 *
 *   struct {
 *       NvHandle hSubDevice;        // +0
 *       NvU32    subDeviceId;       // +4
 *       NvU64    pageSize;          // +8   (coverage of the reserved level)
 *       NvU64    virtAddrLo;        // +16
 *       NvU64    virtAddrHi;        // +24
 *       NvU32    numLevelsToCopy;   // +32
 *       NvU32    pad;               // +36
 *       struct {                    // +40, 24 bytes each, 6 max
 *           NvU64 physAddress;
 *           NvU64 size;
 *           NvU32 aperture;         // 1=sysmem, 2=vidmem
 *           NvU8  pageShift;
 *       } levels[6];
 *   } // 184 bytes
 *
 * This is the client's own page table geometry: remember it so client GPU VAs
 * can be translated to guest physical addresses (e.g. to complete emulated
 * GPU semaphore releases).
 */
#define GSPRM_COPY_PDES_LEVELS_OFF	40
#define GSPRM_COPY_PDES_LEVEL_SIZE	24
#define GSPRM_COPY_PDES_MAX_LEVELS	6

/*
 * Namespace per-client VAS handles that multiple RM clients allocate with the
 * same numeric handle: R620+ creates two separate kernel CeUtils clients
 * (PMA objScrubber + kmemmgr pCeUtils) that both use hVas=0xb (0xc on
 * R570/R580), and Windows WDDM creates per-process VASes at 0xff000850.
 * XORing with h_client keeps every client's PDB isolated in svc.vas[].
 */
static inline u32 gsp_rm_vas_key(struct nv_vgpu_device *vgpu, u32 h_client,
				 u32 h_object)
{
	if (h_client && (h_object == 0xbu || h_object == 0xcu))
		return h_client ^ h_object;
	if (vgpu && vgpu->is_wddm_guest && h_client && h_object &&
	    h_object != 0xff000870u)
		return h_client ^ h_object;
	return h_object;
}

static bool gsp_rm_kern_vas_foreign(const struct gsp_rm_emu *rm, u32 h_client,
				    u32 key);

/*
 * One record per client and kernel VAS handle (0xb or 0xc) it registered.
 * A record is never evicted: it protects a live client's key. When the
 * table is full, the new client is not recorded and probes like before.
 */
static void gsp_rm_kern_vas_note(struct gsp_rm_emu *rm, u32 h_client,
				 u32 h_vas)
{
	struct gsp_rm_kern_vas *e = NULL, *vacant = NULL;
	u32 i;

	if (!h_client)
		return;
	for (i = 0; i < ARRAY_SIZE(rm->kern_vas); i++) {
		if (rm->kern_vas[i].h_client == h_client &&
		    rm->kern_vas[i].h_vas == h_vas)
			e = &rm->kern_vas[i];
		else if (!rm->kern_vas[i].h_client && !vacant)
			vacant = &rm->kern_vas[i];
	}
	/* Needs a guest that uses both 0xb and 0xc; no driver does. */
	if (gsp_rm_kern_vas_foreign(rm, h_client, h_client ^ h_vas))
		pr_warn_ratelimited("vgsp-rm: kernel VAS key 0x%x of client 0x%x is also another client's\n",
				    h_client ^ h_vas, h_client);
	if (!e)
		e = vacant;
	if (!e) {
		pr_warn_ratelimited("vgsp-rm: kernel VAS table full, client 0x%x VAS 0x%x not recorded\n",
				    h_client, h_vas);
		return;
	}
	e->h_client = h_client;
	e->h_vas = h_vas;
	e->seq = ++rm->kern_vas_seq;
}

/* The handle the client registered last, 0 if none. */
static u32 gsp_rm_kern_vas_lookup(const struct gsp_rm_emu *rm, u32 h_client)
{
	u32 i, h_vas = 0, seq = 0;

	for (i = 0; h_client && i < ARRAY_SIZE(rm->kern_vas); i++)
		if (rm->kern_vas[i].h_client == h_client &&
		    (!h_vas || (s32)(rm->kern_vas[i].seq - seq) > 0)) {
			h_vas = rm->kern_vas[i].h_vas;
			seq = rm->kern_vas[i].seq;
		}
	return h_vas;
}

/*
 * True if a client other than h_client registered the VAS that has this
 * key. The keys of 0xb and 0xc overlap across clients: (h ^ 0xb) is
 * (h' ^ 0xc) for h' = h ^ 7.
 */
static bool gsp_rm_kern_vas_foreign(const struct gsp_rm_emu *rm, u32 h_client,
				    u32 key)
{
	u32 i;

	for (i = 0; i < ARRAY_SIZE(rm->kern_vas); i++)
		if (rm->kern_vas[i].h_client &&
		    rm->kern_vas[i].h_client != h_client &&
		    (rm->kern_vas[i].h_client ^ rm->kern_vas[i].h_vas) == key)
			return true;
	return false;
}

/*
 * The client is gone: drop both of its kernel VAS keys, except a key that
 * a live client registered. A client that was not recorded (full table)
 * still gets its keys dropped.
 */
static void gsp_rm_kern_vas_retire(struct gsp_rm_emu *rm,
				   struct nv_vgpu_device *vgpu, u32 h_client)
{
	u32 i;

	if (!h_client)
		return;
	for (i = 0; i < ARRAY_SIZE(rm->kern_vas); i++)
		if (rm->kern_vas[i].h_client == h_client)
			memset(&rm->kern_vas[i], 0, sizeof(rm->kern_vas[i]));
	if (!gsp_rm_kern_vas_foreign(rm, h_client, h_client ^ 0xbu))
		gsp_sema_service_vaspace_del_client(vgpu, h_client,
						    h_client ^ 0xbu);
	if (!gsp_rm_kern_vas_foreign(rm, h_client, h_client ^ 0xcu))
		gsp_sema_service_vaspace_del_client(vgpu, h_client,
						    h_client ^ 0xcu);
}

#define GSPRM_VASPACE_INDEX_GPU_DEVICE	3u

#define GSPRM_DEV_VAS_KEY_BASE		0xdefa0000u

/* VA-space key of a device's default VAS; the real handle is always 0. */
static u32 gsp_rm_dev_vas_key(const struct gsp_rm_emu *rm,
			      const struct gsp_rm_dev_vas *d)
{
	return GSPRM_DEV_VAS_KEY_BASE + (u32)(d - rm->dev_vas);
}

static struct gsp_rm_dev_vas *gsp_rm_dev_vas_find(struct gsp_rm_emu *rm,
						  u32 h_client, u32 h_device)
{
	u32 i;

	for (i = 0; h_client && i < ARRAY_SIZE(rm->dev_vas); i++)
		if (rm->dev_vas[i].h_client == h_client &&
		    rm->dev_vas[i].h_device == h_device)
			return &rm->dev_vas[i];
	return NULL;
}

/* FERMI_VASPACE_A with index GPU_DEVICE: a handle to the default VAS. */
static void gsp_rm_dev_vas_note(struct gsp_emu_context *ctx, u32 h_client,
				u32 h_device, u32 h_temp, const u8 *params,
				u32 params_size)
{
	struct gsp_rm_emu *rm = ctx->rm_emu;
	struct gsp_rm_dev_vas *d;
	u32 index = 0, i;

	if (!vgsp_exact_channels(ctx->vgpu) || !h_client || params_size < 4)
		return;
	memcpy(&index, params, 4);
	if (index != GSPRM_VASPACE_INDEX_GPU_DEVICE)
		return;
	d = gsp_rm_dev_vas_find(rm, h_client, h_device);
	for (i = 0; !d && i < ARRAY_SIZE(rm->dev_vas); i++)
		if (!rm->dev_vas[i].h_client)
			d = &rm->dev_vas[i];
	if (!d) {
		pr_warn_ratelimited("vgsp-rm: default VAS table full, client=0x%x not tracked\n",
				    h_client);
		return;
	}
	d->h_client = h_client;
	d->h_device = h_device;
	d->h_temp = h_temp;
}

static void gsp_rm_dev_vas_publish(struct gsp_rm_emu *rm, u32 h_client,
				   u32 h_temp, u64 pdb, u32 entries,
				   bool vidmem)
{
	u32 i;

	for (i = 0; i < ARRAY_SIZE(rm->dev_vas); i++) {
		struct gsp_rm_dev_vas *d = &rm->dev_vas[i];

		if (!h_client || !h_temp || d->h_client != h_client ||
		    d->h_temp != h_temp)
			continue;
		d->pdb = pdb;
		d->entries = entries;
		d->vidmem = vidmem;
	}
}

/* The temporary handle, the client's device or the whole client was freed. */
static void gsp_rm_dev_vas_retire(struct gsp_emu_context *ctx, u32 h_client,
				  u32 h_object)
{
	struct gsp_rm_emu *rm = ctx->rm_emu;
	u32 i;

	for (i = 0; h_client && i < ARRAY_SIZE(rm->dev_vas); i++) {
		struct gsp_rm_dev_vas *d = &rm->dev_vas[i];
		u32 key = gsp_rm_dev_vas_key(rm, d);

		if (d->h_client != h_client)
			continue;
		if (h_object == d->h_temp)
			d->h_temp = 0;	/* the directory stays valid */
		if (h_object != h_client && h_object != d->h_device)
			continue;
		if (d->pdb) {
			gsp_phys_verbatim_on_free(ctx->vgpu, h_client, key);
			gsp_sema_service_vaspace_del_client(ctx->vgpu, h_client,
							    key);
		}
		memset(d, 0, sizeof(*d));
	}
}

static void gsp_rm_handle_copy_server_pdes(struct gsp_emu_context *ctx,
					   u32 h_client, u32 h_object,
					   const u8 *params, u32 params_size)
{
	struct gsp_rm_emu *rm = ctx->rm_emu;
	u64 va_lo = 0, va_hi = 0, page_size = 0;
	u32 num_levels = 0, i;

	if (params_size < GSPRM_COPY_PDES_LEVELS_OFF)
		return;

	memcpy(&page_size, params + 8, 8);
	memcpy(&va_lo, params + 16, 8);
	memcpy(&va_hi, params + 24, 8);
	memcpy(&num_levels, params + 32, 4);
	if (num_levels > GSPRM_COPY_PDES_MAX_LEVELS)
		num_levels = GSPRM_COPY_PDES_MAX_LEVELS;
	/* A short list would mix its levels with those of the last one. */
	if (GSPRM_COPY_PDES_LEVELS_OFF +
	    num_levels * GSPRM_COPY_PDES_LEVEL_SIZE > params_size)
		return;

	rm->pt.va_lo = va_lo;
	rm->pt.va_hi = va_hi;
	rm->pt.page_size = page_size;
	rm->pt.num_levels = num_levels;

	nv_vgpu_info(ctx->vgpu,
		     "vgsp-rm: COPY_SERVER_PDES va=[0x%llx..0x%llx] pageSize=0x%llx levels=%u",
		     va_lo, va_hi, page_size, num_levels);

	for (i = 0; i < num_levels; i++) {
		const u8 *lv = params + GSPRM_COPY_PDES_LEVELS_OFF +
			       i * GSPRM_COPY_PDES_LEVEL_SIZE;
		u64 phys = 0, size = 0;
		u32 aperture = 0;
		u8 page_shift = 0;

		memcpy(&phys, lv + 0, 8);
		memcpy(&size, lv + 8, 8);
		memcpy(&aperture, lv + 16, 4);
		memcpy(&page_shift, lv + 20, 1);

		rm->pt.levels[i].phys = phys;
		rm->pt.levels[i].size = size;
		rm->pt.levels[i].aperture = aperture;
		rm->pt.levels[i].page_shift = page_shift;

		nv_vgpu_info(ctx->vgpu,
			     "vgsp-rm:   pt level[%u] phys=0x%llx size=0x%llx aperture=%u pageShift=%u",
			     i, phys, size, aperture, page_shift);
	}

	/*
	 * r496j: this control IS the kernel RM publishing the page-table
	 * chain of its internal VAS (the level[0..] instances with their
	 * phys addresses and page shifts). The chain can name the X/GL
	 * channel's pushbuffer pages and progress semaphore, for which no
	 * other translation source exists (the fn-54 SET_PAGE_DIRECTORY
	 * path is external-VAS/UVM only). It is NOT registered directly:
	 * a blast registration of every client's directory let a stale
	 * kernel directory answer another client's VA in the walker's
	 * first-success order (the r459 stale-directory class; observed
	 * as a CUDA client hanging after DEVICE with r496g). Instead the
	 * root is offered as a CANDIDATE; the progress service registers
	 * it only after it has been VERIFIED against a content-validated
	 * pair of that very client (the ring found by the RAM content
	 * scan).
	 */
	if (num_levels >= 1 && rm->pt.levels[0].phys &&
	    rm->pt.levels[0].size >= 8 &&
	    rm->pt.levels[0].size <= 4096 * 8) {
		vgsp_host_sync_bar2_to_fb(ctx->vgpu);
		/*
		 * GMMU_APERTURE encoding in COPY_SERVER_PDES: 1 = VIDEO (FB),
		 * 3 = SYS_COH, 4 = SYS_NONCOH. Never override explicit SYSMEM
		 * apertures (3/4) when phys < fb_emul_size (common on 2G/4G
		 * mdevs with guest RAM in [0..2 GiB)).
		 */
		bool vidmem = (rm->pt.levels[0].aperture == 1) ||
			      (rm->pt.levels[0].aperture == 0 &&
			       rm->pt.levels[0].phys <
			       nv_vgpu_fb_emul_size(ctx->vgpu));

		if (rm->pt.levels[0].page_shift == 47)
			gsp_rm_dev_vas_publish(rm, h_client, h_object,
					       rm->pt.levels[0].phys,
					       (u32)(rm->pt.levels[0].size / 8),
					       vidmem);

		if (vgsp_arch_is_blackwell(ctx->vgpu->arch)) {
			/*
			 * On Blackwell (GB10B / GB202) 57-bit GMMU v3 (PD4..PD0),
			 * COPY_SERVER_PDES can be invoked for partial sub-ranges
			 * starting at a lower level (page_shift < 56, e.g. PD2=38).
			 * Only register level[0] as the root PDB when it is the
			 * true 57-bit PD4 root (page_shift == 56).
			 */
			if (rm->pt.levels[0].page_shift == 56) {
				struct sema_vaspace_desc vdesc;

				memset(&vdesc, 0, sizeof(vdesc));
				vdesc.vgpu = ctx->vgpu;
				vdesc.h_vaspace = h_object;
				vdesc.pdb = rm->pt.levels[0].phys;
				vdesc.num_entries = (u32)(rm->pt.levels[0].size / 8);
				vdesc.b_vidmem = vidmem;
				vdesc.verified = true;
				gsp_sema_service_vaspace_add(&vdesc);
				gsp_phys_verbatim_vas_note(ctx->vgpu, h_client, h_object,
							   vdesc.pdb, vdesc.num_entries,
							   vidmem);
				nv_vgpu_info(ctx->vgpu,
					     "vgsp-gb10b-rm: VAS 0x%x page directory registered pdb=0x%llx entries=%u (%s)",
					     h_object, vdesc.pdb, vdesc.num_entries,
					     vidmem ? "vidmem" : "sysmem");
			}
		} else if ((h_object == 0xcu || h_object == 0xbu ||
			    h_object == 0xff000870u ||
			    h_object == 0xff000850u ||
			    ctx->vgpu->is_wddm_guest ||
			    vgsp_is_host_client(ctx->vgpu) ||
			    /* RM-generated handle: UVM's internal channel VAS. */
			    (vgsp_exact_channels(ctx->vgpu) &&
			     (h_object & 0xfff00000u) == 0xcaf00000u)) &&
			   rm->pt.levels[0].page_shift == 47 &&
			   rm->pt.levels[0].phys != 0) {
			/*
			 * Kernel CeUtils scrubber VAS (0xc on R570/R580, 0xb
			 * on R620+) and Windows WDDM KMD/process VASes
			 * (0xff000870 / 0xff000850 / any subsequent WDDM
			 * client VAS): register the L0 page directory directly
			 * so svc_scrub_pass and GPFIFO/pushbuffer VA walks
			 * resolve immediately. A UVM channel of an exact guest needs
			 * that too: if the content scan misses its ring, the
			 * guest spins in UVM_REGISTER_GPU.
			 */
			struct sema_vaspace_desc vdesc;

			if (h_object == 0xff000870u || h_object == 0xff000850u)
				ctx->vgpu->is_wddm_guest = true;
			if (h_object == 0xbu || h_object == 0xcu)
				gsp_rm_kern_vas_note(rm, h_client, h_object);
			memset(&vdesc, 0, sizeof(vdesc));
			vdesc.vgpu = ctx->vgpu;
			vdesc.h_vaspace = gsp_rm_vas_key(ctx->vgpu, h_client,
							 h_object);
			vdesc.h_client = h_client;
			vdesc.pdb = rm->pt.levels[0].phys;
			vdesc.num_entries = (u32)(rm->pt.levels[0].size / 8);
			vdesc.b_vidmem = vidmem;
			vdesc.verified = true;
			gsp_sema_service_vaspace_add(&vdesc);
			gsp_phys_verbatim_vas_note(ctx->vgpu, h_client,
						   vdesc.h_vaspace,
						   vdesc.pdb, vdesc.num_entries,
						   vidmem);
			nv_vgpu_info(ctx->vgpu,
				     "vgsp-rm: kernel/WDDM VAS 0x%x (key=0x%x) registered pdb=0x%llx entries=%u (%s)",
				     h_object, vdesc.h_vaspace, vdesc.pdb,
				     vdesc.num_entries,
				     vidmem ? "vidmem" : "sysmem");
		} else if (ctx->vgpu->is_wddm_guest) {
			/*
			 * Partial non-root level copy (pageShift != 47): ignore
			 * so lower page tables never pollute root PDB state.
			 */
		} else {
			gsp_sema_service_vaspace_candidate_add(
				ctx->vgpu, h_client, h_object,
				rm->pt.levels[0].phys,
				(u32)(rm->pt.levels[0].size / 8), vidmem);
			gsp_phys_verbatim_vas_note(ctx->vgpu, h_client, h_object,
						   rm->pt.levels[0].phys,
						   (u32)(rm->pt.levels[0].size / 8),
						   vidmem);
			nv_vgpu_info(ctx->vgpu,
				     "vgsp-rm: VAS 0x%x page directory offered as candidate pdb=0x%llx entries=%u (%s; registered only after a content-verified ring walk)",
				     h_object, (u64)rm->pt.levels[0].phys,
				     (u32)(rm->pt.levels[0].size / 8),
				     vidmem ? "vidmem" : "sysmem");
		}
	}
}

static bool gsp_rm_alloc_interesting(u32 class_id);

/*
 * Channel (GPFIFO) classes across generations. Their allocation parameters
 * carry the GPFIFO GPU VA/entry count and the guest-physical USERD/instance
 * blocks, which is what the emulated-GPU progress service needs to run the
 * work the guest submits on the channel.
 */
static bool gsp_rm_is_channel_class(u32 class_id)
{
	switch (class_id) {
	case 0x906f:	/* MAXWELL_CHANNEL_GPFIFO_A */
	case 0xa06f:	/* KEPLER_CHANNEL_GPFIFO_A */
	case 0xb06f:	/* PASCAL_CHANNEL_GPFIFO_A */
	case 0xc06f:	/* VOLTA_CHANNEL_GPFIFO_A (PRE-TURING NAME) */
	case 0xc36f:	/* VOLTA_CHANNEL_GPFIFO_A */
		/*
		 * r828: the RC watchdog's channel allocates 0xc36f on this
		 * device (the driver's gpfifoMapping loop picks the first
		 * class the gpu reports supported) - without it in this set
		 * the channel never reaches the progress service, its class2d
		 * notifier cycle (SET_NOTIFY_A/B + NOTIFY) never executes and
		 * the guest's krcWatchdog declares the GPU locked after its
		 * 7 s timeout as soon as robust channels are in play.
		 */
	case 0xc46f:	/* TURING_CHANNEL_GPFIFO_A */
	case 0xc56f:	/* AMPERE_CHANNEL_GPFIFO_A */
	case 0xc86f:	/* HOPPER_CHANNEL_GPFIFO_A */
	case 0xc96f:	/* BLACKWELL_CHANNEL_GPFIFO_A */
	case 0xca6f:	/* BLACKWELL_CHANNEL_GPFIFO_B */
		return true;
	default:
		return false;
	}
}

/* NV_CHANNEL_ALLOC_PARAMS offsets (alloc/alloc_channel.h) */
#define GSPRM_CHAN_GPFIFO_OFFSET	8
#define GSPRM_CHAN_GPFIFO_ENTRIES	16
#define GSPRM_CHAN_ENGINE_TYPE		128
#define GSPRM_CHAN_CID			132
#define GSPRM_CHAN_INSTANCE_MEM		144
#define GSPRM_CHAN_USERD_MEM		168
#define GSPRM_CHAN_MEM_APERTURE		16	/* offset of addressSpace in the desc */
#define GSPRM_CHAN_NOTIFIER_MEM		248
#define GSPRM_CHAN_HUSERD_MEMORY	32	/* NvHandle hUserdMemory[NV_MAX_SUBDEVICES] */
#define GSPRM_CHAN_USERD_OFFSET		64	/* NvU64 userdOffset[NV_MAX_SUBDEVICES] */

/*
 * CONT.438: client memory-object ALLOCs - the objects hUserdMemory can name.
 *
 * NV_MEMORY_ALLOCATION_PARAMS (nvos.h:1631-1668; ABI asserted by
 * gsp_phys_booter.c static_asserts): 128 bytes, u64 fields 8-byte aligned.
 *   attr   @24 (u32)   location bits 1:0 (NVOS32_ATTR_LOCATION_VIDMEM = 0,
 *                      NVOS32_ATTR_LOCATION_PCI = 1)
 *   size   @64 (u64)   [IN/OUT]
 *   offset @80 (u64)   [IN/OUT] - the server-returned GPU physical base for
 *                      sysmem (class 0x3e NV01_MEMORY_SYSTEM) or the FB
 *                      offset for vidmem (class 0x40 NV01_MEMORY_LOCAL_USER).
 *                      Both classes share this layout (cl003e.h:33,
 *                      cl0040.h:34; the allocation call is nv_gpu_ops.c:
 *                      4644).
 *
 * NV_MEMORY_VIRTUAL_ALLOCATION_PARAMS (cl0070.h:66-70) is only 24 bytes
 * { offset @0, limit @8, hVASpace @16 } - a VA-range reservation, not a
 * physical allocation, so it must never be turned into a PA. Class 0x50a0
 * NV50_MEMORY_VIRTUAL is allocated with NV_MEMORY_ALLOCATION_PARAMS and also
 * returns a VA in .offset (nv_gpu_ops.c:4727-4730); same rule.
 */
#define GSPRM_MEM_ALLOC_SIZE		64
#define GSPRM_MEM_ALLOC_OFFSET		80
#define GSPRM_MEM_VIRT_OFFSET		0
#define GSPRM_MEM_VIRT_LIMIT		8

static struct gsp_rm_mem_object *
gsp_rm_mem_object_find(struct gsp_rm_emu *rm, u32 h_client, u32 h_object)
{
	u32 i;

	for (i = 0; i < rm->mem_objects_n; i++) {
		struct gsp_rm_mem_object *e = &rm->mem_objects[i];

		if (e->valid && e->h_client == h_client &&
		    e->h_object == h_object)
			return e;
	}
	return NULL;
}

/* Reuse a retired slot, append while the table has room, else evict. */
static struct gsp_rm_mem_object *gsp_rm_mem_object_slot(struct gsp_rm_emu *rm)
{
	struct gsp_rm_mem_object *e;
	u32 i, slot;

	for (i = 0; i < rm->mem_objects_n; i++) {
		if (!rm->mem_objects[i].valid)
			return &rm->mem_objects[i];
	}
	if (rm->mem_objects_n < GSPRM_MAX_MEM_OBJECTS)
		return &rm->mem_objects[rm->mem_objects_n++];

	slot = rm->mem_objects_next++ % GSPRM_MAX_MEM_OBJECTS;
	e = &rm->mem_objects[slot];
	if (rm->mem_object_evictions < 8) {
		rm->mem_object_evictions++;
		pr_info("vgsp-rm: mem-object table full; evicting (hClient=0x%x hObject=0x%x class=0x%x) for a new allocation\n",
			e->h_client, e->h_object, e->class_id);
	}
	return e;
}

static void gsp_rm_mem_object_note(struct gsp_rm_emu *rm, u32 h_client,
				   u32 h_parent, u32 h_object, u32 class_id,
				   const u8 *params, u32 params_size)
{
	struct gsp_rm_mem_object *e;
	u64 base = 0, size = 0;
	u32 address_space;

	switch (class_id) {
	case 0x3e:	/* NV01_MEMORY_SYSTEM */
	case 0x40:	/* NV01_MEMORY_LOCAL_USER */
		if (params_size < GSPRM_MEM_ALLOC_OFFSET + 8)
			return;
		memcpy(&base, params + GSPRM_MEM_ALLOC_OFFSET, 8);
		if (params_size >= GSPRM_MEM_ALLOC_SIZE + 8)
			memcpy(&size, params + GSPRM_MEM_ALLOC_SIZE, 8);
		address_space = class_id == 0x3e ? GSPRM_MEM_AS_SYSMEM
						 : GSPRM_MEM_AS_VIDMEM;
		break;
	case 0x70:	/* NV01_MEMORY_VIRTUAL (VA range) */
		if (params_size < 16)
			return;
		memcpy(&base, params + GSPRM_MEM_VIRT_OFFSET, 8);
		memcpy(&size, params + GSPRM_MEM_VIRT_LIMIT, 8);
		address_space = GSPRM_MEM_AS_VIRTUAL;
		break;
	case 0x50a0:	/* NV50_MEMORY_VIRTUAL (VA in .offset) */
		if (params_size < GSPRM_MEM_ALLOC_OFFSET + 8)
			return;
		memcpy(&base, params + GSPRM_MEM_ALLOC_OFFSET, 8);
		if (params_size >= GSPRM_MEM_ALLOC_SIZE + 8)
			memcpy(&size, params + GSPRM_MEM_ALLOC_SIZE, 8);
		address_space = GSPRM_MEM_AS_VIRTUAL;
		break;
	default:
		return;
	}

	e = gsp_rm_mem_object_find(rm, h_client, h_object);
	if (!e)
		e = gsp_rm_mem_object_slot(rm);
	e->h_object = h_object;
	e->h_client = h_client;
	e->h_parent = h_parent;
	e->class_id = class_id;
	e->base = base;
	e->size = size;
	e->address_space = (u8)address_space;
	e->valid = true;

	if ((class_id == 0x3e || class_id == 0x40) &&
	    rm->mem_object_logs < 64) {
		rm->mem_object_logs++;
		nv_vgpu_info(rm->vgpu,
			     "vgsp-rm: mem-object hClient=0x%x hParent=0x%x hObject=0x%x class=0x%x base=0x%llx size=0x%llx as=%u\n",
			     h_client, h_parent, h_object, class_id, base,
			     size, address_space);
	}
}

static void gsp_rm_mem_object_retire(struct gsp_rm_emu *rm, u32 h_root,
				     u32 h_object)
{
	u32 i, retired = 0;

	for (i = 0; i < rm->mem_objects_n; i++) {
		struct gsp_rm_mem_object *e = &rm->mem_objects[i];

		if (!e->valid)
			continue;
		/*
		 * A normal FREE names the object (hObjectOld) and the freeing
		 * client (hRoot); a root FREE names the client itself. Handles
		 * are recycled across sessions, so both must match.
		 */
		if ((h_object && h_object != h_root &&
		     e->h_object == h_object &&
		     (!h_root || e->h_client == h_root)) ||
		    (h_object && h_object == h_root &&
		     e->h_client == h_root)) {
			e->valid = false;
			retired++;
		}
	}
	if (retired && gsp_sema_dbg)
		nv_vgpu_info(rm->vgpu,
			     "vgsp-rm: retired %u mem-object record(s) on FREE hObject=0x%x hRoot=0x%x\n",
			     retired, h_object, h_root);
}

static bool gsp_rm_mem_object_alias(struct gsp_rm_emu *rm, u32 h_dst_client,
				    u32 h_dst_object, u32 h_src_client,
				    u32 h_src_object)
{
	struct gsp_rm_mem_object *src, *dst;

	src = gsp_rm_mem_object_find(rm, h_src_client, h_src_object);
	if (!src)
		return false;

	dst = gsp_rm_mem_object_find(rm, h_dst_client, h_dst_object);
	if (!dst)
		dst = gsp_rm_mem_object_slot(rm);

	*dst = *src;
	dst->h_client = h_dst_client;
	dst->h_object = h_dst_object;
	dst->valid = true;
	return true;
}

/*
 * CONT.438: resolve a GSP-client channel's client-allocated USERD.
 *
 * On GSP, bClientAllocatedUserD channels carry hUserdMemory[subdev]
 * (NV_CHANNEL_ALLOC_PARAMS @32; gsp_abi_check.c:1764) and
 * userdOffset[subdev] (@64), while the userdMem memdesc (@168) stays zero.
 * The real server resolves the handle to a memory object and uses
 * memdescGetPhysAddr(..., userdOffset) (kernel_channel_gv100.c:204).
 * We can do the same only when the object's ALLOC already taught us a
 * physical base; otherwise leave USERD zero and say why. Never invent a PA:
 * the service later writes GP_GET through the adopted block.
 */
static void gsp_rm_resolve_channel_userd(struct gsp_emu_context *ctx,
					 struct sema_channel_desc *desc,
					 u32 h_client, u32 h_object,
					 u32 h_userd, u64 userd_offset)
{
	struct gsp_rm_emu *rm = ctx->rm_emu;
	struct gsp_rm_mem_object *e;
	u64 pa;

	e = gsp_rm_mem_object_find(rm, h_client, h_userd);
	if (!e) {
		struct gsp_rm_mem_object *alias = NULL;
		u32 i;

		for (i = 0; i < rm->mem_objects_n; i++) {
			struct gsp_rm_mem_object *cand = &rm->mem_objects[i];

			if (cand->valid && cand->h_object == h_userd) {
				alias = cand;
				break;
			}
		}
		if (alias)
			pr_info_ratelimited("vgsp-rm: chan USERD client-alloc hObject=0x%x hUserd=0x%x off=0x%llx UNRESOLVED (handle exists under hClient=0x%x class=0x%x base=0x%llx, channel hClient=0x%x); leaving USERD zero\n",
					    h_object, h_userd,
					    (unsigned long long)userd_offset,
					    alias->h_client, alias->class_id,
					    (unsigned long long)alias->base,
					    h_client);
		else
			pr_info_ratelimited("vgsp-rm: chan USERD client-alloc hObject=0x%x hUserd=0x%x off=0x%llx UNRESOLVED (no memory object in table, n=%u); leaving USERD zero\n",
					    h_object, h_userd,
					    (unsigned long long)userd_offset,
					    rm->mem_objects_n);
		return;
	}

	if (e->address_space == GSPRM_MEM_AS_VIRTUAL) {
		pr_info_ratelimited("vgsp-rm: chan USERD client-alloc hObject=0x%x hUserd=0x%x class=0x%x is a virtual range (base=0x%llx); refusing to guess a PA, leaving USERD zero\n",
				    h_object, h_userd, e->class_id,
				    (unsigned long long)e->base);
		return;
	}
	if (!e->base) {
		pr_info_ratelimited("vgsp-rm: chan USERD client-alloc hObject=0x%x hUserd=0x%x class=0x%x base=0 (server did not echo a physical base); leaving USERD zero\n",
				    h_object, h_userd, e->class_id);
		return;
	}
	/* A physical base is page-granular; anything else is not a PA we know. */
	if (e->base & 0xfff) {
		pr_info_ratelimited("vgsp-rm: chan USERD client-alloc hObject=0x%x hUserd=0x%x class=0x%x unaligned base=0x%llx; leaving USERD zero\n",
				    h_object, h_userd, e->class_id,
				    (unsigned long long)e->base);
		return;
	}
	/* GP_GET @0x88 / GP_PUT @0x8c must lie inside the object. */
	if (e->size && userd_offset + 0x90 > e->size) {
		pr_info_ratelimited("vgsp-rm: chan USERD client-alloc hObject=0x%x hUserd=0x%x off=0x%llx outside size=0x%llx; leaving USERD zero\n",
				    h_object, h_userd,
				    (unsigned long long)userd_offset,
				    (unsigned long long)e->size);
		return;
	}

	pa = e->base + userd_offset;
	if (e->address_space == GSPRM_MEM_AS_VIDMEM &&
	    pa + 0x90 > nv_vgpu_fb_emul_size(ctx->vgpu)) {
		pr_info_ratelimited("vgsp-rm: chan USERD client-alloc hObject=0x%x hUserd=0x%x pa=0x%llx beyond emulated FB (0x%llx); leaving USERD zero\n",
				    h_object, h_userd, (unsigned long long)pa,
				    (unsigned long long)nv_vgpu_fb_emul_size(ctx->vgpu));
		return;
	}

	desc->userd_pa = pa;
	desc->userd_as = e->address_space == GSPRM_MEM_AS_VIDMEM ? 2 : 1;
	nv_vgpu_info(ctx->vgpu,
		     "vgsp-rm: chan USERD client-alloc hObject=0x%x hUserd=0x%x class=0x%x base=0x%llx off=0x%llx as=%u -> pa=0x%llx (memory-object table)\n",
		     h_object, h_userd, e->class_id,
		     (unsigned long long)e->base,
		     (unsigned long long)userd_offset,
		     desc->userd_as, (unsigned long long)pa);
}

/*
 * CUDA/UVM channels attach to their TSG's address space: UVM allocates the
 * channel with hVASpace == NV01_NULL_OBJECT ("If zero then it will attach to
 * the TSG address space", nv_gpu_ops.c) while its TSG (class 0xa06c,
 * NV_CHANNEL_GROUP_ALLOCATION_PARAMETERS) carries the real hVASpace. Without
 * this association the progress service cannot use the channel's own page
 * tables and resolves its push VAs through the global VA-keyed pin/window
 * table, which conflates every client whose RM window sits at 0x120000000:
 * a UVM CAF channel then reads a zero page for a page-table push and the
 * inline PTE copy that initializes its page tree never runs.
 */
#define GSPRM_TSG_VAS_MAX	128
struct gsp_rm_tsg_vas {
	struct nv_vgpu_device *vgpu;
	u32 h_client;
	u32 h_tsg;
	u32 h_vaspace;
	/* r33: NV2080_ENGINE_TYPE_* the channel group runs on (@12). */
	u32 engine_type;
};
static DEFINE_SPINLOCK(gsp_rm_vas_tab_lock);
static struct gsp_rm_tsg_vas gsp_rm_tsg_vas_tab[GSPRM_TSG_VAS_MAX];
static u32 gsp_rm_tsg_vas_next;

static void gsp_rm_tsg_vas_note(struct nv_vgpu_device *vgpu, u32 h_client,
				u32 h_tsg, u32 h_vaspace, u32 engine_type)
{
	unsigned long flags;
	int free_slot = -1;
	u32 i;

	if (!h_tsg || (!h_vaspace && !engine_type))
		return;
	spin_lock_irqsave(&gsp_rm_vas_tab_lock, flags);
	for (i = 0; i < GSPRM_TSG_VAS_MAX; i++) {
		if (!gsp_rm_tsg_vas_tab[i].vgpu && free_slot < 0)
			free_slot = (int)i;
		if (gsp_rm_tsg_vas_tab[i].vgpu == vgpu &&
		    gsp_rm_tsg_vas_tab[i].h_client == h_client &&
		    gsp_rm_tsg_vas_tab[i].h_tsg == h_tsg) {
			if (h_vaspace)
				gsp_rm_tsg_vas_tab[i].h_vaspace = h_vaspace;
			if (engine_type)
				gsp_rm_tsg_vas_tab[i].engine_type =
					engine_type;
			spin_unlock_irqrestore(&gsp_rm_vas_tab_lock, flags);
			return;
		}
	}
	i = free_slot >= 0 ? (u32)free_slot :
		(gsp_rm_tsg_vas_next++ % GSPRM_TSG_VAS_MAX);
	gsp_rm_tsg_vas_tab[i].vgpu = vgpu;
	gsp_rm_tsg_vas_tab[i].h_client = h_client;
	gsp_rm_tsg_vas_tab[i].h_tsg = h_tsg;
	gsp_rm_tsg_vas_tab[i].h_vaspace = h_vaspace;
	gsp_rm_tsg_vas_tab[i].engine_type = engine_type;
	spin_unlock_irqrestore(&gsp_rm_vas_tab_lock, flags);
}

static u32 gsp_rm_tsg_vas_lookup(struct nv_vgpu_device *vgpu, u32 h_client,
				 u32 h_tsg)
{
	unsigned long flags;
	u32 i, ret = 0;

	spin_lock_irqsave(&gsp_rm_vas_tab_lock, flags);
	for (i = 0; i < GSPRM_TSG_VAS_MAX; i++) {
		if (gsp_rm_tsg_vas_tab[i].vgpu == vgpu &&
		    gsp_rm_tsg_vas_tab[i].h_client == h_client &&
		    gsp_rm_tsg_vas_tab[i].h_tsg == h_tsg) {
			ret = gsp_rm_tsg_vas_tab[i].h_vaspace;
			break;
		}
	}
	spin_unlock_irqrestore(&gsp_rm_vas_tab_lock, flags);
	return ret;
}

/*
 * r33: the engine type a channel group runs on. A TSG-parented channel
 * passes engineType == NV2080_ENGINE_TYPE_NULL (0) and inherits the engine
 * from its channel group, exactly like hVASpace above. The CUDA/UVM client's
 * channel-pool channels (class 0xc46f, hParent = the class-0xa06c COPY TSG)
 * carry engineType 0 while their TSG carries COPY0..COPY3; without this
 * lookup the progress service classified them as GR channels, so their CE
 * pushes were driven as GR work. r32b/r33a proved the client DOES submit
 * (ring entry0 -> a CE method stream), so the r31 "no submission" reading was
 * a wrong-ring artifact; the inheritance is gated to the channel-pool GPFIFO
 * window below.
 */
static u32 gsp_rm_tsg_engine_lookup(struct nv_vgpu_device *vgpu, u32 h_client,
				    u32 h_tsg)
{
	unsigned long flags;
	u32 i, ret = 0;

	spin_lock_irqsave(&gsp_rm_vas_tab_lock, flags);
	for (i = 0; i < GSPRM_TSG_VAS_MAX; i++) {
		if (gsp_rm_tsg_vas_tab[i].vgpu == vgpu &&
		    gsp_rm_tsg_vas_tab[i].h_client == h_client &&
		    gsp_rm_tsg_vas_tab[i].h_tsg == h_tsg) {
			ret = gsp_rm_tsg_vas_tab[i].engine_type;
			break;
		}
	}
	spin_unlock_irqrestore(&gsp_rm_vas_tab_lock, flags);
	return ret;
}

static void gsp_rm_tsg_vas_retire(struct nv_vgpu_device *vgpu, u32 h_client,
				  u32 h_object)
{
	unsigned long flags;
	u32 i;

	spin_lock_irqsave(&gsp_rm_vas_tab_lock, flags);
	for (i = 0; i < GSPRM_TSG_VAS_MAX; i++) {
		if (gsp_rm_tsg_vas_tab[i].vgpu == vgpu &&
		    gsp_rm_tsg_vas_tab[i].h_client == h_client &&
		    gsp_rm_tsg_vas_tab[i].h_tsg == h_object)
			memset(&gsp_rm_tsg_vas_tab[i], 0,
			       sizeof(gsp_rm_tsg_vas_tab[i]));
	}
	spin_unlock_irqrestore(&gsp_rm_vas_tab_lock, flags);
}

/*
 * r25 (CUDA DEVICE): the CUDA/UVM kernel-RM GR channels carry their address
 * space in the CONTEXT SHARE, not in the channel or the TSG. Live 570.144
 * shape (r23 CUDA probe): the channel (class 0xc46f) has hVASpace == 0 and
 * hContextShare == 0x5c000013; the context share (class 0x9067,
 * NV_CTXSHARE_ALLOCATION_PARAMETERS) has hVASpace == 0x5c000007; the TSG
 * (class 0xa06c) also has hVASpace == 0. Without this association the channel
 * registers with vas=0x0 vas_known=0, the progress service cannot resolve its
 * ring/userd through the client's own page tables, and the CUDA context setup
 * never reaches the kernel launch (no DEVICE line). Record the context
 * share's VAS so the hVASpace==0 channel inheritance below can use it.
 */
#define GSPRM_CTXSHARE_VAS_MAX	128
struct gsp_rm_ctxshare_vas {
	struct nv_vgpu_device *vgpu;
	u32 h_client;
	u32 h_ctxshare;
	u32 h_vaspace;
	u32 subctx_id;
};
static struct gsp_rm_ctxshare_vas gsp_rm_ctxshare_vas_tab[GSPRM_CTXSHARE_VAS_MAX];
static u32 gsp_rm_ctxshare_vas_next;

static void gsp_rm_ctxshare_vas_note(struct nv_vgpu_device *vgpu, u32 h_client,
				     u32 h_ctxshare, u32 h_vaspace,
				     u32 subctx_id)
{
	unsigned long flags;
	int free_slot = -1;
	u32 i;

	if (!h_ctxshare || !h_vaspace)
		return;
	spin_lock_irqsave(&gsp_rm_vas_tab_lock, flags);
	for (i = 0; i < GSPRM_CTXSHARE_VAS_MAX; i++) {
		if (!gsp_rm_ctxshare_vas_tab[i].vgpu && free_slot < 0)
			free_slot = (int)i;
		if (gsp_rm_ctxshare_vas_tab[i].vgpu == vgpu &&
		    gsp_rm_ctxshare_vas_tab[i].h_client == h_client &&
		    gsp_rm_ctxshare_vas_tab[i].h_ctxshare == h_ctxshare) {
			gsp_rm_ctxshare_vas_tab[i].h_vaspace = h_vaspace;
			gsp_rm_ctxshare_vas_tab[i].subctx_id = subctx_id;
			spin_unlock_irqrestore(&gsp_rm_vas_tab_lock, flags);
			return;
		}
	}
	i = free_slot >= 0 ? (u32)free_slot :
		(gsp_rm_ctxshare_vas_next++ % GSPRM_CTXSHARE_VAS_MAX);
	gsp_rm_ctxshare_vas_tab[i].vgpu = vgpu;
	gsp_rm_ctxshare_vas_tab[i].h_client = h_client;
	gsp_rm_ctxshare_vas_tab[i].h_ctxshare = h_ctxshare;
	gsp_rm_ctxshare_vas_tab[i].h_vaspace = h_vaspace;
	gsp_rm_ctxshare_vas_tab[i].subctx_id = subctx_id;
	spin_unlock_irqrestore(&gsp_rm_vas_tab_lock, flags);
}

static u32 gsp_rm_ctxshare_vas_lookup(struct nv_vgpu_device *vgpu, u32 h_client,
				      u32 h_ctxshare)
{
	unsigned long flags;
	u32 i, ret = 0;

	spin_lock_irqsave(&gsp_rm_vas_tab_lock, flags);
	for (i = 0; i < GSPRM_CTXSHARE_VAS_MAX; i++) {
		if (gsp_rm_ctxshare_vas_tab[i].vgpu == vgpu &&
		    gsp_rm_ctxshare_vas_tab[i].h_client == h_client &&
		    gsp_rm_ctxshare_vas_tab[i].h_ctxshare == h_ctxshare) {
			ret = gsp_rm_ctxshare_vas_tab[i].h_vaspace;
			break;
		}
	}
	spin_unlock_irqrestore(&gsp_rm_vas_tab_lock, flags);
	return ret;
}

static u32 gsp_rm_ctxshare_subctx(struct nv_vgpu_device *vgpu, u32 h_client,
				  u32 h_ctxshare)
{
	unsigned long flags;
	u32 i, ret = 0;

	if (!h_ctxshare)
		return 0;
	spin_lock_irqsave(&gsp_rm_vas_tab_lock, flags);
	for (i = 0; i < GSPRM_CTXSHARE_VAS_MAX; i++) {
		if (gsp_rm_ctxshare_vas_tab[i].vgpu == vgpu &&
		    gsp_rm_ctxshare_vas_tab[i].h_client == h_client &&
		    gsp_rm_ctxshare_vas_tab[i].h_ctxshare == h_ctxshare) {
			ret = gsp_rm_ctxshare_vas_tab[i].subctx_id;
			break;
		}
	}
	spin_unlock_irqrestore(&gsp_rm_vas_tab_lock, flags);
	return ret;
}

static void gsp_rm_ctxshare_vas_retire(struct nv_vgpu_device *vgpu,
				       u32 h_client, u32 h_object)
{
	unsigned long flags;
	u32 i;

	spin_lock_irqsave(&gsp_rm_vas_tab_lock, flags);
	for (i = 0; i < GSPRM_CTXSHARE_VAS_MAX; i++) {
		if (gsp_rm_ctxshare_vas_tab[i].vgpu == vgpu &&
		    gsp_rm_ctxshare_vas_tab[i].h_client == h_client &&
		    gsp_rm_ctxshare_vas_tab[i].h_ctxshare == h_object)
			memset(&gsp_rm_ctxshare_vas_tab[i], 0,
			       sizeof(gsp_rm_ctxshare_vas_tab[i]));
	}
	spin_unlock_irqrestore(&gsp_rm_vas_tab_lock, flags);
}

static void gsp_rm_vas_tab_cleanup_vgpu(struct nv_vgpu_device *vgpu)
{
	unsigned long flags;
	u32 i;

	if (!vgpu)
		return;
	spin_lock_irqsave(&gsp_rm_vas_tab_lock, flags);
	for (i = 0; i < GSPRM_TSG_VAS_MAX; i++) {
		if (gsp_rm_tsg_vas_tab[i].vgpu == vgpu)
			memset(&gsp_rm_tsg_vas_tab[i], 0,
			       sizeof(gsp_rm_tsg_vas_tab[i]));
	}
	for (i = 0; i < GSPRM_CTXSHARE_VAS_MAX; i++) {
		if (gsp_rm_ctxshare_vas_tab[i].vgpu == vgpu)
			memset(&gsp_rm_ctxshare_vas_tab[i], 0,
			       sizeof(gsp_rm_ctxshare_vas_tab[i]));
	}
	spin_unlock_irqrestore(&gsp_rm_vas_tab_lock, flags);
}

/*
 * r82: the nvPush library allocates its NvNotification block as a separate
 * NV01_MEMORY_SYSTEM (class 0x3e) object and maps it into the GPU VAS; it
 * is NOT the channel's errorNotifierMem. Hand the service the recent
 * class-0x3e pages for this client (the notifier alloc precedes the channel
 * alloc). The service only completes an armed 0x8000 slot in one of these
 * pages, so this is an RM-derived candidate list, not a guess.
 */
static void gsp_rm_note_notifier_candidates(struct gsp_rm_emu *rm,
					    u32 h_client,
					    struct sema_channel_desc *desc)
{
	u32 i;

	desc->notifier_cand_n = 0;
	for (i = rm->mem_objects_n; i-- > 0 && desc->notifier_cand_n < 4; ) {
		struct gsp_rm_mem_object *e = &rm->mem_objects[i];

		if (!e->valid || e->h_client != h_client ||
		    e->class_id != 0x3e || !e->base ||
		    e->size < 0x100 || e->size > 0x4000)
			continue;
		desc->notifier_cand_pa[desc->notifier_cand_n] = e->base;
		desc->notifier_cand_size[desc->notifier_cand_n] =
			(u32)e->size;
		desc->notifier_cand_n++;
	}
	if (desc->notifier_cand_n && rm->mem_object_logs < 64) {
		rm->mem_object_logs++;
		pr_info("vgsp-rm: notifier candidates hClient=0x%x n=%u base=0x%llx/0x%x base=0x%llx/0x%x base=0x%llx/0x%x base=0x%llx/0x%x\n",
			h_client, desc->notifier_cand_n,
			desc->notifier_cand_pa[0], desc->notifier_cand_size[0],
			desc->notifier_cand_pa[1], desc->notifier_cand_size[1],
			desc->notifier_cand_pa[2], desc->notifier_cand_size[2],
			desc->notifier_cand_pa[3], desc->notifier_cand_size[3]);
	} else if (!desc->notifier_cand_n && rm->mem_object_logs < 64) {
		u32 shown = 0, n3e = 0;

		/*
		 * r84 diag: the r83 candidate scan found nothing on the DDX
		 * boot. Name the class-0x3e objects the table does hold (and
		 * their hClient/size) so the next live run can tell "not an
		 * RM 0x3e allocation" from "filtered by the size window"
		 * without guessing. Bounded by the shared log budget.
		 */
		rm->mem_object_logs++;
		for (i = 0; i < rm->mem_objects_n && shown < 4; i++) {
			struct gsp_rm_mem_object *e = &rm->mem_objects[i];

			if (!e->valid || e->class_id != 0x3e)
				continue;
			n3e++;
			if (e->h_client != h_client)
				continue;
			pr_info("vgsp-rm: notifier cand-miss hClient=0x%x hObject=0x%x base=0x%llx size=0x%llx (class-0x3e, size window 0x100..0x4000)\n",
				h_client, e->h_object, e->base, e->size);
			shown++;
		}
		pr_info("vgsp-rm: notifier cand-none hClient=0x%x n3e=%u shown=%u (notifier scan will use the registered notifier_pa)\n",
			h_client, n3e, shown);
	}
}

static void gsp_rm_register_channel(struct gsp_emu_context *ctx, u32 h_client,
				    u32 h_parent,
				    u32 h_object, u32 class_id,
				    const u8 *params, u32 params_size)
{
	struct sema_channel_desc desc;
	u64 userd_wire_base = 0;

	/*
	 * eng40: a (re-)registration gives this channel a fresh engine
	 * context; the MME program it may have held is gone, so invalidate
	 * the per-channel pack-completion state (no-op unless the
	 * pack_keep_gen + golden_force knobs are on).
	 */
	gsp_phys_gr_mme_chan_ctx_reset(h_object);

	/*
	 * CONT.405: name the registration attempt for the direct-GL client's
	 * channel families. A "beef"/"bfef" handle that appears more than
	 * once is the client's alloc -> setup -> free -> retry loop; the
	 * matching beef step trace in gsp_rm_handle_rm_control names the
	 * last control it issued before the retry. Bounded.
	 */
	if (((h_object & 0xffff0000u) == 0xbeef0000u ||
	     (h_object & 0xffffff00u) == 0xbfef0000u)) {
		static u32 beef_reg_log;

		if (beef_reg_log < 64) {
			beef_reg_log++;
			nv_vgpu_info(ctx->vgpu,
				     "vgsp-rm: beef chan register #%u h=0x%x (setup step: alloc_channel params=%u; next client step is BIND/GPFIFO_SCHEDULE, then its first kick)",
				     beef_reg_log, h_object, params_size);
		}
	}

	/*
	 * OpenRM 610+ inserted a 4-byte field at offset 32 (between hVASpace and
	 * hUserdMemory[8]), growing NV_CHANNEL_ALLOC_PARAMS from 368 to 376 bytes:
	 *   hUserdMemory shifts +4 (32 -> 36);
	 *   userdOffset and all subsequent fields shift +8 (64 -> 72, ..., 296 -> 304).
	 */
	const u32 sh = (params_size >= 376u) ? 8u : 0u;
	const u32 hu_sh = (params_size >= 376u) ? 4u : 0u;

	if (params_size < GSPRM_CHAN_NOTIFIER_MEM + sh + 8) {
		pr_info("vgsp-rm: channel alloc hObject=0x%x params_size=%u too short (< %u); NOT registered\n",
			h_object, params_size, GSPRM_CHAN_NOTIFIER_MEM + sh + 8);
		return;
	}

	memset(&desc, 0, sizeof(desc));
	desc.vgpu = ctx->vgpu;
	desc.h_object = h_object;
	desc.h_client = h_client;
	desc.ch_class = class_id;
	/* r82: class-0x3e pages are the nvPush notifier-block candidates. */
	gsp_rm_note_notifier_candidates(ctx->rm_emu, h_client, &desc);
	memcpy(&desc.gpfifo_va, params + GSPRM_CHAN_GPFIFO_OFFSET, 8);
	memcpy(&desc.gpfifo_entries, params + GSPRM_CHAN_GPFIFO_ENTRIES, 4);
	memcpy(&desc.engine_type, params + GSPRM_CHAN_ENGINE_TYPE + sh, 4);
	desc.raw_engine_type = desc.engine_type;
	if (h_parent &&
	    (gsp_rm_tsg_vas_lookup(ctx->vgpu, h_client, h_parent) ||
	     gsp_rm_tsg_engine_lookup(ctx->vgpu, h_client, h_parent))) {
		desc.h_tsg = h_parent;
		if (!desc.raw_engine_type)
			desc.raw_engine_type = gsp_rm_tsg_engine_lookup(
				ctx->vgpu, h_client, h_parent);
	}
	if (params_size >= 28)
		memcpy(&desc.h_ctxshare, params + 24, 4);
	if (params_size >= 24)
		memcpy(&desc.flags, params + 20, 4);
	desc.subctx_id = gsp_rm_ctxshare_subctx(ctx->vgpu, h_client,
						desc.h_ctxshare);
	if (params_size >= 248 + sh)
		memcpy(&desc.internal_flags, params + 244 + sh, 4);
	if (params_size >= 300 + sh)
		memcpy(&desc.process_id, params + 296 + sh, 4);
	/*
	 * The wire carries NV2080_ENGINE_TYPE_*: NULL = 0, GR0 (== GRAPHICS)
	 * = 1, COPY0 = 9, NVDEC0 = 0x13, ... The progress service's
	 * convention is "engine_type == 0 means the GR channel" (CUDA's
	 * kernel-RM GR channels arrive with engineType NULL), so an X/GL 3D
	 * channel - which carries the real NV2080_ENGINE_TYPE_GRAPHICS = 1 -
	 * was misclassified as a CE and its push never executed ("Failed to
	 * initialize DMA" in the X driver's pushbuffer NOP test). Normalize
	 * GR0..GR7 (1..8) to 0: the emulated device has a single GR and every
	 * other engine id is >= COPY0 (9), so this cannot capture a CE.
	 */
	if (desc.engine_type >= 1 && desc.engine_type <= 8)
		desc.engine_type = 0;
	/*
	 * r33 (CONT.602): a TSG-parented CHANNEL-POOL channel passes
	 * engineType == NULL (0) and inherits the engine from its channel
	 * group. Live r33a: the CUDA/UVM channels (class 0xc46f, hParent =
	 * the class-0xa06c COPY TSG) register gpfifo 0x200200000 + 0x3000*rank
	 * with engineType 0 and submit CE method streams (ring entry0 ->
	 * push 0x200400000). Inherit only a real copy-engine id (>= 9) and
	 * only for the channel-pool GPFIFO window, so the X/DDX/UVM family
	 * keeps its historical classification.
	 */
	if (!desc.engine_type && h_parent &&
	    desc.gpfifo_va >= 0x200000000ULL &&
	    desc.gpfifo_va < 0x300000000ULL) {
		u32 tsg_engine = gsp_rm_tsg_engine_lookup(ctx->vgpu, h_client,
							  h_parent);

		if (tsg_engine >= 9) {
			static u32 eng_inherit_log;

			desc.engine_type = tsg_engine;
			if (eng_inherit_log < 32) {
				eng_inherit_log++;
				pr_info("vgsp-rm: chan engine inherit hObject=0x%x tsg=0x%x engine=%u\n",
					h_object, h_parent, tsg_engine);
			}
		}
	}
	/*
	 * r835: the channel's own address space (NV_CHANNEL_ALLOC_PARAMS:
	 * hContextShare @24, hVASpace @28 - confirmed by this struct's own
	 * known offsets: engineType @128 = 32 + 8 handles + 8 subdevice
	 * handles + 8 u64 userd offsets). Two clients map different objects
	 * at overlapping VAs (everyone's RM window sits at 0x1200xxxxx), so
	 * the global VA-keyed translation maps conflate them: the X server's
	 * ring VA resolved through the GL client's page tables (walk-probe:
	 * vas h=0xcaf00005 answered 0x120090000 with a zero page) and its
	 * push stream decoded as empty, wedging X exactly like the RC
	 * watchdog's ring. The service resolves a channel's VAs through this
	 * VAS first.
	 */
	memcpy(&desc.h_vaspace, params + 28, 4);
	/*
	 * CUDA/UVM channels pass hVASpace == 0 (attach to the TSG's address
	 * space, nv_gpu_ops.c). The TSG alloc (class 0xa06c) carries the real
	 * handle; inherit it so the push read and the op executor resolve the
	 * channel's VAs through its own page tables instead of the VA-keyed
	 * global pin/window tables (which conflate the clients sharing the
	 * 0x120000000 UVM/RM window).
	 */
	if (!desc.h_vaspace && h_parent) {
		u32 h_vas = gsp_rm_tsg_vas_lookup(ctx->vgpu, h_client,
						  h_parent);

		if (h_vas)
			desc.h_vaspace = h_vas;
	}
	/*
	 * r25: the CUDA/UVM kernel-RM GR channels carry the address space in
	 * the context share (class 0x9067), not in the channel or the TSG
	 * (both hVASpace == 0 in the live 570.144 shape). Inherit it so the
	 * progress service resolves the channel's ring/userd through the
	 * client's own page tables instead of the global VA-keyed tables.
	 */
	if (!desc.h_vaspace && params_size >= 28) {
		u32 h_ctxshare = 0;

		memcpy(&h_ctxshare, params + 24, 4);
		if (h_ctxshare) {
			u32 h_vas = gsp_rm_ctxshare_vas_lookup(ctx->vgpu,
							       h_client,
							       h_ctxshare);

			if (h_vas)
				desc.h_vaspace = h_vas;
		}
	}
	if (ctx->vgpu && ctx->vgpu->is_wddm_guest) {
		if (desc.h_vaspace == 0xff000850u ||
		    (!desc.h_vaspace && h_client))
			desc.h_vaspace = h_client ^ 0xff000850u;
	} else if (!desc.h_vaspace && h_client) {
		/*
		 * Kernel CeUtils channels (hObject=0x2) pass hVASpace=0 to
		 * attach to their client's own 0xb (R620+) or 0xc (R570/R580)
		 * VAS; bind the per-client keyed handle so PMA objScrubber and
		 * kmemmgr pCeUtils never walk each other's PDB.
		 *
		 * Use the handle this client registered. The keys can
		 * collide: (h ^ 0xb) of client h is (h' ^ 0xc) of client
		 * h' = h ^ 7, so on R570 kmemmgr's channel 0xc1e00014 got PMA
		 * 0xc1e00013's VAS, its self-test copy never ran, and the
		 * guest's RM init timed out. Without a record, probe the
		 * keys but skip one that another client registered.
		 */
		u32 h_kvas = gsp_rm_kern_vas_lookup(ctx->rm_emu, h_client);
		u32 kb = h_client ^ 0xbu, kc = h_client ^ 0xcu;

		if (h_kvas)
			desc.h_vaspace = h_client ^ h_kvas;
		else if (!gsp_rm_kern_vas_foreign(ctx->rm_emu, h_client, kb) &&
			 gsp_sema_service_vaspace_known_vgpu(ctx->vgpu, kb))
			desc.h_vaspace = kb;
		else if (!gsp_rm_kern_vas_foreign(ctx->rm_emu, h_client, kc) &&
			 gsp_sema_service_vaspace_known_vgpu(ctx->vgpu, kc))
			desc.h_vaspace = kc;
	} else if (h_client &&
		   (desc.h_vaspace == 0xbu || desc.h_vaspace == 0xcu)) {
		desc.h_vaspace = h_client ^ desc.h_vaspace;
	}
	/*
	 * GA10x: copy and video channels may live in their device's default VAS.
	 * The kernel's CeUtils channels, libnvidia-encode and libnvcuvid do this.
	 */
	if (!desc.h_vaspace && !desc.h_tsg &&
	    ((desc.raw_engine_type >= 9u && desc.raw_engine_type <= 13u) ||
	     gsp_phys_hw_video_child(desc.raw_engine_type))) {
		struct gsp_rm_dev_vas *d =
			gsp_rm_dev_vas_find(ctx->rm_emu, h_client, h_parent);

		if (d && d->pdb) {
			struct sema_vaspace_desc vdesc = {
				.vgpu = ctx->vgpu,
				.h_vaspace = gsp_rm_dev_vas_key(ctx->rm_emu, d),
				.pdb = d->pdb,
				.num_entries = d->entries,
				.b_vidmem = d->vidmem,
				.verified = true,
			};

			desc.h_vaspace = vdesc.h_vaspace;
			desc.device_vas = true;
			gsp_sema_service_vaspace_add(&vdesc);
			gsp_phys_verbatim_vas_note(ctx->vgpu, h_client,
						   vdesc.h_vaspace, vdesc.pdb,
						   vdesc.num_entries,
						   vdesc.b_vidmem);
			pr_info("vgsp-rm: chan hObject=0x%x client=0x%x uses device 0x%x default VAS key=0x%x pdb=0x%llx\n",
				h_object, h_client, h_parent, vdesc.h_vaspace,
				vdesc.pdb);
		}
	}
	memcpy(&desc.cid, params + GSPRM_CHAN_CID + sh, 4);
	memcpy(&desc.instance_pa, params + GSPRM_CHAN_INSTANCE_MEM + sh, 8);
	memcpy(&desc.userd_pa, params + GSPRM_CHAN_USERD_MEM + sh, 8);
	userd_wire_base = desc.userd_pa;
	memcpy(&desc.userd_as, params + GSPRM_CHAN_USERD_MEM + sh +
	       GSPRM_CHAN_MEM_APERTURE, 4);
	{
		u32 sd = 0;
		u64 uo = 0;
		u32 h_userd = 0;
		u32 flags = 0;
		bool userd_already_slotted;

		if (params_size >= 140 + sh)
			memcpy(&sd, params + 136 + sh, 4);
		sd = sd ? (u32)__builtin_ctz(sd) : 0;
		if (sd >= 8)
			sd = 0;
		if (params_size >= 32 + hu_sh + (sd + 1) * 4)
			memcpy(&h_userd, params + 32 + hu_sh + (u64)sd * 4, 4);
		if (params_size >= 64 + sh + (sd + 1) * 8)
			memcpy(&uo, params + 64 + sh + (u64)sd * 8, 8);

		/*
		 * When the guest driver builds NV_CHANNEL_ALLOC_PARAMS for
		 * user-allocated USERD (hUserdMemory[sd] != 0 or a non-zero
		 * userdOffset[sd], or a non-4K-aligned 512-byte slot such as
		 * 0x16fe00), userdMem.base is ALREADY resolved to the exact
		 * sub-memory physical address of this channel's 512-byte USERD
		 * slot (even when that slot happens to be 4K-aligned, e.g.
		 * multi-queue Vulkan/DXVK 0x1bf000 with userdOffset=0x7f000).
		 * Adding userdOffset[sd] and pg*0x1000 + idx*0x200 again
		 * double-offsets it to a dead address (e.g. 0x23f600) and
		 * stalls device creation.
		 * CUDA channel-pool allocations (gpfifo_va in [0x200000000,
		 * 0x300000000)) also pass their exact 4K-aligned USERD PA
		 * (ring + 0x2000) in userdMem.
		 * Keep RM-allocated 4K-aligned bases (hUserdMemory==0 and
		 * userdOffset==0, e.g. Xorg/RC watchdog) taking CONT.404.
		 */
		userd_already_slotted =
			(vgsp_arch_is_blackwell(ctx->vgpu->arch) &&
			 userd_wire_base != 0) ||
			(userd_wire_base != 0 &&
			 (h_userd != 0 ||
			  (userd_wire_base & 0xfffULL) != 0 ||
			  uo != 0)) ||
			(userd_wire_base != 0 &&
			 desc.gpfifo_va >= 0x200000000ULL &&
			 desc.gpfifo_va < 0x300000000ULL);

		if (uo && !userd_already_slotted)
			desc.userd_pa += uo;
		/*
		 * CONT.402: NVOS04_FLAGS_CHANNEL_USERD_INDEX_VALUE (bits 10:8)
		 * and USERD_INDEX_PAGE_VALUE (bits 20:12) select the 0x200
		 * control block inside the declared userdMem page. Logged so
		 * the block offset can be validated before it is applied.
		 *
		 * CONT.404: apply it. The kernel driver sets idx = ChID % 8 and
		 * page = ChID / 8 (kernel_channel.c, IS_GSP_CLIENT path), so a
		 * channel whose ChID is nonzero has its GPGet/GPPut 0x200-aligned
		 * block somewhere inside the declared userdMem. Reading base+0
		 * made the guest's GP_PUT advances invisible - X's channel got
		 * ChID=3 in r1697 and timed out in "Failed to initialize DMA"
		 * with the host watching fill at the wrong block.
		 */
		if (params_size >= 24) {
			u64 base = desc.userd_pa;
			u32 idx, pg;

			memcpy(&flags, params + 20, 4);
			idx = (flags >> 8) & 0x7;
			pg = (flags >> 12) & 0x1ff;
			if (!userd_already_slotted && (idx != 0 || pg != 0))
				desc.userd_pa += (u64)pg * 0x1000 +
						 (u64)idx * 0x200;
			pr_info("vgsp-rm: chan userd flags=0x%x idx=%u page=%u base=0x%llx block=0x%llx/%u hObject=0x%x%s\n",
				flags, idx, pg, base, desc.userd_pa,
				desc.userd_as, h_object,
				userd_already_slotted ? " (slotted)" : "");
		}
		/*
		 * CONT.438: a GSP-client kernel channel carries its USERD as
		 * hUserdMemory[subdev] (@32), not in the userdMem memdesc
		 * (@168): the wire memdesc base is zero while userdOffset[]
		 * may be nonzero. Do not let base 0 + offset/flags masquerade
		 * as a small PA - resolve the real memory object, or leave
		 * USERD zero (the service must never write a guessed block).
		 */
		if (userd_wire_base == 0) {
			u64 wire_pa = desc.userd_pa;
			u32 wire_as = desc.userd_as;
			u32 h_userd = 0;

			desc.userd_pa = 0;
			desc.userd_as = 0;
			if (params_size >=
				    GSPRM_CHAN_USERD_OFFSET + sh + (sd + 1) * 8 &&
			    params_size >=
				    GSPRM_CHAN_HUSERD_MEMORY + hu_sh +
				    (sd + 1) * 4) {
				memcpy(&h_userd,
				       params + GSPRM_CHAN_HUSERD_MEMORY + hu_sh +
				       (u64)sd * 4, 4);
				if (h_userd)
					gsp_rm_resolve_channel_userd(ctx,
								     &desc,
								     h_client,
								     h_object,
								     h_userd,
								     uo);
			}
			/*
			 * CONT.438b: the X/GLX kernel channel needs its
			 * wire-derived block until the client memory-object
			 * table can name the real USERD.  c24 (V30) cleared
			 * it and X failed "Failed to initialize DMA"/
			 * "Failed to allocate push buffer"; c23 (V28) used
			 * base 0 + userdOffset and X started.  Keep the old
			 * value as a fallback, but only when it is a real
			 * 4K-backed offset (the resolver still wins when it
			 * has a verified memory object).
			 */
			if (!desc.userd_pa && wire_pa) {
				desc.userd_pa = wire_pa;
				desc.userd_as = wire_as;
				pr_info_ratelimited("vgsp-rm: chan USERD hObject=0x%x hUserd=0x%x unresolved; fallback to wire base+offset=0x%llx as=%u (no guessed table PA)\n",
						    h_object, h_userd,
						    wire_pa, wire_as);
			}
		}
	}
	memcpy(&desc.notifier_pa, params + GSPRM_CHAN_NOTIFIER_MEM + sh, 8);
	memcpy(&desc.notifier_as, params + GSPRM_CHAN_NOTIFIER_MEM + sh +
	       GSPRM_CHAN_MEM_APERTURE, 4);

	{
		static u32 md_log;
		u64 inst_b = 0, ramfc_b = 0;
		u32 inst_sz = 0, ramfc_sz = 0;
		u32 inst_as = 0, ramfc_as = 0;
		u32 g0 = 0, p0 = 0;

		if (md_log < 32) {
			md_log++;
			memcpy(&inst_b, params + GSPRM_CHAN_INSTANCE_MEM + sh, 8);
			memcpy(&inst_sz, params + GSPRM_CHAN_INSTANCE_MEM + sh + 8, 4);
			memcpy(&inst_as, params + GSPRM_CHAN_INSTANCE_MEM + sh +
			       GSPRM_CHAN_MEM_APERTURE, 4);
			memcpy(&ramfc_b, params + 192 + sh, 8);
			memcpy(&ramfc_sz, params + 200 + sh, 4);
			memcpy(&ramfc_as, params + 192 + sh +
			       GSPRM_CHAN_MEM_APERTURE, 4);
			if (desc.userd_as == 2 && ctx->vgpu &&
			    ctx->vgpu->bars[1].vaddr &&
			    desc.userd_pa + 0x90 <=
				    nv_vgpu_fb_emul_size(ctx->vgpu)) {
				memcpy(&g0, ctx->vgpu->bars[1].vaddr +
				       desc.userd_pa + 0x88, 4);
				memcpy(&p0, ctx->vgpu->bars[1].vaddr +
				       desc.userd_pa + 0x8c, 4);
			}
			pr_info("vgsp-rm: chan mds hObject=0x%x inst=0x%llx/%u/%u userd=0x%llx/%u ramfc=0x%llx/%u/%u notif=0x%llx/%u getput=%08x/%08x\n",
				h_object, inst_b, inst_sz, inst_as,
				desc.userd_pa, desc.userd_as,
				ramfc_b, ramfc_sz, ramfc_as,
				desc.notifier_pa, desc.notifier_as, g0, p0);
		}
	}

	/*
	 * SESSION 153-CONTINUED-15 (draw attribution): every channel-class
	 * allocation is named with its wire shape before registration, so a
	 * channel the service silently refuses (gpfifo VA 0 / entries < 2)
	 * cannot hide behind an absent "registered" line. Bounded.
	 */
	{
		static u32 chan_alloc_log;

		if (chan_alloc_log < 32) {
			chan_alloc_log++;
			pr_info("vgsp-rm: chan alloc hObject=0x%x gpfifo=0x%llx ent=%u eng=%u vas=0x%x cid=%u userd=0x%llx/%u notif=0x%llx/%u\n",
				h_object, desc.gpfifo_va, desc.gpfifo_entries,
				desc.engine_type, desc.h_vaspace, desc.cid,
				desc.userd_pa, desc.userd_as,
				desc.notifier_pa, desc.notifier_as);
		}
	}
	/*
	 * SESSION 153-CONTINUED-38: name the per-subdevice userdOffset (the
	 * kernel channels' control page may sit inside the declared userdMem
	 * at a nonzero offset; the service currently assumes address+0).
	 * Bounded.
	 */
	{
		static u32 uo_log;

		if (uo_log < 8 && params_size >= 80 + sh) {
			u64 uo0 = 0;
			u32 sd = 0;

			memcpy(&uo0, params + 64 + sh, 8);
			if (params_size >= 140 + sh)
				memcpy(&sd, params + 136 + sh, 4);
			uo_log++;
			pr_info("vgsp-rm: chan userdOff[0]=0x%llx subDevId=0x%x hObject=0x%x (userd memdesc=0x%llx/%u)\n",
				uo0, sd, h_object, desc.userd_pa,
				desc.userd_as);
		}
	}
	/*
	 * Evaluate verbatim candidate exemption BEFORE registering in svc.chan[]
	 * so the software pump never races between ALLOC(0xc46f) and child alloc.
	 */
	gsp_phys_verbatim_pin_userd(desc.vgpu, desc.userd_pa, desc.userd_as);
	desc.lane_tracked = gsp_phys_verbatim_on_chan_alloc(&desc);
	gsp_sema_service_channel_add(&desc);
	/*
	 * r75c: every direct-GL client (beef = glcore kernel channel, bfef =
	 * GLX kick channel) must pass this allocation before it can submit the
	 * fence-bearing kick. Register the deterministic bring-up edge here:
	 * the service re-applies the held GL release and re-arms the RM event
	 * hint window, closing the skipped-section and late-waiter races.
	 */
	if (((h_object & 0xffff0000u) == 0xbeef0000u ||
	     (h_object & 0xffffff00u) == 0xbfef0000u) &&
	    !gsp_phys_verbatim_chan_exempt(ctx->vgpu, h_client, h_object))
		gsp_sema_service_gl_bringup(ctx->vgpu, h_object);
}

/*
 * CONT.406: GR class objects (TURING_A 0xc597 and TURING_COMPUTE_A 0xc5c0)
 * are allocated on a channel and the client frees them again when the next
 * step of its GR context setup fails. Keep the last few allocations so the
 * FREE side can name the object class and how long the client kept it: that
 * turns "the client freed the 3D object" into a measured keep time, and
 * separates "the alloc reply was rejected" (keep time ~0) from "the client
 * failed later and cleaned up" (keep time ~80 ms, the observed r1700 case).
 * All alloc/free RPC handling is serialized on the emulation thread, so the
 * table needs no lock. Bounded.
 */
#define GSPRM_GR3D_LOG_MAX	24
#define GSPRM_MAX_GROBJS	16

static struct {
	u32		h;
	u32		class_id;
	unsigned long	at;
} gsp_rm_grobjs[GSPRM_MAX_GROBJS];
static u32 gsp_rm_grobjs_next;

static void gsp_rm_grobj_note(u32 h, u32 class_id)
{
	u32 i;

	for (i = 0; i < GSPRM_MAX_GROBJS; i++) {
		if (gsp_rm_grobjs[i].h == h) {
			gsp_rm_grobjs[i].class_id = class_id;
			gsp_rm_grobjs[i].at = jiffies;
			return;
		}
	}
	i = gsp_rm_grobjs_next++ % GSPRM_MAX_GROBJS;
	gsp_rm_grobjs[i].h = h;
	gsp_rm_grobjs[i].class_id = class_id;
	gsp_rm_grobjs[i].at = jiffies;
}

static bool gsp_rm_grobj_retire(u32 h, u32 *class_id, unsigned long *at)
{
	u32 i;

	for (i = 0; i < GSPRM_MAX_GROBJS; i++) {
		if (gsp_rm_grobjs[i].h != h || !gsp_rm_grobjs[i].class_id)
			continue;
		*class_id = gsp_rm_grobjs[i].class_id;
		*at = gsp_rm_grobjs[i].at;
		gsp_rm_grobjs[i].class_id = 0;
		gsp_rm_grobjs[i].h = 0;
		return true;
	}
	return false;
}

static u32 gsp_rm_chan_obj_engine_for_class(u32 class_id, const u8 *params,
					    u32 params_size)
{
	switch (class_id) {
	case 0x902du: /* FERMI_TWOD_A */
	case 0xa040u: /* KEPLER_INLINE_TO_MEMORY_A */
	case 0xa140u: /* KEPLER_INLINE_TO_MEMORY_B */
	case 0xcd40u: /* BLACKWELL_INLINE_TO_MEMORY_A */
	case 0xc597u: /* TURING_A */
	case 0xc797u: /* AMPERE_B */
	case 0xc997u: /* ADA_A */
	case 0xcb97u: /* HOPPER_A */
	case 0xcd97u: /* BLACKWELL_A (GB202) */
	case 0xce97u: /* BLACKWELL_B (GB10B) */
	case 0xc5c0u: /* TURING_COMPUTE_A */
	case 0xc7c0u: /* AMPERE_COMPUTE_B */
	case 0xc9c0u: /* ADA_COMPUTE_A */
	case 0xcbc0u: /* HOPPER_COMPUTE_A */
	case 0xcdc0u: /* BLACKWELL_COMPUTE_A (GB202) */
	case 0xcec0u: /* BLACKWELL_COMPUTE_B (GB10B) */
		return TU104_RM_ENGINE_GR0;
	case 0xc5b5u: /* TURING_DMA_COPY_A */
	case 0xc6b5u: /* AMPERE_DMA_COPY_A */
	case 0xc7b5u: /* AMPERE_DMA_COPY_B */
	case 0xc8b5u: /* HOPPER_DMA_COPY_A */
	case 0xc9b5u: /* BLACKWELL_DMA_COPY_A */
	case 0xcab5u: /* BLACKWELL_DMA_COPY_B */
		if (params && params_size >= 8u) {
			u32 ver = 0, eng = 0;

			memcpy(&ver, params + 0, 4);
			memcpy(&eng, params + 4, 4);
			if (ver == 1u && eng != 0u)
				return eng;
		}
		return TU104_RM_ENGINE_CE0;
	case 0xc4b0u:
	case 0xc6b0u:
	case 0xc7b0u:
	case 0xc9b0u:
	case 0xcfb0u:
		return TU104_RM_ENGINE_NVDEC0;
	case 0xc4b7u:
	case 0xc7b7u:
	case 0xc9b7u:
	case 0xcfb7u:
		return TU104_RM_ENGINE_NVENC0;
	case 0xc4d1u:
	case 0xc9d1u:
	case 0xcfd1u:
		return TU104_RM_ENGINE_NVJPG0;
	case 0xc6fau:
	case 0xc7fau:
	case 0xc9fau:
	case 0xcffau:
		return 0x3eu; /* NV2080_ENGINE_TYPE_OFA */
	default:
		return 0u;
	}
}

static void gsp_rm_chan_obj_note(struct gsp_rm_emu *rm, u32 h_client,
				 u32 h_parent, u32 h_object, u32 class_id,
				 u32 engine_id)
{
	u32 i, slot = GSPRM_MAX_CHAN_OBJS;

	if (!rm || !h_object || !engine_id)
		return;
	for (i = 0; i < GSPRM_MAX_CHAN_OBJS; i++) {
		if (rm->chan_objs[i].valid &&
		    rm->chan_objs[i].h_client == h_client &&
		    rm->chan_objs[i].h_object == h_object) {
			slot = i;
			break;
		}
		if (!rm->chan_objs[i].valid && slot == GSPRM_MAX_CHAN_OBJS)
			slot = i;
	}
	if (slot == GSPRM_MAX_CHAN_OBJS)
		slot = rm->chan_objs_next++ % GSPRM_MAX_CHAN_OBJS;
	rm->chan_objs[slot].h_client = h_client;
	rm->chan_objs[slot].h_parent = h_parent;
	rm->chan_objs[slot].h_object = h_object;
	rm->chan_objs[slot].class_id = class_id;
	rm->chan_objs[slot].engine_id = engine_id;
	rm->chan_objs[slot].valid = true;
}

static const struct gsp_rm_chan_obj *gsp_rm_chan_obj_find(
	const struct gsp_rm_emu *rm, u32 h_client, u32 h_parent, u32 h_object)
{
	u32 i;

	if (!rm || !h_object)
		return NULL;
	for (i = 0; i < GSPRM_MAX_CHAN_OBJS; i++) {
		const struct gsp_rm_chan_obj *e = &rm->chan_objs[i];

		if (!e->valid || e->h_object != h_object)
			continue;
		if (h_client && e->h_client != h_client)
			continue;
		if (h_parent && e->h_parent && e->h_parent != h_parent)
			continue;
		return e;
	}
	return NULL;
}

static void gsp_rm_chan_obj_retire(struct gsp_rm_emu *rm, u32 h_root,
				   u32 h_obj_old)
{
	u32 i;

	if (!rm || !h_obj_old)
		return;
	for (i = 0; i < GSPRM_MAX_CHAN_OBJS; i++) {
		struct gsp_rm_chan_obj *e = &rm->chan_objs[i];

		if (!e->valid)
			continue;
		if ((h_obj_old == h_root && e->h_client == h_root) ||
		    (e->h_object == h_obj_old &&
		     (!h_root || e->h_client == h_root)) ||
		    (e->h_parent == h_obj_old &&
		     (!h_root || e->h_client == h_root)))
			e->valid = false;
	}
}

/*
 * GSP_RM_ALLOC (103) - rpc_gsp_rm_alloc_v03_00 (32 byte header) followed by
 * the class-specific allocation parameters.
 *
 * The reply MUST echo the request payload back: the client copies the reply
 * params over the caller's params buffer using the class-expected size (not
 * the size the caller reserved), so replying with zeroed params smashes
 * whatever sits above the caller's params buffer. The alloc params are
 * in/out for the classes we do not model in detail, so echoing the input is
 * both the safe and the correct "unchanged" answer. status (offset 16) is
 * the only field we deliberately rewrite (to NV_OK).
 *
 * NOTE: the RPC header 'length' only counts the fixed struct size, so it
 * must NOT be used to bound the params - read the paramsSize field from the
 * alloc header instead (see handoff PART 6).
 */
static void gsp_rm_handle_rm_alloc(struct gsp_emu_context *ctx,
				   const u8 *elem, u32 sequence)
{
	struct gsp_rm_emu *rm = ctx->rm_emu;
	const u8 *p = elem + gsp_rm_elem_hdr_size(rm) +
		      sizeof(struct gsprm_rpc_header);
	const u8 *params = p + GSPRM_ALLOC_HDR_SIZE;
	u32 hc = 0, hp = 0, ho = 0, class_id = 0;
	u32 params_size = 0, flags = 0;
	u32 echo_len, reply_len;
	u32 rpc_res = 0;
	u8 *reply;

	memcpy(&hc, p + 0, 4);
	memcpy(&hp, p + 4, 4);
	memcpy(&ho, p + 8, 4);
	memcpy(&class_id, p + 12, 4);
	memcpy(&params_size, p + 20, 4);
	memcpy(&flags, p + 24, 4);

	if (ctx->vgpu && ctx->vgpu->is_gb10b &&
	    (class_id == 0x90f1 || class_id == 0xa06c || class_id == 0x9067 ||
	     class_id == 0xca6f || class_id == 0xc96f ||
	     class_id == 0xce97 || class_id == 0xcec0 || class_id == 0x902d)) {
		static u32 gb10b_alloc_log;

		if (gb10b_alloc_log < 40) {
			gb10b_alloc_log++;
			nv_vgpu_info(ctx->vgpu,
				     "vgsp-gb10b-alloc #%u: cls=0x%x hc=0x%x hp=0x%x ho=0x%x sz=%u p[0..48]=%*phN",
				     gb10b_alloc_log, class_id, hc, hp, ho,
				     params_size,
				     (int)min_t(u32, params_size, 48u), params);
			if (class_id == 0xca6f && params_size >= 360 && ho == 0xbaba0045u) {
				u32 off;

				for (off = 0; off < params_size; off += 64) {
					u32 n = min_t(u32, params_size - off, 64u);

					nv_vgpu_info(ctx->vgpu,
						     "vgsp-gb10b-goldch [%3u..%3u]=%*phN",
						     off, off + n, (int)n, params + off);
				}
			}
			if (class_id == 0xca6f && params_size >= 360) {
				u32 eng = 0, ifl = 0, hcs = 0, hvas = 0, gpe = 0, cfl = 0;
				u64 gpo = 0;

				memcpy(&gpo, params + 8, 8);
				memcpy(&gpe, params + 16, 4);
				memcpy(&cfl, params + 20, 4);
				memcpy(&hcs, params + 24, 4);
				memcpy(&hvas, params + 28, 4);
				memcpy(&eng, params + 136, 4);
				memcpy(&ifl, params + 252, 4);
				nv_vgpu_info(ctx->vgpu,
					     "vgsp-gb10b-alloc   0xca6f: gpOff=0x%llx ent=%u flags=0x%x hCtx=0x%x hVas=0x%x eng=%u iflags=0x%x inst=%*phN",
					     gpo, gpe, cfl, hcs, hvas, eng, ifl,
					     24, params + 152);
			}
		}
	}

	if (gsp_sema_dbg)
		nv_vgpu_info(ctx->vgpu,
			     "vgsp-rm: GSP_RM_ALLOC class=0x%x paramsSize=%u flags=0x%x hClient=0x%x hParent=0x%x hObject=0x%x",
			     class_id, params_size, flags, hc, hp, ho);

	if (vgsp_is_host_client(ctx->vgpu) &&
	    vgsp_host_disp_is_display_class(class_id) &&
	    vgsp_host_disp_forward_alloc(ctx, hc, hp, ho, class_id, params,
					 params_size, flags, sequence))
		return;

	/*
	 * CONT.405: same bounded step trace as gsp_rm_handle_rm_control, for
	 * the direct-GL client's object allocations. Channel classes get a
	 * retry counter per handle so the alloc/free loop is visible without
	 * gsp_sema_dbg.
	 */
	{
		bool beef = (hc >= 0xc1d00010u && hc <= 0xc1d0002fu) ||
			    (ho & 0xffff0000u) == 0xbeef0000u ||
			    (ho & 0xffffff00u) == 0xbfef0000u;

		if (beef) {
			static u32 beef_alloc_log;

			if (beef_alloc_log < 128) {
				beef_alloc_log++;
				nv_vgpu_info(ctx->vgpu,
					     "vgsp-rm: beef alloc step #%u class=0x%x hClient=0x%x hParent=0x%x hObject=0x%x sz=%u%s",
					     beef_alloc_log, class_id, hc, hp, ho,
					     params_size,
					     gsp_rm_is_channel_class(class_id) ?
					     " (channel)" : "");
			}
		}
	}

	/*
	 * Full param dump for memory/channel classes and any class we have not
	 * classified yet (rate-limited). %phN is capped at 64 bytes per print,
	 * so chunk it.
	 */
	if (gsp_sema_dbg && gsp_rm_alloc_interesting(class_id) &&
	    rm->alloc_param_dumps < 500) {
		u32 shown = min_t(u32, params_size, 384);
		u32 off;

		rm->alloc_param_dumps++;
		for (off = 0; off < shown; off += 64) {
			u32 n = min_t(u32, shown - off, 64);

			nv_vgpu_info(ctx->vgpu,
				     "vgsp-rm:   alloc class=0x%x params[%u..%u]=%*phN",
				     class_id, off, off + n, (int)n,
				     params + off);
		}
	}

	/*
	 * CONT.438: remember client memory objects (sysmem/vidmem/virtual)
	 * so a GSP-client channel's hUserdMemory[subdev] can be resolved to
	 * a physical USERD base later in this same serialized RPC stream.
	 */
	gsp_rm_mem_object_note(rm, hc, hp, ho, class_id, params, params_size);

	if (class_id == 0x80 && params_size >= 8 &&
	    ctx->vgpu && ctx->vgpu->is_wddm_guest) {
		u32 h_client_share = 0;

		memcpy(&h_client_share, params + 4, 4);
		if (h_client_share && h_client_share != hc) {
			u32 dst_k = hc ^ 0xff000850u;
			u32 src_k = h_client_share ^ 0xff000850u;

			if (!gsp_sema_service_vaspace_alias_client(ctx->vgpu,
								   hc, dst_k,
								   h_client_share,
								   src_k))
				gsp_sema_service_vaspace_alias_client(ctx->vgpu,
								      hc, dst_k,
								      0,
								      0xff000870u);
			/*
			 * Always pass the real (h_client_share, src_k) to
			 * verbatim VAS aliasing; gsp_phys_verbatim_vas_alias()
			 * owns its own fallback to 0xff000870 only if the
			 * verbatim VAS list itself has no PDB for src_k.
			 */
			gsp_phys_verbatim_vas_alias(ctx->vgpu, hc, dst_k,
						    h_client_share, src_k);
			nv_vgpu_info(ctx->vgpu,
				     "vgsp-rm: WDDM DEV(0x80) client=0x%x hClientShare=0x%x -> VAS alias 0x%x -> 0x%x",
				     hc, h_client_share, dst_k, src_k);
		}
	}

	/*
	 * Channels: hand the progress service everything it needs to run the
	 * work submitted on this channel (GPFIFO ring + USERD).
	 */
	/*
	 * Class 0xa06c is the channel group (TSG). Its
	 * NV_CHANNEL_GROUP_ALLOCATION_PARAMETERS carry the VAS its channels
	 * attach to: hObjectError @0, hObjectEccError @4, hVASpace @8,
	 * engineType @12 (verified live: params 0,0,0xcaf00005,11,0). Record
	 * it for the hVASpace==0 channel inheritance below.
	 */
	if (class_id == 0xa06c && params_size >= 16) {
		u32 h_vaspace = 0, tsg_engine = 0;

		memcpy(&h_vaspace, params + 8, 4);
		memcpy(&tsg_engine, params + 12, 4);
		if (h_vaspace || tsg_engine)
			gsp_rm_tsg_vas_note(ctx->vgpu, hc, ho, h_vaspace,
					    tsg_engine);
		if (tsg_engine) {
			static u32 tsg_eng_log;

			if (tsg_eng_log < 32) {
				tsg_eng_log++;
				pr_info("vgsp-rm: TSG hObject=0x%x hClient=0x%x vas=0x%x engine=%u\n",
					ho, hc, h_vaspace, tsg_engine);
			}
		}
	}
	/*
	 * r25: class 0x9067 is FERMI_CONTEXT_SHARE_A. Its
	 * NV_CTXSHARE_ALLOCATION_PARAMETERS carry hVASpace @0 (verified live:
	 * params 0x5c000007,1,0x3f). The CUDA/UVM kernel-RM GR channels name
	 * their address space only through this object, so record it for the
	 * hVASpace==0 channel inheritance in gsp_rm_register_channel().
	 */
	if (class_id == 0x9067 && params_size >= 4) {
		u32 h_vaspace = 0, subctx_id = 0;

		memcpy(&h_vaspace, params, 4);
		if (params_size >= 12)
			memcpy(&subctx_id, params + 8, 4);
		if (h_vaspace)
			gsp_rm_ctxshare_vas_note(ctx->vgpu, hc, ho, h_vaspace,
						 subctx_id);
	}

	if (class_id == 0x90f1)
		gsp_rm_dev_vas_note(ctx, hc, hp, ho, params, params_size);

	if (gsp_rm_is_channel_class(class_id))
		gsp_rm_register_channel(ctx, hc, hp, ho, class_id,
					params, params_size);

	/*
	 * r1621: display channel objects (core 0xc57d, window 0xc57e, cursor
	 * 0xc57b, cursor-PIO base 0xc57a).  Record class+instance -> hObject
	 * so the display engine can post the completion event the driver
	 * registered on the channel and name the channel in diagnostics.
	 * instance is the first u32 of both the DMA and PIO alloc params.
	 */
	if ((class_id == 0xc57d || class_id == 0xc57e ||
	     class_id == 0xc57b || class_id == 0xc57a) &&
	    params_size >= 4) {
		u32 inst = 0;

		memcpy(&inst, params, 4);
		gsp_disp_engine_note_object(ctx->vgpu, class_id, inst, ho);
		/*
		 * Set NV_PDISP_FE_CHNSTATUS_* in BAR0 shadow to IDLE so
		 * Windows WDDM / OpenRM display channel readiness checks
		 * see the allocated channel transition DEALLOC -> IDLE.
		 */
		if (ctx->vgpu && !ctx->vgpu->is_gb10b) {
			if (class_id == 0xc57d)
				gsp_emu_shadow_write32(ctx, 0x610630u, 0x000b0000u);
			else if (class_id == 0xc57e && inst < 32u)
				gsp_emu_shadow_write32(ctx, 0x610664u + inst * 4u, 0x00040100u);
			else if (class_id == 0xc57b && inst < 32u)
				gsp_emu_shadow_write32(ctx, 0x6106e4u + inst * 4u, 0x00040000u);
			else if (class_id == 0xc57a && inst < 8u)
				gsp_emu_shadow_write32(ctx, 0x610784u + inst * 4u, 0x00040000u);
		}
	}

	/*
	 * NV01_EVENT (params are NV0005_ALLOC_PARAMETERS {hParentClient,
	 * hSrcResource, hClass, notifyIndex, data}). The driver allocates one
	 * per channel and waits for the GPU to post the event before it
	 * considers submitted work complete - remember them so completed work
	 * can be signalled back.
	 *
	 * r682: the guest ABI uses THREE event classes and only the
	 * NV01_EVENT_OS_EVENT (0x79) shape was registered: libcuda's channel
	 * events arrive as 0x79, but the modern nvkms/Vulkan path allocates
	 * NV01_EVENT_KERNEL_CALLBACK_EX (0x7E, nvos.h) - observed live as
	 * `GSP_RM_ALLOC class=0x7e paramsSize=24 hParent=<subdevice>
	 * hObject=0xcaf00003` from the second RM client while its main
	 * thread sat in the vkCreateDevice wait loop (readiness word in a
	 * /dev/nvidiactl notification page, never signalled). Register 0x78
	 * (KERNEL_CALLBACK) and 0x7E alongside 0x79 so the completion
	 * wake-ups reach those events too.
	 *
	 * The table is append+retire: FREE retires records (valid=false) but
	 * never shrinks events_n, so long-lived boots with many client
	 * create/destroy cycles would otherwise exhaust the 128 slots and
	 * SILENTLY drop new registrations - after which the completion
	 * wake-ups (post_channel_event / post_all_events) fail with EINVAL
	 * and a later client waits forever for a completion that can no
	 * longer be notified (observed r162: `completion hint rc=-22`
	 * repeating from the first post-teardown client onward). Reclaim the
	 * first retired slot for a new registration, and log loudly when the
	 * table is genuinely full of live entries.
	 */
	if ((class_id == 0x79 || class_id == 0x7e || class_id == 0x78) &&
	    params_size >= 24) {
		u32 h_src = 0, notify_index = 0, hclass = 0;
		u64 data64 = 0;
		int hc_off = -1, i;
		u32 slot = rm->events_n;

		for (i = 0; i < (int)rm->events_n; i++) {
			if (!rm->events[i].valid) {
				slot = (u32)i;
				break;
			}
		}
		if (slot >= GSPRM_MAX_EVENTS)
			nv_vgpu_err(ctx->vgpu,
				    "vgsp-rm: event table full (%u live records); dropping registration hObject=0x%x - completion wake-ups will not reach this client",
				    rm->events_n, ho);
		else {
			/*
			 * Locate hClass (0x78/0x79/0x7e) inside the params
			 * instead of trusting a fixed offset:
			 * NV0005_ALLOC_PARAMETERS is {hParentClient,
			 * hSrcResource, hClass, notifyIndex, data}, with
			 * hSrcResource immediately before hClass.
			 */
			for (i = 0; i + 4 <= (int)params_size; i += 4) {
				u32 v;

				memcpy(&v, params + i, 4);
				if (v == 0x79 || v == 0x7e || v == 0x78) {
					hc_off = i;
					break;
				}
			}
			if (hc_off >= 4) {
				memcpy(&h_src, params + hc_off - 4, 4);
				memcpy(&hclass, params + hc_off, 4);
				if (hc_off + 8 <= (int)params_size)
					memcpy(&notify_index,
					       params + hc_off + 4, 4);
				if (hc_off + 16 <= (int)params_size)
					memcpy(&data64,
					       params + hc_off + 8, 8);
			} else {
				memcpy(&h_src, params + 4, 4);
				memcpy(&notify_index, params + 12, 4);
				memcpy(&data64, params + 16, 8);
			}
			/*
			 * r1765: the modern NVKMS/kernel events are registered
			 * with hSrcResource = 0 in NV0005_ALLOC_PARAMETERS;
			 * their real source is the ALLOC parent object (the
			 * event is allocated ON the channel handle:
			 * hParent=0x1001b for hEvent=0x1007a, verified live).
			 * With h_src = 0 the exact-match post path never fired
			 * for display completions and every flip rode the
			 * all-events fallback, which coalesced/delayed flips
			 * and let ANY other completion nudge the flip event
			 * (stray FLIP_OCCURRED -> the nvidia-drm dequeue
			 * WARN).  Fall back to the alloc header's hParent when
			 * the params name no source resource.
			 *
			 * r1767: gated behind ev_assoc (default off) until the
			 * flip fix is validated end-to-end - the r1767 RCA
			 * exonerated the association from the r1766 soft-lock
			 * class, but not from the r1766 ISR crash class.
			 */
			/*
			 * For kernel callbacks (0x78/0x7e), only allow
			 * completion/SW (index 0) and non-stall interrupt
			 * (NV01_EVENT_NONSTALL_INTR = 0x08000000) notifiers
			 * into the generic POST_EVENT table. All other typed
			 * subdevice/display/HDCP/power kernel callbacks
			 * (ReceiveDPIRQEvent, ReceiveCpEvent,
			 * ReceiveHDMIFRLRetrainEvent, DifrPrefetchEvent,
			 * RgVBlankCallback, etc.) dereference pEventData
			 * unconditionally, so a generic NULL-data POST_EVENT
			 * causes a guest kernel NULL-pointer oops in
			 * nvidia-modeset.
			 */
			if ((class_id == 0x78 || class_id == 0x7e) &&
			    !(notify_index & 0x08000000u) &&
			    (notify_index & 0xffffu) != 0u) {
				if (gsp_sema_dbg)
					nv_vgpu_info(ctx->vgpu,
						     "vgsp-rm: skipping typed kernel callback hEvent=0x%x class=0x%x notifyIndex=0x%x",
						     ho, class_id, notify_index);
			} else {
				if (gsp_rm_ev_assoc && h_src == 0 && hp != 0 && hp != hc)
					h_src = hp;
				rm->events[slot].h_src = h_src;
				rm->events[slot].h_event = ho;
				rm->events[slot].h_client = hc;
				rm->events[slot].notify_index = notify_index;
				rm->events[slot].data = (u32)data64;
				rm->events[slot].valid = true;
				if (slot == rm->events_n)
					rm->events_n++;
				if (gsp_sema_dbg)
					nv_vgpu_info(ctx->vgpu,
						     "vgsp-rm: event registered hEvent=0x%x hSrc=0x%x notifyIndex=%u (off %d, slot %u) params=%*phN",
						     ho, h_src, notify_index, hc_off,
						     slot,
						     (int)min(params_size, (u32)24),
						     params);
			}
		}
	}

	/*
	 * Echo the fixed alloc header + as many param bytes as are contiguous
	 * in the first queue element.
	 */
	echo_len = min(params_size,
		       (u32)GSPRM_MAX_SINGLE_ELEM_DATA - GSPRM_ALLOC_HDR_SIZE);
	reply_len = GSPRM_ALLOC_HDR_SIZE + echo_len;

	reply = kmalloc(reply_len, GFP_KERNEL);
	if (!reply)
		return;

	memcpy(reply, p, reply_len);
	memset(reply + 16, 0, 4);	/* status = NV_OK */

	/*
	 * GF100_DISP_SW (0x9072) is a software-engine (ENG_SW) VBlank notifier
	 * object that causes OpenGL and Vulkan/WSI swapchain channels to emit
	 * subchannel-6 SW methods (SET_OBJECT=0x1 + SET_NOTIFY_A/B). Physical
	 * USER verbatim lanes have no host DISP_SW object bound and would raise
	 * NV_PPBDMA_INTR_0_DEVICE (intr 0x00800000, except=0x20). Returning
	 * NV_ERR_NOT_SUPPORTED (0x56) matches a displayless vGPU so GL/Vulkan
	 * clients cleanly skip SW VBlank methods while keeping virtual display
	 * scanout intact.
	 */
	if (class_id == 0x9072u && READ_ONCE(gsp_phys_verbatim_gl)) {
		rpc_res = 0x56u; /* NV_ERR_NOT_SUPPORTED */

		memcpy(reply + 16, &rpc_res, 4);
		pr_info_ratelimited("vgsp-rm: alloc GF100_DISP_SW (0x9072) h=0x%x parent=0x%x -> NV_ERR_NOT_SUPPORTED (verbatim lane has no SW vblank)\n",
				    ho, hp);
	}

	/*
	 * CONT.406: the direct-GL client allocates a TURING_A (0xc597) 3D
	 * object on its channel immediately before it would submit its first
	 * kick, and then frees it again. Record the exact reply the client
	 * receives (bounded) and remember the object so the FREE side can say
	 * how long it was kept. The reply must echo the 16-byte
	 * NV_GR_ALLOCATION_PARAMETERS {version, flags, size, caps} with
	 * status=NV_OK; caps is a class-dependent *output* that has no
	 * defined bits for c597 in any 570 header, so the echoed 0 is the
	 * value the golden/physical path also sends and accepts.
	 */
	{
		bool verbatim_promoted = false;
		u32 chan_obj_eng = gsp_rm_chan_obj_engine_for_class(
			class_id, params, params_size);

		if (chan_obj_eng)
			gsp_rm_chan_obj_note(rm, hc, hp, ho, class_id,
					     chan_obj_eng);

		if (class_id == 0x902du || class_id == 0xc5b5u ||
		    class_id == 0xc9b5u || class_id == 0xcab5u ||
		    class_id == 0xa140u || class_id == 0xcd40u ||
		    class_id == 0xc597u || class_id == 0xce97u ||
		    class_id == 0xc5c0u || class_id == 0xcec0u ||
		    /* GA10x: AMPERE_DMA_COPY_B, AMPERE_B, AMPERE_COMPUTE_B */
		    class_id == 0xc7b5u || class_id == 0xc797u ||
		    class_id == 0xc7c0u || class_id == GSP_PHYS_CLASS_NVENC_AMP ||
		    class_id == GSP_PHYS_CLASS_NVDEC_AMP ||
		    /* AD10x: ADA_A, ADA_COMPUTE_A, NVC9B7, NVC9B0 */
		    class_id == 0xc997u || class_id == 0xc9c0u ||
		    class_id == GSP_PHYS_CLASS_NVENC_ADA ||
		    class_id == GSP_PHYS_CLASS_NVDEC_ADA ||
		    /* GB202: BLACKWELL_A, BLACKWELL_COMPUTE_A */
		    class_id == 0xcd97u || class_id == 0xcdc0u)
			verbatim_promoted = gsp_phys_verbatim_on_child_alloc(
				ctx->vgpu, hc, hp, ho, class_id,
				params, params_size);

		if (class_id == 0xc597u || class_id == 0xce97u ||
		    class_id == 0xc797u || class_id == 0xc997u ||
		    class_id == 0xcd97u) {
			u32 rp[4] = { 0, 0, 0, 0 };

			if (echo_len >= 4)
				memcpy(&rp[0], reply + GSPRM_ALLOC_HDR_SIZE, 4);
			if (echo_len >= 8)
				memcpy(&rp[1], reply + GSPRM_ALLOC_HDR_SIZE + 4, 4);
			if (echo_len >= 12)
				memcpy(&rp[2], reply + GSPRM_ALLOC_HDR_SIZE + 8, 4);
			if (echo_len >= 16)
				memcpy(&rp[3], reply + GSPRM_ALLOC_HDR_SIZE + 12, 4);

			gsp_rm_grobj_note(ho, class_id);
			if (hp && hp != hc && !verbatim_promoted &&
			    !gsp_phys_verbatim_chan_exempt(ctx->vgpu, hc, hp))
				gsp_sema_service_gl_attach(hp, 0);
			if (rm->gr3d_alloc_log < GSPRM_GR3D_LOG_MAX) {
				rm->gr3d_alloc_log++;
				nv_vgpu_info(ctx->vgpu,
					     "vgsp-rm: alloc 0xc597 h=0x%x status=0x%x size=0x%x reply=%08x %08x %08x %08x (parent=0x%x client=0x%x)",
					     ho, 0, params_size,
					     rp[0], rp[1], rp[2], rp[3], hp, hc);
			}
		}
	}

	if (class_id == 0x2080u && rm->rpcs_seen > 20)
		gsp_rm_maybe_send_grid_displayless_params(ctx);

	if (vgsp_rm_log_all) {
		u32 st = 0;

		if (reply_len >= 20)
			memcpy(&st, reply + 16, 4);
		nv_vgpu_info(ctx->vgpu,
			     "vgsp-rm: ALLOC cls=0x%x hc=0x%x hp=0x%x ho=0x%x sz=%u -> status=0x%x rpc=0x%x",
			     class_id, hc, hp, ho, params_size, st, rpc_res);
	}
	if (gsp_rm_send(ctx, GSPRM_RPC_FUNC_GSP_RM_ALLOC, sequence, rpc_res,
			reply, reply_len))
		nv_vgpu_err(ctx->vgpu, "vgsp-rm: GSP_RM_ALLOC reply send failed");

	kfree(reply);
}

/*
 * ============================================================
 * Missing RM_CONTROL handlers for 570.144 guest driver
 * ============================================================
 */

static void gsp_rm_handle_memsys_l2_invalidate_evict(struct gsp_emu_context *ctx,
						     const u8 *req_params, u32 params_size,
						     u32 *out_status,
						     u8 *out_params, u32 *out_params_size)
{
	/*
	 * NV2080_CTRL_INTERNAL_MEMSYS_L2_INVALIDATE_EVICT (0x20800a6c)
	 * Input:  flags (NvU32)
	 * Output: none (just status)
	 *
	 * Coherence bridge for kbusVerifyBar2_GM107 (Windows WDDM & Linux):
	 *   Pass 1: guest writes 0xabcdabcd via virtual BAR2 (PCI BAR3 shadow)
	 *           then calls MEMSYS_L2_INVALIDATE_EVICT(0x31), then reads
	 *           back via BAR0_WINDOW PRAMIN. Sync BAR3 -> VIDMEM + PRAMIN.
	 *   Pass 2: guest writes 0xabcdabdd via BAR0_WINDOW PRAMIN, restores
	 *           BAR0_WINDOW, calls MEMSYS_L2_INVALIDATE_EVICT(0x31), then
	 *           reads back via BAR3. Sync VIDMEM/PRAMIN -> BAR3.
	 */
	const u32 *flags_p = (const u32 *)req_params;
	u32 fl = params_size >= 4 ? *flags_p : 0;
	struct nv_vgpu_device *vgpu = ctx ? ctx->vgpu : NULL;
	struct gsp_rm_emu *rm = ctx ? ctx->rm_emu : NULL;
	struct nv_vgpu_bar_emul_ctx *bctx = vgpu ? vgpu->bar_emul_ctx : NULL;

	nv_vgpu_info(vgpu, "vgsp-rm: MEMSYS_L2_INVALIDATE_EVICT flags=0x%x", fl);

	if (vgpu && rm && bctx && !vgpu->is_gb10b && vgpu->bars[3].vaddr &&
	    vgpu->bars[1].vaddr && bctx->bar0_shadow) {
		u8 *bar3 = vgpu->bars[3].vaddr;
		u64 bar3_sz = vgpu->bars[3].size;
		u8 *fb = vgpu->bars[1].vaddr;
		u64 fb_sz = nv_vgpu_fb_emul_size(vgpu);
		u8 *pramin = (u8 *)bctx->bar0_shadow + 0x700000ULL;
		u64 win_base_fb;

		if (vgsp_is_host_client(vgpu)) {
			u32 bw = READ_ONCE(*(u32 *)((u8 *)bctx->bar0_shadow + 0x1700));

			bctx->bar0_win_base = bw & 0xffffffu;
			bctx->bar0_win_target = (bw >> 24) & 3u;
			bctx->bar0_win_valid = true;
		}
		win_base_fb = (u64)bctx->bar0_win_base << 16;

		if (!rm->bar2_test_armed) {
			u64 off;
			bool found_bar3 = false;

			/*
			 * kbusVerifyBar2_GB202 Call #1 (BAR0 window pre-test):
			 * Before writing BAR2, GB202 programs BAR0_WINDOW to
			 * testMemoryOffset >> 16, writes SAMPLEDATA (0xabcdabcd)
			 * to PRAMIN + (testMemoryOffset & 0xffff), and calls
			 * MEMSYS_L2_INVALIDATE_EVICT. Capture the exact
			 * testMemoryOffset here while BAR0_WINDOW points at it,
			 * because Call #2 arrives after BAR0_WINDOW has been
			 * restored and before it is re-programmed for readback.
			 */
			if (bctx->bar0_win_valid && bctx->bar0_win_target == 0 &&
			    win_base_fb < fb_sz) {
				u32 po;

				for (po = 0; po + 4u <= 0x10000u; po += 0x1000u) {
					if (*(const u32 *)(pramin + po) == 0xabcdabcdU &&
					    win_base_fb + po + 0x1000ULL <= fb_sz) {
						rm->bar2_test_hint_fb_off = win_base_fb + po;
						rm->bar2_test_hint_valid = true;
						memcpy(fb + win_base_fb + po, pramin + po, 0x1000);
						nv_vgpu_info(vgpu, "vgsp-rm: kbusVerifyBar2 pre-test captured FB+0x%llx (win=0x%x po=0x%x)",
							     rm->bar2_test_hint_fb_off,
							     bctx->bar0_win_base, po);
						break;
					}
				}
				if (!rm->bar2_test_hint_valid) {
					for (po = 0; po + 4u <= 0x10000u; po += 0x10u) {
						if (*(const u32 *)(pramin + po) == 0xabcdabcdU &&
						    win_base_fb + po + 0x10ULL <= fb_sz) {
							rm->bar2_test_hint_fb_off = win_base_fb + po;
							rm->bar2_test_hint_valid = true;
							memcpy(fb + win_base_fb + po, pramin + po, 0x10);
							nv_vgpu_info(vgpu, "vgsp-rm: kbusVerifyBar2 pre-test captured FB+0x%llx (subpage win=0x%x po=0x%x)",
								     rm->bar2_test_hint_fb_off,
								     bctx->bar0_win_base, po);
							break;
						}
					}
				}
			}

			/* Pass 1: locate 0xabcdabcd written through virtual BAR2 (BAR3). */
			for (off = 0; off + 0x1000ULL <= bar3_sz; off += 0x1000ULL) {
				if (*(const u32 *)(bar3 + off) == 0xabcdabcdU &&
				    *(const u32 *)(bar3 + off + 4) == 0xabcdabcdU) {
					found_bar3 = true;
					break;
				}
			}
			if (!found_bar3) {
				u64 lim = min_t(u64, bar3_sz, 0x400000ULL);

				for (off = 0; off + 0x10ULL <= lim; off += 0x10ULL) {
					if (*(const u32 *)(bar3 + off) == 0xabcdabcdU &&
					    *(const u32 *)(bar3 + off + 4) == 0xabcdabcdU &&
					    *(const u32 *)(bar3 + off + 8) == 0xabcdabcdU &&
					    *(const u32 *)(bar3 + off + 12) == 0xabcdabcdU) {
						found_bar3 = true;
						break;
					}
				}
			}
			if (found_bar3) {
				u64 fb_off = (fb_sz >= 0x40000ULL) ?
					     (fb_sz - 0x40000ULL + 0xe000ULL) : 0;
				size_t copy_len = ((off & 0xfffULL) == 0 &&
						   off + 0x1000ULL <= bar3_sz) ? 0x1000 : 0x10;

				if (rm->bar2_test_hint_valid &&
				    rm->bar2_test_hint_fb_off + copy_len <= fb_sz) {
					fb_off = rm->bar2_test_hint_fb_off;
				} else if (bctx->bar0_win_valid &&
					   bctx->bar0_win_target == 0 &&
					   win_base_fb + 0xe000ULL + copy_len <= fb_sz &&
					   bctx->bar0_win_base >= 0x7f00u) {
					fb_off = win_base_fb + 0xe000ULL;
				}
				if (fb_off + copy_len <= fb_sz) {
					memcpy(fb + fb_off, bar3 + off, copy_len);
					if (bctx->bar0_win_valid &&
					    bctx->bar0_win_target == 0 &&
					    fb_off >= win_base_fb &&
					    fb_off - win_base_fb + copy_len <= 0x100000ULL) {
						memcpy(pramin + (fb_off - win_base_fb),
						       bar3 + off, copy_len);
					} else if (!rm->bar2_test_hint_valid &&
						   copy_len == 0x1000) {
						memcpy(pramin + 0xe000ULL, bar3 + off, 0x1000);
					}
					if (vgsp_is_host_client(vgpu) &&
					    (fb_off & 0xffffULL) + copy_len <= 0x100000ULL)
						memcpy(pramin + (fb_off & 0xffffULL),
						       bar3 + off, copy_len);
					rm->bar2_test_bar3_off = off;
					rm->bar2_test_fb_off = fb_off;
					rm->bar2_test_armed = true;
					nv_vgpu_info(vgpu, "vgsp-rm: kbusVerifyBar2 pass1 BAR3+0x%llx -> FB+0x%llx len=0x%zx (0xabcdabcd)",
						     off, fb_off, copy_len);
				}
			}
		} else {
			u64 b3 = rm->bar2_test_bar3_off;
			u64 fbo = rm->bar2_test_fb_off;
			size_t copy_len = ((b3 & 0xfffULL) == 0 &&
					   b3 + 0x1000ULL <= bar3_sz &&
					   fbo + 0x1000ULL <= fb_sz) ? 0x1000 : 0x10;

			if (b3 + copy_len <= bar3_sz && fbo + copy_len <= fb_sz) {
				if (*(const u32 *)(fb + fbo) == 0xabcdabddU) {
					memcpy(bar3 + b3, fb + fbo, copy_len);
					nv_vgpu_info(vgpu, "vgsp-rm: kbusVerifyBar2 pass2 FB+0x%llx -> BAR3+0x%llx (0xabcdabdd)",
						     fbo, b3);
					rm->bar2_test_armed = false;
					rm->bar2_test_hint_valid = false;
				} else if (bctx->bar0_win_valid &&
					   bctx->bar0_win_target == 0 &&
					   fbo >= win_base_fb &&
					   fbo - win_base_fb + copy_len <= 0x100000ULL &&
					   *(const u32 *)(pramin + (fbo - win_base_fb)) == 0xabcdabddU) {
					memcpy(bar3 + b3, pramin + (fbo - win_base_fb), copy_len);
					nv_vgpu_info(vgpu, "vgsp-rm: kbusVerifyBar2 pass2 PRAMIN+0x%llx -> BAR3+0x%llx (0xabcdabdd)",
						     fbo - win_base_fb, b3);
					rm->bar2_test_armed = false;
					rm->bar2_test_hint_valid = false;
				} else if (!rm->bar2_test_hint_valid &&
					   *(const u32 *)(pramin + 0xe000ULL) == 0xabcdabddU) {
					memcpy(bar3 + b3, pramin + 0xe000ULL, copy_len);
					nv_vgpu_info(vgpu, "vgsp-rm: kbusVerifyBar2 pass2 PRAMIN -> BAR3+0x%llx (0xabcdabdd)",
						     b3);
					rm->bar2_test_armed = false;
					rm->bar2_test_hint_valid = false;
				} else if (vgsp_is_host_client(vgpu) &&
					   (fbo & 0xffffULL) + copy_len <= 0x100000ULL &&
					   *(const u32 *)(pramin + (fbo & 0xffffULL)) ==
						   0xabcdabddU) {
					memcpy(bar3 + b3, pramin + (fbo & 0xffffULL), copy_len);
					nv_vgpu_info(vgpu, "vgsp-rm: kbusVerifyBar2 pass2 host PRAMIN+0x%llx -> BAR3+0x%llx (0xabcdabdd)",
						     fbo & 0xffffULL, b3);
					rm->bar2_test_armed = false;
					rm->bar2_test_hint_valid = false;
				}
			}
		}
	}

	*out_status = 0; /* NV_OK */
	*out_params_size = 0;
}

static void gsp_rm_handle_gr_get_fecs_trace_hw_enable(struct gsp_emu_context *ctx,
						      u32 sequence,
						      const u8 *req_params, u32 params_size,
						      u32 *out_status,
						      u8 *out_params, u32 *out_params_size)
{
	/*
	 * NV2080_CTRL_INTERNAL_GR_GET_FECS_TRACE_HW_ENABLE (0x20800a38)
	 * Input:  grRouteInfo (aligned 8), bEnable (NvBool) - actually input is route info only
	 * Output: bEnable (NvBool) - returns current enable state
	 * The guest queries whether FECS context switch tracing is enabled.
	 * For vGPU, tracing is not supported, return disabled (0).
	 */
	struct {
		u64 grRouteInfo_base;
		u64 grRouteInfo_size;
		u64 grRouteInfo_alignment;
		u32 grRouteInfo_addressSpace;
		u32 grRouteInfo_cpuCacheAttrib;
		u8  bEnable;
	} *out = (void *)out_params;

	/* Input parsing (optional) - grRouteInfo is 28 bytes aligned to 8 = 32 bytes */
	/*
	 * struct NV2080_CTRL_INTERNAL_GR_FECS_TRACE_HW_ENABLE_PARAMS {
	 *     NV_DECLARE_ALIGNED(NV2080_CTRL_GR_ROUTE_INFO grRouteInfo, 8);
	 *     NvBool bEnable;
	 * };
	 * NV2080_CTRL_GR_ROUTE_INFO = { NvU64 base, size, alignment; NvU32 addressSpace, cpuCacheAttrib; }
	 */

	nv_vgpu_info(ctx->vgpu, "vgsp-rm: GR_GET_FECS_TRACE_HW_ENABLE params_size=%u", params_size);

	/* Return disabled (0) - no FECS tracing on vGPU */
	memset(out, 0, sizeof(*out));
	out->bEnable = 0;

	*out_status = 0; /* NV_OK */
	*out_params_size = sizeof(*out);
}

static void gsp_rm_handle_system_map_shared_data(struct gsp_emu_context *ctx,
						 u32 sequence,
						 const u8 *req_params, u32 params_size,
						 u32 *out_status,
						 u8 *out_params, u32 *out_params_size)
{
	/*
	 * NV0073_CTRL_CMD_SYSTEM_MAP_SHARED_DATA (0x730151)
	 * Input:  memDescInfo (base, size, alignment, addressSpace, cpuCacheAttrib), subDeviceInstance, bMap
	 * Output: none (just status)
	 * The guest maps/unmaps shared system memory.
	 * For vGPU, we acknowledge success - no actual mapping needed.
	 */
	struct gsprm_sys_map_shared_in {
		u64 base;
		u64 size;
		u64 alignment;
		u32 addressSpace;
		u32 cpuCacheAttrib;
		u32 subDeviceInstance;
		u8  bMap;
	} __packed;
	const struct gsprm_sys_map_shared_in *in = (const void *)req_params;

	nv_vgpu_info(ctx->vgpu, "vgsp-rm: SYSTEM_MAP_SHARED_DATA base=0x%llx size=0x%llx subDev=%u bMap=%u",
		     in ? in->base : 0, in ? in->size : 0,
		     in ? in->subDeviceInstance : 0, in ? in->bMap : 0);

	*out_status = 0; /* NV_OK */
	*out_params_size = 0;
}

/*
 * NVA06C_CTRL_CMD_INTERNAL_PROMOTE_FAULT_METHOD_BUFFERS (0xa06c010a)
 *
 * Sent at channel-group allocation: each runqueue's CE fault method buffer
 * is handed to the GSP as a memdesc {base (GPU physical address), size,
 * alignment, addressSpace, cpuCacheAttrib} plus a bar2Addr, so the GSP can
 * bind them into the engine context. Keep the addresses (guest structures
 * we otherwise cannot enumerate) and log them once.
 *
 * Params layout (88 bytes): memdesc[0] @0, memdesc[1] @32 (each = u64 base,
 * u64 size, u64 alignment, u32 addressSpace, u32 cpuCacheAttrib),
 * bar2Addr[2] @64, numValidEntries @80.
 */
#define GSPRM_CTRL_PROMOTE_FAULT_METHOD_BUFFERS	0xa06c010a
#define GSPRM_FAULT_MBUFS_MAX			8
#define GSPRM_FAULT_MBUFS_PER			2

struct gsp_rm_fault_mbuf {
	u32	h_object;
	u32	h_client;
	u32	n;
	struct {
		u64	base;
		u64	size;
		u32	address_space;
	} e[GSPRM_FAULT_MBUFS_PER];
};

static struct gsp_rm_fault_mbuf gsp_rm_fault_mbufs[GSPRM_FAULT_MBUFS_MAX];
static u32 gsp_rm_fault_mbufs_n;

static void
gsp_rm_handle_promote_fault_method_buffers(struct gsp_emu_context *ctx,
					   const struct gsp_rm_control_req *req,
					   const u8 *p, u32 len)
{
	struct gsp_rm_fault_mbuf *m = NULL;
	u32 i, n = 0;

	if (len < 84)
		return;

	memcpy(&n, p + 80, 4);
	if (n > GSPRM_FAULT_MBUFS_PER)
		n = GSPRM_FAULT_MBUFS_PER;

	for (i = 0; i < gsp_rm_fault_mbufs_n; i++) {
		if (gsp_rm_fault_mbufs[i].h_object == req->hObject) {
			m = &gsp_rm_fault_mbufs[i];
			break;
		}
	}
	if (!m && gsp_rm_fault_mbufs_n < GSPRM_FAULT_MBUFS_MAX)
		m = &gsp_rm_fault_mbufs[gsp_rm_fault_mbufs_n++];
	if (!m)
		return;

	m->h_object = req->hObject;
	m->h_client = req->hClient;
	m->n = n;
	for (i = 0; i < n; i++) {
		memcpy(&m->e[i].base, p + 32 * i, 8);
		memcpy(&m->e[i].size, p + 32 * i + 8, 8);
		memcpy(&m->e[i].address_space, p + 32 * i + 24, 4);
		if (gsp_sema_dbg)
			nv_vgpu_info(ctx->vgpu,
				     "vgsp-rm: FAULT_METHOD_BUFFER hObject=0x%x hClient=0x%x buf[%u] base=0x%llx size=%llu ap=%u",
				     req->hObject, req->hClient, i,
				     m->e[i].base, m->e[i].size,
				     m->e[i].address_space);
	}
}

/*
 * r519 experiment switch, independent of the P3 whitelist: forward ONLY the
 * BINAPI reserved-interface query 0x20810107 to the live GSP session. The P3
 * whitelist may be off (its mixed real/emulated device answers perturb the
 * boot); this one command is what the GL surface init needs answered.
 */
static bool gsp_rm_binapi07_fwd_param;
vgsp_dbg_param_named(gsp_rm_binapi07_fwd, gsp_rm_binapi07_fwd_param, bool, 0644);
vgsp_dbg_param_desc(gsp_rm_binapi07_fwd,
	"Forward only the guest GL core's BINAPI 0x20810107 query to the live GSP session (default 0; diagnostic/experiment)");

/*
 * SESSION 153-CONTINUED-17: reply word (little-endian u16) for BINAPI
 * 0x20810107. The guest GL client reads reply byte[1] as a feature flag
 * (glcore+0xFC74E1: setne <ctx>+0x203 after cmpb $0x0,reply[1]) and the
 * flag gates method emission at glcore+0xB5B48B (see the control handler).
 * 0x0101 sets both bytes; 0x0100 sets byte[1] only.
 *
 * The flag makes the client start each compute pipeline bind with macro call
 * 0xf020010e66: 240 times PIPE_NOP + WAIT_FOR_IDLE, about 150 us on GA104. A
 * real RTX A4000 replies {0,0} and its client does not emit the loop.
 */
#define GSP_RM_BINAPI07_REP_AUTO	(~0u)
static uint gsp_rm_binapi07_rep = GSP_RM_BINAPI07_REP_AUTO;
vgsp_dbg_param_named(binapi07_rep, gsp_rm_binapi07_rep, uint, 0644);
vgsp_dbg_param_desc(binapi07_rep,
	"reply word (LE u16) for BINAPI cmd 0x20810107; the GL client reads byte[1] as a feature flag (default 0xffffffff = auto: 0 as on the real card for Linux guests on boards with VGSP_CAP_PERF_DEFAULTS, else 0x0101)");

static u32 gsp_rm_binapi07_reply(struct nv_vgpu_device *vgpu)
{
	u32 rep = READ_ONCE(gsp_rm_binapi07_rep);

	if (rep != GSP_RM_BINAPI07_REP_AUTO)
		return rep;
	return vgsp_perf_defaults(vgpu) ? 0 : 0x0101;
}

/*
 * session 75: reply words for the client-pending control 0x2080a097 (the
 * libnvidia-eglcore engine-readiness poll). Runtime-tunable so one boot can
 * sweep reply variants: the client reads +0x204, +0x488 and +0x48c back
 * (file offsets 0xecd45f..0xecd475) before its engine loop re-issues the
 * control. Defaults: flag=1 (the request sets it to 0), the other words 0.
 */
static uint gsp_rm_a097_flag = 1;
vgsp_dbg_param_named(wall2_a097_flag, gsp_rm_a097_flag, uint, 0644);
vgsp_dbg_param_desc(wall2_a097_flag, "0x2080a097 reply word at params+0x204 (default 1)");
static uint gsp_rm_a097_v488;
vgsp_dbg_param_named(wall2_a097_v488, gsp_rm_a097_v488, uint, 0644);
vgsp_dbg_param_desc(wall2_a097_v488, "0x2080a097 reply word at params+0x488 (default 0)");
static uint gsp_rm_a097_v48c;
vgsp_dbg_param_named(wall2_a097_v48c, gsp_rm_a097_v48c, uint, 0644);
vgsp_dbg_param_desc(wall2_a097_v48c, "0x2080a097 reply word at params+0x48c (default 0)");

/*
 * session 76: the 0x2080a097 reply's RECORD area (params+4..+0x23). The
 * real host RM handler overwrites up to four {u32, u32} mode pairs there
 * (per-mode engine status + a x1000 clock/percent value); the client
 * (count=1) copies back the first 16 bytes into its per-engine query
 * buffer, and the second word of the first pair is consumed as the
 * "engine progress" word (libnvidia-eglcore d5e3e0: *(inner+4) ->
 * session+0xe104, compared against per-boot config thresholds).
 * Each word defaults to 0xffffffff = leave the echoed request word
 * untouched; any other value replaces it, so one boot can sweep the
 * record matrix without rebuilding.
 */
static uint gsp_rm_a097_count = ~0u;
vgsp_dbg_param_named(wall2_a097_count, gsp_rm_a097_count, uint, 0644);
vgsp_dbg_param_desc(wall2_a097_count, "0x2080a097 reply count word at params+0 (0xffffffff = echo)");
static uint gsp_rm_a097_rec0 = ~0u, gsp_rm_a097_rec1 = ~0u;
static uint gsp_rm_a097_rec2 = ~0u, gsp_rm_a097_rec3 = ~0u;
static uint gsp_rm_a097_rec4 = ~0u, gsp_rm_a097_rec5 = ~0u;
static uint gsp_rm_a097_rec6 = ~0u, gsp_rm_a097_rec7 = ~0u;
vgsp_dbg_param_named(wall2_a097_rec0, gsp_rm_a097_rec0, uint, 0644);
vgsp_dbg_param_desc(wall2_a097_rec0, "0x2080a097 reply word at params+0x4 (0xffffffff = echo)");
vgsp_dbg_param_named(wall2_a097_rec1, gsp_rm_a097_rec1, uint, 0644);
vgsp_dbg_param_desc(wall2_a097_rec1, "0x2080a097 reply word at params+0x8 (0xffffffff = echo)");
vgsp_dbg_param_named(wall2_a097_rec2, gsp_rm_a097_rec2, uint, 0644);
vgsp_dbg_param_desc(wall2_a097_rec2, "0x2080a097 reply word at params+0xc (0xffffffff = echo)");
vgsp_dbg_param_named(wall2_a097_rec3, gsp_rm_a097_rec3, uint, 0644);
vgsp_dbg_param_desc(wall2_a097_rec3, "0x2080a097 reply word at params+0x10 (0xffffffff = echo)");
vgsp_dbg_param_named(wall2_a097_rec4, gsp_rm_a097_rec4, uint, 0644);
vgsp_dbg_param_desc(wall2_a097_rec4, "0x2080a097 reply word at params+0x14 (0xffffffff = echo)");
vgsp_dbg_param_named(wall2_a097_rec5, gsp_rm_a097_rec5, uint, 0644);
vgsp_dbg_param_desc(wall2_a097_rec5, "0x2080a097 reply word at params+0x18 (0xffffffff = echo)");
vgsp_dbg_param_named(wall2_a097_rec6, gsp_rm_a097_rec6, uint, 0644);
vgsp_dbg_param_desc(wall2_a097_rec6, "0x2080a097 reply word at params+0x1c (0xffffffff = echo)");
vgsp_dbg_param_named(wall2_a097_rec7, gsp_rm_a097_rec7, uint, 0644);
vgsp_dbg_param_desc(wall2_a097_rec7, "0x2080a097 reply word at params+0x20 (0xffffffff = echo)");

/*
 * m112b: the NV04_VID_HEAP_CONTROL enumeration pair 0x90960106/0x90960107
 * (legacy NVOS32 VidHeap API, class 0x9096). libnvidia-eglcore (file offset
 * 0x586d80) walks three heaps: per heap it queries 0x90960106 (12 bytes:
 * {u32 firstIdx, u32 lastIdx}; the client then enumerates the heap's memory
 * blocks by index via 0x90960107 (56 bytes) while firstIdx+1 <= idx <=
 * lastIdx). The 56-byte block entry is read at +0x00/+0x08 (two u64s), +0x28
 * (a u32 type compared against a table at eglcore 0x101b1c0) and +0x30 (a
 * flag BYTE: when 0 the heap/block is skipped). The generic zero reply makes
 * every heap look empty, the client concludes out-of-device-memory and
 * vkAllocateMemory fails -2 WITHOUT any alloc reaching the emulation
 * (dmesg-corroborated: only 0x9096* controls + a class 0xc5c0 alloc).
 * Runtime-tunable so one boot can sweep reply variants (same pattern as the
 * wall2_a097_* words).
 */
static uint gsp_rm_9096_lo;		/* 0x90960106 firstIdx */
static uint gsp_rm_9096_hi = 1;		/* 0x90960106 lastIdx */
vgsp_dbg_param_named(wall2_9096_lo, gsp_rm_9096_lo, uint, 0644);
vgsp_dbg_param_desc(wall2_9096_lo, "0x90960106 reply firstIdx (default 0)");
vgsp_dbg_param_named(wall2_9096_hi, gsp_rm_9096_hi, uint, 0644);
vgsp_dbg_param_desc(wall2_9096_hi, "0x90960106 reply lastIdx (default 1)");
static uint gsp_rm_9096_ent_addr;	/* 0x90960107 entry +0x00 (u64) */
vgsp_dbg_param_named(wall2_9096_ent_addr, gsp_rm_9096_ent_addr, uint, 0644);
vgsp_dbg_param_desc(wall2_9096_ent_addr, "0x90960107 entry word at +0x00 (default 0)");
static uint gsp_rm_9096_ent_size = 0x80000000u;	/* entry +0x08 (u64) */
vgsp_dbg_param_named(wall2_9096_ent_size, gsp_rm_9096_ent_size, uint, 0644);
vgsp_dbg_param_desc(wall2_9096_ent_size, "0x90960107 entry word at +0x08 (default 0x80000000)");
static uint gsp_rm_9096_ent_type = 3;	/* entry +0x28 (u32) */
vgsp_dbg_param_named(wall2_9096_ent_type, gsp_rm_9096_ent_type, uint, 0644);
vgsp_dbg_param_desc(wall2_9096_ent_type, "0x90960107 entry word at +0x28 (default 3)");
static uint gsp_rm_9096_ent_flag = 1;	/* entry +0x30 (u8) */

vgsp_dbg_param_named(wall2_9096_ent_flag, gsp_rm_9096_ent_flag, uint, 0644);
vgsp_dbg_param_desc(wall2_9096_ent_flag, "0x90960107 entry flag byte at +0x30 (default 1)");


/*
 * The live session's oracle client/object for the 0x20810107 experiment,
 * created on demand; 0 until the first query builds it. One device per module
 * load, so file-statics are enough; reset by unload.
 */
static u32 gsp_rm_binapi07_be_client;
static u32 gsp_rm_binapi07_be_object;

/*
 * One GSP_RM_ALLOC (fn 103) against the live backend, built exactly like the
 * rm-call ladder's helper (rpc_gsp_rm_alloc_v03_00: hClient, hParent,
 * hObject, hClass, status, paramsSize, flags, reserved[4] + params).
 * object_is_out selects the reply read: a ROOT alloc returns the
 * server-chosen client handle in params[0] (payload +32), anything else
 * echoes the client-chosen hObject at +8; status is at +16 in both cases.
 */
static int gsp_rm_binapi07_backend_alloc(u32 h_client, u32 h_parent,
					 u32 h_object, u32 h_class,
					 const void *params, u32 params_len,
					 bool object_is_out,
					 u32 *out_object, u32 *out_status)
{
	u8 *areq;
	void *arsp = NULL;
	u32 arsp_len = 0, st = 0xffffffff, ho = 0;
	int ret;

	areq = kzalloc(32 + params_len, GFP_KERNEL);
	if (!areq)
		return -ENOMEM;
	memcpy(areq + 0, &h_client, 4);
	memcpy(areq + 4, &h_parent, 4);
	memcpy(areq + 8, &h_object, 4);
	memcpy(areq + 12, &h_class, 4);
	memcpy(areq + 20, &params_len, 4);
	if (params_len)
		memcpy(areq + 32, params, params_len);

	ret = gsp_phys_backend_rpc(GSPRM_RPC_FUNC_GSP_RM_ALLOC, areq,
				   32 + params_len, &arsp, &arsp_len, 500);
	kfree(areq);
	if (!ret && arsp) {
		if (arsp_len >= 20)
			memcpy(&st, (u8 *)arsp + 16, 4);
		if (object_is_out) {
			if (arsp_len >= 36)
				memcpy(&ho, (u8 *)arsp + 32, 4);
		} else if (arsp_len >= 12) {
			memcpy(&ho, (u8 *)arsp + 8, 4);
		}
	}
	kfree(arsp);
	if (out_object)
		*out_object = ho;
	if (out_status)
		*out_status = st;
	return ret;
}

/*
 * Build the oracle object on the live session: a class-0x2081 child of the
 * session's internal subdevice, since the server dispatches the method from
 * the OBJECT's class (the subdevice attempt alone answered
 * NV_ERR_NOT_SUPPORTED, 0x56, and a fresh root client at runtime answered
 * NV_ERR_INVALID_CLIENT, 0x23 - the ladder "adopts" the server's own
 * internal client instead of creating one). A small candidate list of
 * likely-free handles in that client's namespace is tried; the first
 * success wins. Returns 0 with *out_object set.
 */
static int gsp_rm_binapi07_backend_setup(struct gsp_emu_context *ctx,
					 struct gsp_phys_backend_static_config *snap,
					 u32 *out_object)
{
	static const u32 cand[] = { 0xabcd2081u, 0xabcd2001u, 0xabcd2a2au,
				    0xabcd5f5fu, 0xabcd1234u };
	u8 p4[4] = { 0, 0, 0, 0 };
	u32 st = 0xffffffff, obj = 0;
	int i, ret;

	for (i = 0; i < (int)ARRAY_SIZE(cand); i++) {
		u32 want = cand[i];

		obj = want;
		ret = gsp_rm_binapi07_backend_alloc(snap->h_internal_client,
						    snap->h_internal_subdevice,
						    want, 0x2081, p4, 4,
						    false, &obj, &st);
		nv_vgpu_info(ctx->vgpu,
			     "vgsp-rm: BINAPI-EXPERIMENT oracle BINAPI alloc attempt %d: hObject=0x%x ret=%d status=0x%x",
			     i, want, ret, st);
		if (!ret && st == 0 && obj) {
			*out_object = obj;
			return 0;
		}
	}
	return -EIO;
}

/*
 * Bounded logging for the P3 forward counters: the first four fallbacks (so a
 * session that cannot forward is visible) and every 64th event. Never called
 * when the parameter is off.
 */
static void gsp_rm_ctrl_forward_note(struct gsp_emu_context *ctx)
{
	struct gsp_rm_emu *rm = ctx->rm_emu;
	u64 events = rm->ctrl_fwd_ok + rm->ctrl_fwd_fallback;

	if ((rm->ctrl_fwd_fallback && rm->ctrl_fwd_fallback <= 4) ||
	    (events && (events % 64) == 0))
		nv_vgpu_info(ctx->vgpu,
			     "vgsp-rm: RM_CONTROL forward: ok=%llu fallback=%llu timeout=%llu",
			     rm->ctrl_fwd_ok, rm->ctrl_fwd_fallback,
			     rm->ctrl_fwd_timeout);
}

/*
 * P3 read-only control forwarding (gsp_phys_ctrl_forward=1; default off).
 *
 * A small whitelist of side-effect-free queries is sent to the live backend
 * session with the guest's emulated internal handles translated to the
 * snapshot's adopted server handles; the server's echoed params become the
 * guest reply. Everything else - the vGPU-specific controls, anything
 * mutating, unknown IDs, an unreadable/absent snapshot, unmappable handles,
 * a multi-element request, a backend error/timeout or a malformed reply -
 * returns false and the emulated per-command handler runs unchanged
 * (fail-open).
 *
 * gsp_phys_backend_rpc() returns with gsp_phys_rm_lock released and the reply
 * in a kmalloc'd copy; the status queue is only written afterwards by
 * gsp_rm_send(), never while a backend wait is pending (doc 11 section 6.5).
 */
/*
 * Auto-detect guest rpc_gsp_rm_control_v03_00 header size:
 *   - OpenRM 570.x:       24 bytes (hClient..flags)
 *   - OpenRM 575.x..610+: 40 bytes (+rmctrlFlags, rmctrlAccessRight, reserved0[8])
 */
static u32 gsp_rm_detect_ctrl_hdr_size(struct gsp_rm_emu *rm,
				       struct gsp_emu_context *ctx,
				       const struct gsprm_rpc_header *rpc_hdr,
				       const struct gsp_rm_control_req *req)
{
	u32 body = (rpc_hdr->length > sizeof(*rpc_hdr)) ?
		   (rpc_hdr->length - sizeof(*rpc_hdr)) : 0u;

	if (body >= 40u && body - 40u == req->paramsSize) {
		if (rm->guest_ctrl_hdr_size != 40u) {
			rm->guest_ctrl_hdr_size = 40u;
			nv_vgpu_info(ctx->vgpu,
				     "vgsp-rm: detected OpenRM 575+ 40-byte GSP_RM_CONTROL header (cmd=0x%x ps=%u len=%u)",
				     req->cmd, req->paramsSize, rpc_hdr->length);
		}
		return 40u;
	}
	if (body >= 24u && body - 24u == req->paramsSize) {
		if (rm->guest_ctrl_hdr_size != 24u) {
			rm->guest_ctrl_hdr_size = 24u;
			nv_vgpu_info(ctx->vgpu,
				     "vgsp-rm: detected OpenRM 570 24-byte GSP_RM_CONTROL header (cmd=0x%x ps=%u len=%u)",
				     req->cmd, req->paramsSize, rpc_hdr->length);
		}
		return 24u;
	}
	if (rm->guest_ctrl_hdr_size)
		return rm->guest_ctrl_hdr_size;
	return (ctx->vgpu && ctx->vgpu->is_gb10b) ? 40u : 24u;
}

static bool gsp_rm_ctrl_forward(struct gsp_emu_context *ctx,
				const struct gsp_rm_control_req *req,
				const u8 *req_raw, u32 guest_hdr,
				const u8 *req_params, u8 *reply,
				u32 reply_data_len, u32 sequence)
{
	struct gsp_rm_emu *rm = ctx->rm_emu;
	const u32 host_hdr = ctrl_hdr_LEGACY; /* TU104 host GSP runs 570 (24B) */
	struct gsp_phys_backend_static_config *snap = NULL;
	struct gsp_rm_control_req fwd_hdr;
	u8 *fwd_req;
	void *rsp = NULL;
	u32 rsp_len = 0;
	u32 out_status;
	u32 out_params_size;
	int ret;

	bool guest_handles = false;

	/* Wave 1 whitelist: compile-time side-effect-free queries only. */
	switch (req->cmd) {
	case TU104_CTRL_BUS_GET_PCI_BAR_INFO:
	case TU104_CTRL_BUS_GET_INFO_V2:
	case TU104_CTRL_FB_GET_INFO_V2:
	case TU104_CTRL_INTERNAL_GMMU_GET_STATIC_INFO:
		if (!gsp_phys_ctrl_forward_enabled())
			return false;
		break;
	case 0x20810107:	/* NV2081_BINAPI reserved-interface method 7 */
		if (!gsp_rm_binapi07_fwd_param)
			return false;
		guest_handles = true;
		break;
	default:
		return false;
	}

	if (req->paramsSize > gsp_rm_max_single_elem_data(rm) - guest_hdr)
		goto fallback;

	/* The experiment is scoped to the observed shape: 2-byte in/out. */
	if (guest_handles && req->paramsSize != 2)
		goto fallback;

	snap = kmalloc(sizeof(*snap), GFP_KERNEL);
	if (!snap)
		goto fallback;

	/* A valid snapshot implies a READY session and the adopted handles. */
	if (gsp_phys_backend_static_get(snap))
		goto fallback;

	if (guest_handles && !gsp_rm_binapi07_be_object) {
		u32 obj = 0;

		if (gsp_rm_binapi07_backend_setup(ctx, snap, &obj))
			goto fallback;
		/*
		 * The object lives in the internal client's namespace; the
		 * control is sent as that client (snap->h_internal_client).
		 */
		gsp_rm_binapi07_be_client = snap->h_internal_client;
		gsp_rm_binapi07_be_object = obj;
	}

	/*
	 * Translate the guest's emulated internal handles; any other handle
	 * domain stays emulated.
	 */
	if (!guest_handles &&
	    (req->hClient != TU104_H_INTERNAL_CLIENT ||
	     (req->hObject != TU104_H_INTERNAL_DEVICE &&
	      req->hObject != TU104_H_INTERNAL_SUBDEVICE)))
		goto fallback;

	fwd_req = kmalloc(host_hdr + req->paramsSize, GFP_KERNEL);
	if (!fwd_req)
		goto fallback;
	memset(&fwd_hdr, 0, sizeof(fwd_hdr));
	fwd_hdr.hClient = guest_handles ? gsp_rm_binapi07_be_client :
			  snap->h_internal_client;
	fwd_hdr.hObject = guest_handles ? gsp_rm_binapi07_be_object :
			  (req->hObject == TU104_H_INTERNAL_DEVICE ?
			   snap->h_internal_device : snap->h_internal_subdevice);
	fwd_hdr.cmd = req->cmd;
	fwd_hdr.paramsSize = req->paramsSize;
	fwd_hdr.flags = req->flags;
	memcpy(fwd_req, &fwd_hdr, host_hdr);
	if (req->paramsSize)
		memcpy(fwd_req + host_hdr, req_params, req->paramsSize);

	ret = gsp_phys_backend_rpc(GSPRM_RPC_FUNC_GSP_RM_CONTROL, fwd_req,
				   host_hdr + req->paramsSize,
				   &rsp, &rsp_len, 500);
	kfree(fwd_req);
	if (ret) {
		if (ret == -ETIMEDOUT)
			rm->ctrl_fwd_timeout++;
		goto fallback;
	}

	/*
	 * r519 experiment evidence: log the live GSP's own answer to the
	 * BINAPI query (status + first params bytes) before deciding.
	 */
	if (req->cmd == 0x20810107) {
		u32 st = 0xffffffff, ps = 0xffffffff;
		u8 b[8] = { 0 };

		if (rsp && rsp_len >= host_hdr) {
			memcpy(&st, (u8 *)rsp + 12, 4);
			memcpy(&ps, (u8 *)rsp + 16, 4);
			if (ps <= 8 && ps <= rsp_len - host_hdr)
				memcpy(b, (u8 *)rsp + host_hdr, ps);
		}
		nv_vgpu_info(ctx->vgpu,
			     "vgsp-rm: BINAPI-EXPERIMENT 0x20810107 forwarded to live GSP: rsp_len=%u status=0x%x outSize=%u bytes=%02x %02x %02x %02x %02x %02x %02x %02x",
			     rsp_len, st, ps, b[0], b[1], b[2], b[3], b[4],
			     b[5], b[6], b[7]);
	}

	/*
	 * The reply is rpc_gsp_rm_control_v03_00: status at +12, paramsSize
	 * at +16, echoed params at +24 - the same 24-byte prefix the emulated
	 * handler builds below. The RPC-level rpc_result was already checked
	 * by gsp_phys_backend_rpc().
	 */
	if (!rsp || rsp_len < host_hdr)
		goto fallback;
	memcpy(&out_status, (u8 *)rsp + 12, 4);
	memcpy(&out_params_size, (u8 *)rsp + 16, 4);
	if (out_status != 0 ||
	    out_params_size > rsp_len - host_hdr ||
	    out_params_size > reply_data_len - guest_hdr)
		goto fallback;

	/* Build the guest reply using guest_hdr (24B for 570, 40B for 575..610+). */
	memcpy(reply + 0, &req->hClient, 4);
	memcpy(reply + 4, &req->hObject, 4);
	memcpy(reply + 8, &req->cmd, 4);
	memcpy(reply + 12, &out_status, 4);
	memcpy(reply + 16, &out_params_size, 4);
	memcpy(reply + 20, &req->flags, 4);
	if (guest_hdr > 24u && req_raw)
		memcpy(reply + 24, req_raw + 24, guest_hdr - 24u);
	if (out_params_size)
		memcpy(reply + guest_hdr, (u8 *)rsp + host_hdr, out_params_size);
	kfree(rsp);
	kfree(snap);

	if (gsp_rm_send(ctx, GSPRM_RPC_FUNC_GSP_RM_CONTROL, sequence, 0,
			reply, guest_hdr + out_params_size)) {
		nv_vgpu_err(ctx->vgpu, "vgsp-rm: RM_CONTROL forward reply send failed cmd=0x%x",
			    req->cmd);
		rm->ctrl_fwd_fallback++;
	} else {
		rm->ctrl_fwd_ok++;
	}
	gsp_rm_ctrl_forward_note(ctx);
	return true;

fallback:
	kfree(rsp);
	kfree(snap);
	rm->ctrl_fwd_fallback++;
	gsp_rm_ctrl_forward_note(ctx);
	return false;
}

/*
 * r489: a GSP_RM_CONTROL reply whose rpc record exceeds the driver's
 * pRpc->maxRpcSize must be sent with the GSP's continuation-record protocol
 * (nv gsp_rpc.c _rpcWriteContinuationEntries): the FIRST record carries
 * exactly maxRpcSize bytes of [rpc header + ctrl header + params]; each
 * following NV_VGPU_MSG_FUNCTION_CONTINUATION_RECORD record carries up to
 * maxRpcSize - sizeof(hdr) bytes of the remainder. The driver's
 * _issueRpcLarge consumes the first frame as min(bufSize, maxRpcSize) and
 * then requires one continuation record per remaining chunk - without them
 * it times out ("rpcRecvPoll timedout for fn 71 continuation record") and
 * the control fails (NV_ERR_INVALID_PARAMETER), which is how the GL VASpace
 * construction died on cmd 0x2080a0a4 (paramsSize 67392 > maxRpcSize).
 *
 * maxRpcSize is the guest driver's GSP_MSG_QUEUE_RPC_SIZE_MAX; the value is
 * pinned by the driver's own arithmetic: for the 0x2080a0a4 reply
 * (full_param_size = 32 + 24 + 67392 = 67448) it reported remainingSize
 * 0x940 = 2368 after the first frame, i.e. maxRpcSize = 67448 - 2368 =
 * 65080. A build whose constant differs shows up immediately as a
 * mismatched continuation count in the guest log; adjust here.
 */
#define GSPRM_CRM_CONT_MAXRPC	65080u

static int gsp_rm_send_rm_control(struct gsp_emu_context *ctx, u32 sequence,
				  const void *data, u32 data_len)
{
	u32 total = sizeof(struct gsprm_rpc_header) + data_len;
	const u8 *p = data;
	u32 off = 0;
	int ret;

	if (total <= GSPRM_CRM_CONT_MAXRPC)
		return gsp_rm_send(ctx, GSPRM_RPC_FUNC_GSP_RM_CONTROL,
				   sequence, 0, data, data_len);

	/* Frame 1: rpc.length = maxRpcSize. */
	ret = gsp_rm_send(ctx, GSPRM_RPC_FUNC_GSP_RM_CONTROL, sequence, 0,
			  p, GSPRM_CRM_CONT_MAXRPC -
			     sizeof(struct gsprm_rpc_header));
	if (ret)
		return ret;
	off = GSPRM_CRM_CONT_MAXRPC - sizeof(struct gsprm_rpc_header);

	/* Continuations: rpc.length = hdr + chunk. */
	while (off < data_len) {
		u32 chunk = data_len - off;

		if (chunk > GSPRM_CRM_CONT_MAXRPC -
			    sizeof(struct gsprm_rpc_header))
			chunk = GSPRM_CRM_CONT_MAXRPC -
				sizeof(struct gsprm_rpc_header);
		if ((ctx->rm_emu && ctx->rm_emu->cont_seq_inc) ||
		    (ctx->vgpu && ctx->vgpu->is_gb10b))
			sequence++;
		ret = gsp_rm_send(ctx, GSPRM_RPC_FUNC_CONTINUATION_RECORD,
				  sequence, 0, p + off, chunk);
		if (ret)
			return ret;
		off += chunk;
	}
	return 0;
}

/*
 * r1784: sanitise the live-GSP KGR ctx-buffer snapshot.
 *
 * The mode-35 boot capture asks the physical GSP the real client's
 * KGR_GET_CONTEXT_BUFFERS_INFO (0x20800a32) and stores the raw reply. The
 * physical RM reports NV_U32_MAX for engine IDs Turing does not support
 * (grDiscoverCtxBufferSize); the guest's kgraphicsSetCtxBufferInfo /
 * kgrctxAlloc*CtxBuffer treat that as a 0xFFFFFFFF-byte buffer and round it
 * up to exactly 4 GiB in the page-count computation. That is the transient
 * guest-sysmem spike (MemFree 11.3 GB -> ~2.7 GB) that stalls/OOMs GZDoom at
 * V_Init.  r1781/8c7bf295 fixed the *emulated* handler to report 0/0 for
 * those IDs, but gsp_rm_kgr_snap_serve() runs before the switch and served
 * the un-sanitised physical table, reintroducing the spike whenever the
 * mode-35 lane is active (gsp_phys_rmcall_gr_promote=35). Clamp the
 * NV_U32_MAX size/alignment entries to 0 here, the same "not supported"
 * convention the emulated handler uses; if the reply is not the expected
 * 8x26 table, decline the snapshot so the emulated handler answers.
 */
static bool gsp_rm_kgr_snap_ctxbuf_sanitize = true;
vgsp_dbg_param_named(kgr_snap_ctxbuf_sanitize,
		   gsp_rm_kgr_snap_ctxbuf_sanitize, bool, 0644);
vgsp_dbg_param_desc(kgr_snap_ctxbuf_sanitize,
	"Clamp NV_U32_MAX entries in the live-GSP KGR ctx-buffer snapshot to 0 (default 1; 0 = legacy physical bytes)");

static bool gsp_rm_kgr_snap_sanitize_ctxbuf(struct gsp_emu_context *ctx,
					    u32 cmd, u8 *out_params, u32 n)
{
	struct tu104_gr_get_context_buffers_info_params *info;
	u32 e, i, clamped = 0;

	if (cmd != TU104_CTRL_STATIC_KGR_GET_CONTEXT_BUFFERS_INFO)
		return true;
	if (!READ_ONCE(gsp_rm_kgr_snap_ctxbuf_sanitize))
		return true;
	if (n != sizeof(*info))
		return false;

	info = (struct tu104_gr_get_context_buffers_info_params *)out_params;
	for (e = 0; e < TU104_CTX_GPU_MAX_ENGINES; e++) {
		for (i = 0; i < TU104_CTX_ENGINE_ID_COUNT; i++) {
			struct tu104_ctx_buffer_info *b =
				&info->engineContextBuffersInfo[e].engine[i];

			if (b->size != ~0u && b->alignment != ~0u)
				continue;
			b->size = 0;
			b->alignment = 0;
			clamped++;
		}
	}
	if (clamped)
		nv_vgpu_info(ctx->vgpu,
			     "vgsp-rm: KGR ctxbuf snapshot: clamped %u NV_U32_MAX entr%s to 0 (r1784)",
			     clamped, clamped == 1 ? "y" : "ies");
	return true;
}

/*
 * Real-GSP KGR static-data snapshots (mode-35 boot capture; see
 * gsp_phys_kgr_snap_get in gsp_phys_booter.c). The physical backend asks the
 * live GSP the real client's KGR query set at boot and retains the replies;
 * serve the identical bytes for the same commands so the guest's GL/3D stack
 * reads the device's true GR static values. Concrete consumer: the X
 * driver's 3D-engine selection maps GR_GET_INFO index SM_VERSION (0x0c)
 * through a table and fails with "Failed to select a 3D engine" when it
 * reads back as SM_VERSION_NONE (0); the live GSP's KGR_GET_INFO reply
 * carries the real value (0x75 on TU104). Returns true when the reply was
 * served from the snapshot (out_params_size set); false falls through to the
 * emulated handler unchanged.
 */
static bool gsp_rm_kgr_snap_serve(struct gsp_emu_context *ctx, u32 cmd,
				  u32 req_params_size,
				  u8 *out_params, u32 out_len,
				  u32 *out_params_size)
{
	u32 n = 0;
	int ret;

	ret = gsp_phys_kgr_snap_get(cmd, out_params, out_len, &n);
	if (ret || !n)
		return false;

	/*
	 * Require an exact struct size match so a 570 host snapshot is never
	 * handed to a 575..610+ guest expecting a wider KGR table layout.
	 */
	if (n != req_params_size)
		return false;

	/*
	 * r1784: never hand the guest the physical table's NV_U32_MAX
	 * "not supported" entries (4 GiB rounding at V_Init).
	 */
	if (!gsp_rm_kgr_snap_sanitize_ctxbuf(ctx, cmd, out_params, n))
		return false;

	*out_params_size = n;
	nv_vgpu_info(ctx->vgpu,
		     "vgsp-rm: KGR cmd=0x%x served from the real-GSP snapshot (%u bytes)",
		     cmd, n);
	return true;
}


/*
 * ============================================================
 * vGPU virtual display (NVA083 GRID_DISPLAYLESS + NVA080 VGPU)
 *
 * The X driver's virtual display HAL (disp/virtual/nv_virtual.c in the
 * userspace driver) is selected when the GPU class list advertises
 * NVA083_GRID_DISPLAYLESS.  It hands the guest's own scanout surface to
 * the host through NVA080 VGPU_DISPLAY_SET_SURFACE_PROPERTIES and reads
 * the virtual head parameters through NVA083:
 *
 *   A083/0x01 GET_NUM_HEADS          {numHeads, maxNumHeads}
 *   A083/0x02 GET_MAX_RESOLUTION     {headIndex, maxH, maxV}
 *   A083/0x03 GET_DEFAULT_EDID       {pEdid, edidSize, connector}
 *   A083/0x04 IS_ACTIVE              {NvBool isDisplayActive}
 *   A083/0x05 IS_CONNECTED           {NvU32 isDisplayConnected}
 *   A083/0x06 GET_MAX_PIXELS         {NvU64 maxPixels}
 *   A080/0x0103 SET_SURFACE_PROPERTIES (76-byte surface description)
 *   A080/0x0104 CLEANUP_SURFACE
 *   A080/0x0301 VGPU_GET_CONFIG      (caps; all-zero = no optional features)
 *
 * The class list reply is a TU104 list (the GPU this vGPU presents) with
 * NVA083 added, so the virtual HAL is tried before the physical EVO HAL.
 * The surface is recorded in the display engine, which presents it through
 * the emulated BAR1 scanout window when its backing guest memory resolves
 * through the RM memory-object table.  Everything here is host-side
 * emulation; the guest driver stays unmodified.
 * ============================================================
 */

#define GSPRM_VGPU_CTRL_GET_CLASSLIST_V2	0x800292
#define GSPRM_VGPU_CTRL_GET_VIRT_MODE		0x800289
#define GSPRM_VGPU_CTRL_SET_SURFACE		0xa0800103
#define GSPRM_VGPU_CTRL_CLEANUP_SURFACE		0xa0800104
#define GSPRM_VGPU_CTRL_VGPU_GET_CONFIG		0xa0800301
#define GSPRM_VGPU_CTRL_GET_NUM_HEADS		0xa0830101
#define GSPRM_VGPU_CTRL_GET_MAX_RESOLUTION	0xa0830102
#define GSPRM_VGPU_CTRL_GET_DEFAULT_EDID	0xa0830103
#define GSPRM_VGPU_CTRL_IS_ACTIVE		0xa0830104
#define GSPRM_VGPU_CTRL_IS_CONNECTED		0xa0830105
#define GSPRM_VGPU_CTRL_GET_MAX_PIXELS		0xa0830106

#define GSPRM_VGPU_MAX_H_RES			1920
#define GSPRM_VGPU_MAX_V_RES			1080
#define GSPRM_VGPU_MAX_PIXELS			0x4000000ULL

/* TU104 class list (compiled driver list) + NVA083_GRID_DISPLAYLESS. */
static const u32 gsp_rm_vgpu_classlist[] = {
	0x0000c365,	/* ACCESS_COUNTER_NOTIFY_BUFFER */
	0x00009067,	/* FERMI_CONTEXT_SHARE_A */
	0x0000902d,	/* FERMI_TWOD_A */
	0x000090f1,	/* FERMI_VASPACE_A */
	0x0000844c,	/* G84_PERFBUFFER */
	0x00009072,	/* GF100_DISP_SW */
	0x000090ec,	/* GF100_HDACODEC */
	0x000090e7,	/* GF100_SUBDEVICE_INFOROM */
	0x000090e6,	/* GF100_SUBDEVICE_MASTER */
	0x00009074,	/* GF100_TIMED_SEMAPHORE_SW */
	0x00009096,	/* GF100_ZBC_CLEAR */
	0x0000c076,	/* GP100_UVM_SW */
	0x0000a06c,	/* KEPLER_CHANNEL_GROUP_A */
	0x0000a080,	/* KEPLER_DEVICE_VGPU */
	0x0000a140,	/* KEPLER_INLINE_TO_MEMORY_B */
	0x0000c369,	/* MMU_FAULT_BUFFER */
	0x00000060,	/* NV0060_SYNC_GPU_BOOST */
	0x00000040,	/* NV01_MEMORY_LOCAL_USER */
	0x00000070,	/* NV01_MEMORY_VIRTUAL */
	0x00000073,	/* NV04_DISPLAY_COMMON */
	0x0000007d,	/* NV04_SOFTWARE_TEST */
	0x00005080,	/* NV50_DEFERRED_API_CLASS */
	0x000050a0,	/* NV50_MEMORY_VIRTUAL */
	0x0000503b,	/* NV50_P2P */
	0x0000503c,	/* NV50_THIRD_PARTY_P2P */
	0x0000a081,	/* NVA081_VGPU_CONFIG */
	0x0000a083,	/* NVA083_GRID_DISPLAYLESS (enables the virtual HAL) */
	0x0000a084,	/* NVA084_KERNEL_HOST_VGPU_DEVICE */
	0x000c371,	/* NVC371_DISP_SF_USER */
	0x0000c372,	/* NVC372_DISPLAY_SW */
	0x0000c4b0,	/* NVC4B0_VIDEO_DECODER */
	0x0000c4b7,	/* NVC4B7_VIDEO_ENCODER */
	0x0000c570,	/* NVC570_DISPLAY */
	0x0000c573,	/* NVC573_DISP_CAPABILITIES */
	0x0000c57a,	/* NVC57A_CURSOR_IMM_CHANNEL_PIO */
	0x0000c57b,	/* NVC57B_WINDOW_IMM_CHANNEL_DMA */
	0x0000c57d,	/* NVC57D_CORE_CHANNEL_DMA */
	0x0000c57e,	/* NVC57E_WINDOW_CHANNEL_DMA */
	0x000000de,	/* RM_USER_SHARED_DATA */
	0x0000c597,	/* TURING_A */
	0x0000c46f,	/* TURING_CHANNEL_GPFIFO_A */
	0x0000c5c0,	/* TURING_COMPUTE_A */
	0x0000c5b5,	/* TURING_DMA_COPY_A */
	0x0000c461,	/* TURING_USERMODE_A */
	0x0000c36f,	/* VOLTA_CHANNEL_GPFIFO_A */
	0x0000c361,	/* VOLTA_USERMODE_A */
};

/*
 * One virtual DVI-D head, 1920x1080@60 detailed timing + 1280x720 standard
 * timing.  Used only when the guest has no CustomEDID override; the X config
 * in this campaign sets CustomEDID because the A083 EDID reply carries a
 * client pointer this emulation cannot dereference.
 */
static const u8 gsp_rm_vgpu_edid[128] = {
	0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00, 0x3a, 0xc4, 0x01, 0x00,
	0x01, 0x00, 0x00, 0x00, 0x01, 0x1e, 0x01, 0x03, 0x80, 0x34, 0x1e, 0x78,
	0x02, 0xee, 0x95, 0xa3, 0x55, 0x4f, 0xa8, 0x26, 0x0f, 0x50, 0x54, 0x00,
	0x00, 0x00, 0xd1, 0xc0, 0x81, 0xc0, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01,
	0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x02, 0x3a, 0x80, 0x18, 0x71, 0x38,
	0x2d, 0x40, 0x58, 0x2c, 0x45, 0x00, 0xfd, 0x1e, 0x11, 0x00, 0x00, 0x1a,
	0x00, 0x00, 0x00, 0xfc, 0x00, 0x56, 0x47, 0x50, 0x55, 0x20, 0x56, 0x49,
	0x52, 0x54, 0x55, 0x41, 0x4c, 0x0a, 0x00, 0x00, 0x00, 0xfd, 0x00, 0x32,
	0x4b, 0x1e, 0x53, 0x00, 0x0f, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xdc,
};

static u32 gsp_rm_vgpu_classlist_reply(u8 *rp, u32 params_size,
				       bool include_vgpu)
{
	u32 maxn = params_size >= 4 ? (params_size - 4) / 4 : 0;
	u32 i, n = 0;

	if (params_size < 4)
		return 0;
	for (i = 0; i < (u32)ARRAY_SIZE(gsp_rm_vgpu_classlist) && n < maxn; i++) {
		u32 cls = gsp_rm_vgpu_classlist[i];

		if (!include_vgpu && cls >= 0xa080u && cls <= 0xa084u)
			continue;
		memcpy(rp + 4 + n * 4, &cls, 4);
		n++;
	}
	memcpy(rp, &n, 4);
	return n;
}

/*
 * Resolve the SET_SURFACE_PROPERTIES hMemory handle.  GSP-allocated sysmem
 * objects carry their guest PA; kernel-local vidheap objects do not, and the
 * control still succeeds (the surface metadata is recorded, present is
 * skipped).  Never synthesize a PA.
 */
static u64 gsp_rm_vgpu_surface_gpa(struct gsp_rm_emu *rm, u32 h_client,
				   u32 h_memory, u32 offset)
{
	struct gsp_rm_mem_object *e;
	u32 i;

	e = gsp_rm_mem_object_find(rm, h_client, h_memory);
	if (!e) {
		for (i = 0; i < rm->mem_objects_n; i++) {
			if (rm->mem_objects[i].valid &&
			    rm->mem_objects[i].h_object == h_memory) {
				e = &rm->mem_objects[i];
				break;
			}
		}
	}
	if (!e)
		return 0;
	if (e->address_space == GSPRM_MEM_AS_SYSMEM)
		return e->base + offset;
	return 0;
}

static void gsp_rm_handle_vgpu_surface(struct gsp_emu_context *ctx,
				       const struct gsp_rm_control_req *req,
				       const u8 *pp, u8 *rp,
				       u32 *out_status,
				       u32 *out_params_size)
{
	struct gsp_rm_emu *rm = ctx->rm_emu;
	struct gsp_disp_surface s;
	u32 v[19] = { 0 };
	u32 n = min_t(u32, req->paramsSize, sizeof(v));

	memset(&s, 0, sizeof(s));
	memcpy(v, pp, n);
	s.head = v[0];
	s.is_primary = v[1];
	s.h_memory = v[2];
	s.offset = v[3];
	s.layout = v[4];
	s.block_height = v[5];
	s.pitch = v[6];
	s.format = v[7];
	s.width = v[8];
	s.height = v[9];
	s.rect_width = v[12];
	s.rect_height = v[13];
	s.size = v[14];
	s.gpa = gsp_rm_vgpu_surface_gpa(rm, req->hClient, s.h_memory,
					s.offset);
	gsp_disp_engine_surface_set(ctx->vgpu, &s);
	*out_status = 0;
	*out_params_size = 0;
}

static bool gsp_rm_log_ffff_param;
vgsp_dbg_param_named(gsp_rm_log_ffff, gsp_rm_log_ffff_param, bool, 0644);
vgsp_dbg_param_desc(gsp_rm_log_ffff,
	"Log every RM_CONTROL reply carrying a 0xFFFFFFFF word in its params (default 0, read-only)");

static bool gsp_rm_vgpu_ctrl_log = 1;
vgsp_dbg_param_named(vgpu_ctrl_log, gsp_rm_vgpu_ctrl_log, bool, 0644);
vgsp_dbg_param_desc(vgpu_ctrl_log,
	"Log every NVA080/NVA081/NVA084 control the guest RM forwards (default 1, read-only)");

static bool gsp_rm_gb10b_ctrl_should_forward(u32 cmd, bool is_gb10b)
{
	u32 cls = (cmd >> 16) & 0xffffu;

	if (!is_gb10b && (cmd == 0x20801303u || cmd == 0x20800a6cu))
		return false;

	/* Never forward host-disruptive or guest-DMA-mutating controls. */
	switch (cmd) {
	case 0x00801813u: /* DMA_SET_PAGE_DIRECTORY */
	case 0x00801814u: /* DMA_UNSET_PAGE_DIRECTORY */
	case 0x0080180fu: /* DMA_UPDATE_PDE_2 */
	case 0x20800150u: /* INTERNAL_FBSR_INIT */
	case 0x20800a9au: /* PERF_BOOST_SET_2X */
	case 0x20800aa0u: /* PERF_BOOST_SET_3X */
	case 0x20800aa1u: /* PERF_BOOST_CLEAR_3X */
	case 0x2080205bu: /* PERF_SET_POWERSTATE */
	case 0x20802092u: /* PERF_SET_AUX_POWER_STATE */
	case 0x20800161u: /* GPU_RESET */
	case 0x20800a4cu: /* INTERNAL_DISPLAY_PRE_UNIX_CONSOLE */
	case 0x20800ac6u: /* INTERNAL_INIT_BRIGHTC_STATE_LOAD (backlight, host-display) */
	case 0x20800a0fu: /* INTERNAL_UVM_GET_ACCESS_CNTR_BUFFER_ENABLED (R620+, 0 = disabled) */
	case 0x20800aa2u: /* INTERNAL_STATIC_GRMGR_GET_SKYLINE_INFO (R620+ MIG, validEntries=0) */
	case 0x2080012fu: /* GPU_QUERY_ECC_STATUS (size grew in R620; 0FB/vGPU ECC disabled) */
	case 0x20802a04u: /* CE_SET_PCE_LCE_CONFIG (host-mutating) */
	case 0x20802a05u: /* CE_UPDATE_PCE_LCE_MAPPINGS (host-mutating) */
	case 0x20802a0du: /* CE_UPDATE_PCE_LCE_MAPPINGS_V2 (host-mutating, R620+) */
	case 0x20802a0fu: /* INTERNAL_CE_GET_PCE_CONFIG_FOR_LCE_TYPE (R620+) */
	case 0x20802a11u: /* CE_GET_DECOMP_LCE_MASK (R620+) */
	case 0x20802a12u: /* CE_IS_DECOMP_LCE_ENABLED (R620+) */
	case 0x20802a13u: /* INTERNAL_CE_GET_PCE_CONFIG_FOR_LCE_MIG_GPU_INSTANCE (R620+) */
	case 0x20800afeu: /* INTERNAL_INIT_USER_SHARED_DATA (guest DMA addr) */
	case 0x20800affu: /* INTERNAL_USER_SHARED_DATA_SET_DATA */
	case 0x20800ab3u: /* INTERNAL_CCU_MAP (guest DMA phyAddr - wedges GB202 GSP) */
	case 0x20800ab4u: /* INTERNAL_CCU_UNMAP (paired guest CCU unmap) */
	/* INTERNAL_NVLINK_* controls (vGPU mdevs expose no physical NVLink): */
	case 0x20800a21u: /* INTERNAL_NVLINK_ENABLE_NVLINK_PEER */
	case 0x20800a24u: /* INTERNAL_NVLINK_CORE_CALLBACK */
	case 0x20800a25u: /* INTERNAL_NVLINK_UPDATE_REMOTE_LOCAL_SID */
	case 0x20800a29u: /* INTERNAL_NVLINK_GET_ALI_ENABLED */
	case 0x20800a42u: /* INTERNAL_NVLINK_UPDATE_HSHUB_MUX */
	case 0x20800a4eu: /* INTERNAL_NVLINK_PRE_SETUP_NVLINK_PEER */
	case 0x20800a50u: /* INTERNAL_NVLINK_POST_SETUP_NVLINK_PEER */
	case 0x20800a5fu: /* INTERNAL_NVLINK_REMOVE_NVLINK_MAPPING */
	case 0x20800a62u: /* INTERNAL_NVLINK_SAVE_RESTORE_HSHUB_STATE */
	case 0x20800a64u: /* INTERNAL_NVLINK_PROGRAM_BUFFERREADY */
	case 0x20800a78u: /* INTERNAL_NVLINK_UPDATE_CURRENT_CONFIG */
	case 0x20800a7du: /* INTERNAL_NVLINK_UPDATE_PEER_LINK_MASK */
	case 0x20800a82u: /* INTERNAL_NVLINK_UPDATE_LINK_CONNECTION */
	case 0x20800a83u: /* INTERNAL_NVLINK_ENABLE_LINKS_POST_TOPOLOGY */
	case 0x20800a84u: /* INTERNAL_NVLINK_PRE_LINK_TRAIN_ALI */
	case 0x20800a85u: /* INTERNAL_NVLINK_GET_LINK_MASK_POST_RX_DET */
	case 0x20800a86u: /* INTERNAL_NVLINK_LINK_TRAIN_ALI */
	case 0x20800a87u: /* INTERNAL_NVLINK_GET_NVLINK_DEVICE_INFO */
	case 0x20800a8eu: /* INTERNAL_NVLINK_GET_IOCTRL_DEVICE_INFO */
	case 0x20800a8fu: /* INTERNAL_NVLINK_PROGRAM_LINK_SPEED */
	case 0x20800a90u: /* INTERNAL_NVLINK_ARE_LINKS_TRAINED */
	case 0x20800a91u: /* INTERNAL_NVLINK_RESET_LINKS */
	case 0x20800a92u: /* INTERNAL_NVLINK_DISABLE_DL_INTERRUPTS */
	case 0x20800a93u: /* INTERNAL_NVLINK_GET_LINK_AND_CLOCK_INFO */
	case 0x20800a94u: /* INTERNAL_NVLINK_SETUP_NVLINK_SYSMEM */
	case 0x20800a95u: /* INTERNAL_NVLINK_PROCESS_FORCED_CONFIGS */
	case 0x20800a96u: /* INTERNAL_NVLINK_SYNC_NVLINK_SHUTDOWN_PROPS */
	case 0x20800a97u: /* INTERNAL_NVLINK_ENABLE_SYSMEM_NVLINK_ATS */
	case 0x20800aabu: /* INTERNAL_NVLINK_HSHUB_GET_SYSMEM_NVLINK_MASK */
	case 0x20800aadu: /* INTERNAL_NVLINK_ENABLE_COMPUTE_PEER_ADDR */
	case 0x20800aaeu: /* INTERNAL_NVLINK_GET_SET_NVSWITCH_FABRIC_ADDR */
	case 0x20800aeau: /* INTERNAL_NVLINK_POST_FATAL_ERROR_RECOVERY */
	case 0x20800b01u: /* INTERNAL_NVLINK_REPLAY_SUPPRESSED_ERRORS */
	case 0x20800301u: /* EVENT_SET_NOTIFICATION (guest event handle) */
	case 0x20800302u: /* EVENT_SET_TRIGGER (guest event handle) */
	case 0x20800303u: /* EVENT_SET_MEMORY_NOTIFIES */
	case 0x20800304u: /* EVENT_SET_SEMAPHORE_MEMORY */
	case 0x20800a4du: /* INTERNAL_DISPLAY_POST_UNIX_CONSOLE */
	case 0x20800a65u: /* INTERNAL_GR_INIT_CTXSW_BUFFERS */
	case 0x20800a66u: /* INTERNAL_MEMDESC_SET */
	case 0x2080012bu: /* GPU_PROMOTE_CTX (guest channel/ctx handles) */
	case 0x2080012cu: /* GPU_EVICT_CTX (guest channel/ctx handles) */
	case 0x20800a9fu: /* INTERNAL_GMMU_COPY_RESERVED_SPLIT_GVASPACE_PDES_TO_SERVER */
	case 0x20800a9eu: /* INTERNAL_GMMU_* guest VAS */
	case 0x20800a9bu: /* INTERNAL_MMU_FAULT_BUFFER_SETUP (guest DMA addr) */
	case 0x20800a9cu: /* INTERNAL_MMU_ACCESS_COUNTER_* */
	case 0x20800a9du: /* INTERNAL_MMU_* */
	case 0x20801210u: /* GR_SET_CTXSW_PREEMPTION_MODE */
	case 0x00801809u: /* DMA_FLUSH */
	case 0x0080180cu: /* DMA_INVALIDATE_TLB */
	case 0x00802009u: /* DEVICE_SCHED */
	case 0x20801360u: /* FB_GET_CARVEOUT_REGION_INFO (host-only carveout) */
	case 0x2080a613u: /* PERF telemetry poll (times out 4s on 0FB GB10B) */
		return false;
	default:
		break;
	}

	/*
	 * vGPU mdevs do not expose physical NVLink bridges (0x208030xx). On
	 * NVLink-capable consumer/pro boards (RTX 3090/3090 Ti/A6000) R580+
	 * guests send resized NVLINK_SYNC_LINK_MASKS / _INIT controls that fail
	 * with 0x1f against 570.144 GSP-RM; answer them locally as NV_OK/no-links.
	 */
	if ((cmd & 0xffffff00u) == 0x20803000u)
		return false;

	/*
	 * Never forward PMGR legacy non-privileged telemetry/sensor polls
	 * (0x2080a6xx, e.g. 0x2080a613/0x2080a637 from nvidia-smi): on 0FB GB10B
	 * they flood async status records and time out (4s / 0x65), risking
	 * status-queue desync or GSP-RM unload wedge.
	 */
	if (cls == 0x2080u && ((cmd >> 8) & 0xffu) == 0xa6u)
		return false;

	/* Forward subdevice (0x2080), device (0x0080), and root (0x0000) queries. */
	return (cls == 0x2080u || cls == 0x0080u || cls == 0x0000u);
}

static bool gsp_rm_floorsweep_decode(u32 sz, u32 *max_gpc, u32 *max_tpc,
				     bool *has_tail)
{
	switch (sz) {
	case 2304u:
		*max_gpc = 12u;
		*max_tpc = 10u;
		*has_tail = false;
		return true;
	case 2368u:
		*max_gpc = 12u;
		*max_tpc = 10u;
		*has_tail = true;
		return true;
	case 2944u:
		*max_gpc = 16u;
		*max_tpc = 10u;
		*has_tail = false;
		return true;
	case 3008u:
		*max_gpc = 16u;
		*max_tpc = 10u;
		*has_tail = true;
		return true;
	case 5504u:
		*max_gpc = 32u;
		*max_tpc = 10u;
		*has_tail = false;
		return true;
	case 5568u:
		*max_gpc = 32u;
		*max_tpc = 10u;
		*has_tail = true;
		return true;
	case 10624u:
		*max_gpc = 64u;
		*max_tpc = 10u;
		*has_tail = false;
		return true;
	case 10688u:
		*max_gpc = 64u;
		*max_tpc = 10u;
		*has_tail = true;
		return true;
	case 10784u:
		*max_gpc = 64u;
		*max_tpc = 15u;
		*has_tail = false;
		return true;
	case 10848u:
		*max_gpc = 64u;
		*max_tpc = 15u;
		*has_tail = true;
		return true;
	case 11328u:
		*max_gpc = 64u;
		*max_tpc = 32u;
		*has_tail = false;
		return true;
	case 11392u:
		*max_gpc = 64u;
		*max_tpc = 32u;
		*has_tail = true;
		return true;
	default:
		return false;
	}
}

/*
 * Copy the parameters of a control (src_len bytes present of src_sz) to the
 * size that is tried on the host (dst_sz, zeroed). Returns false if they do not
 * fit in that size.
 */
static bool gsp_rm_copy_ctrl_request(u32 cmd, const u8 *src, u32 src_len,
				     u32 src_sz, u8 *dst, u32 dst_sz)
{
	/*
	 * GPU_GET_INFO_V2: {u32 listSize, {u32 index, u32 data}[]}. The list
	 * must fit in the guest's buffer and in the size tried on the host.
	 */
	if (cmd == 0x20800102u) {
		u32 n = 0;

		if (src_len >= 4u)
			memcpy(&n, src, 4);
		if (dst_sz < 4u || n > (dst_sz - 4u) / 8u ||
		    (src_len >= 4u && n > (src_len - 4u) / 8u))
			return false;
	}

	if (src_len)
		memcpy(dst, src, min(src_len, dst_sz));

	/* MSENC_GET_CAPS_V2: {u8 caps[4 or 6], u32 instanceId} */
	if (cmd == 0x00801b02u &&
	    ((src_sz == 8u && dst_sz == 12u) ||
	     (src_sz == 12u && dst_sz == 8u))) {
		memset(dst + 4, 0, dst_sz - 4u);
		if (src_len >= src_sz)
			memcpy(dst + dst_sz - 4u, src + src_sz - 4u, 4);
	}
	return true;
}

/*
 * Translate version-sensitive control payloads between a host physical GSP-RM
 * reply (src, src_sz) and a guest OpenRM expecting req_sz bytes (570..610+).
 * Returns true if translated into dst (dst_sz = req_sz); false means copy verbatim.
 */
static bool gsp_rm_translate_ctrl_reply(u32 cmd, const u8 *src, u32 src_sz,
					u8 *dst, u32 req_sz)
{
	if (src_sz == req_sz)
		return false;

	if (cmd == TU104_CTRL_INTERNAL_INTR_GET_KERNEL_TABLE &&
	    src_sz >= 2068u && req_sz >= 2068u) {
		memset(dst, 0, req_sz);
		memcpy(dst, src, 2052u); /* tableLen + table[128] */
		if (src_sz < 2112u && req_sz >= 2112u) {
			/* 570/575 {u8 start, u8 end} @ +2052 -> 580..621 u64 mask @ +2056 */
			u32 c;

			for (c = 0; c < 7u; c++) {
				u8 s = src[2052u + c * 2u];
				u8 e = src[2052u + c * 2u + 1u];
				u64 mask = 0;

				if (s != 0xffu && e != 0xffu && s <= e && e < 64u) {
					u32 b;

					for (b = s; b <= e; b++)
						mask |= 1ULL << b;
				}
				memcpy(dst + 2056u + c * 8u, &mask, 8);
			}
			if (req_sz >= 2128u) {
				u32 dis_gin = 511u;

				memcpy(dst + 2120u, &dis_gin, 4);
			}
			return true;
		}
		if (src_sz >= 2112u && req_sz >= 2112u) {
			/* 580..610 (2112 B) <-> 620+ (2128 B) */
			u32 copy_masks = (min(src_sz, req_sz) >= 2128u) ? 64u : 56u;

			memcpy(dst + 2056u, src + 2056u, copy_masks);
			if (req_sz >= 2128u) {
				u32 dis_gin = 511u;

				if (src_sz >= 2128u)
					memcpy(&dis_gin, src + 2120u, 4);
				memcpy(dst + 2120u, &dis_gin, 4);
			}
			return true;
		}
		if (src_sz >= 2112u && req_sz < 2112u) {
			/* 580..621 u64 mask @ +2056 -> 570/575 {u8 start, u8 end} @ +2052 */
			u32 c;

			for (c = 0; c < 7u; c++) {
				u64 mask = 0;
				u8 s = 0xffu, e = 0xffu;

				memcpy(&mask, src + 2056u + c * 8u, 8);
				if (mask) {
					s = (u8)__ffs64(mask);
					e = (u8)__fls(mask);
				}
				dst[2052u + c * 2u] = s;
				dst[2052u + c * 2u + 1u] = e;
			}
			return true;
		}
	}

	/* MSENC_GET_CAPS_V2: {u8 caps[4 or 6], u32 instanceId} */
	if (cmd == 0x00801b02u &&
	    ((src_sz == 8u && req_sz == 12u) ||
	     (src_sz == 12u && req_sz == 8u))) {
		memset(dst, 0, req_sz);
		memcpy(dst, src, 4u);
		memcpy(dst + req_sz - 4u, src + src_sz - 4u, 4u);
		return true;
	}

	if (cmd == TU104_CTRL_FIFO_GET_DEVICE_INFO_TABLE &&
	    ((src_sz == 3212u && req_sz == 3468u) ||
	     (src_sz == 3468u && req_sz == 3212u))) {
		u32 s_ent = (src_sz == 3468u) ? 108u : 100u;
		u32 d_ent = (req_sz == 3468u) ? 108u : 100u;
		u32 s_tail = (src_sz == 3468u) ? 72u : 64u;
		u32 d_tail = (req_sz == 3468u) ? 72u : 64u;
		u32 nent = 0, i;

		memset(dst, 0, req_sz);
		memcpy(dst, src, 12u);
		memcpy(&nent, src + 4u, 4);
		if (nent > 32u)
			nent = 32u;
		for (i = 0; i < nent; i++) {
			const u8 *sp = src + 12u + i * s_ent;
			u8 *dp = dst + 12u + i * d_ent;

			memcpy(dp, sp, 64u);             /* engineData[0..15] */
			memcpy(dp + d_tail, sp + s_tail, 36u); /* pbdmaIds + faultIds + numPbdmas + name */
		}
		return true;
	}

	if (cmd == TU104_CTRL_INTERNAL_DISPLAY_GET_STATIC_INFO &&
	    ((src_sz == 36u && req_sz == 32u) || (src_sz == 32u && req_sz == 36u))) {
		memset(dst, 0, req_sz);
		memcpy(dst, src, 8);
		if (src_sz == 36u && req_sz == 32u)
			memcpy(dst + 8, src + 12, 24);
		else
			memcpy(dst + 12, src + 8, 24);
		return true;
	}

	if (cmd == TU104_CTRL_STATIC_KGR_GET_GLOBAL_SM_ORDER &&
	    (src_sz % 8u) == 0u && (req_sz % 8u) == 0u) {
		u32 s_per = src_sz / 8u, d_per = req_sz / 8u;
		u32 s_smb = (s_per > 4u) ? (s_per - 4u) : 0u;
		u32 d_smb = (d_per > 4u) ? (d_per - 4u) : 0u;
		u32 s_max = (s_smb >= 512u * 12u && (s_smb % 512u) == 0u) ? 512u : 240u;
		u32 d_max = (d_smb >= 512u * 12u && (d_smb % 512u) == 0u) ? 512u : 240u;
		u32 s_ent = s_max ? (s_smb / s_max) : 0u;
		u32 d_ent = d_max ? (d_smb / d_max) : 0u;
		u32 e, k;

		if (s_ent >= 12u && d_ent >= 12u) {
			memset(dst, 0, req_sz);
			for (e = 0; e < 8u; e++) {
				const u8 *sp = src + e * s_per;
				u8 *dp = dst + e * d_per;
				u16 num_sm = 0, num_tpc = 0;
				u32 lim;

				memcpy(&num_sm, sp + s_per - 4u, 2);
				memcpy(&num_tpc, sp + s_per - 2u, 2);
				lim = min_t(u32, num_sm, min(s_max, d_max));
				for (k = 0; k < lim; k++) {
					memcpy(dp + k * d_ent, sp + k * s_ent,
					       min(s_ent, d_ent));
					if (d_ent == 18u && s_ent < 18u)
						memcpy(dp + k * d_ent + 16u,
						       sp + k * s_ent + 6u, 2);
					else if (d_ent >= 20u && s_ent < 20u) {
						u16 zero16 = 0;

						memcpy(dp + k * d_ent + 16u, &zero16, 2);
						memcpy(dp + k * d_ent + 18u,
						       sp + k * s_ent + 6u, 2);
					}
				}
				memcpy(dp + d_per - 4u, &num_sm, 2);
				memcpy(dp + d_per - 2u, &num_tpc, 2);
			}
			return true;
		}
	}

	if (cmd == 0x20800a41u && src_sz > 4108u && req_sz > 4108u) {
		/*
		 * NV2080_CTRL_INTERNAL_GPU_GET_USER_REGISTER_ACCESS_MAP_PARAMS:
		 *   u32 userRegisterAccessMapSize @ +0
		 *   u32 compressedSize            @ +4
		 *   u8  compressedData[MAX_COMP]  @ +8 (4096 in 570..580 -> 8204 B;
		 *                                       8192 in 590..610 -> 12300 B;
		 *                                      16384 in 620+     -> 20492 B)
		 *   u32 profilingRangesSize       @ +8 + MAX_COMP
		 *   u8  profilingRanges[4096]     @ +12 + MAX_COMP
		 */
		u32 s_comp = src_sz - 4108u;
		u32 d_comp = req_sz - 4108u;

		memset(dst, 0, req_sz);
		memcpy(dst, src, 8u);
		memcpy(dst + 8u, src + 8u, min(s_comp, d_comp));
		memcpy(dst + 8u + d_comp, src + 8u + s_comp, 4100u);
		return true;
	}

	if (cmd == TU104_CTRL_STATIC_KGR_GET_FLOORSWEEPING_MASKS) {
		u32 sg, st, dg, dt, e;
		bool stail, dtail;

		if (gsp_rm_floorsweep_decode(src_sz, &sg, &st, &stail) &&
		    gsp_rm_floorsweep_decode(req_sz, &dg, &dt, &dtail)) {
			u32 s_per = src_sz / 8u, d_per = req_sz / 8u;
			u32 cg = min(sg, dg) * 4u, ct = min(st, dt) * 4u;

			memset(dst, 0, req_sz);
			for (e = 0; e < 8u; e++) {
				const u8 *sp = src + e * s_per;
				u8 *dp = dst + e * d_per;
				u32 so = 0, doff = 0;

				memcpy(dp + doff, sp + so, 4u); so += 4u; doff += 4u; /* gpcMask */
				memcpy(dp + doff, sp + so, cg); so += sg * 4u; doff += dg * 4u; /* tpcMask */
				memcpy(dp + doff, sp + so, cg); so += sg * 4u; doff += dg * 4u; /* tpcCount */
				memcpy(dp + doff, sp + so, 4u); so += 4u; doff += 4u; /* physGpcMask */
				memcpy(dp + doff, sp + so, cg); so += sg * 4u; doff += dg * 4u; /* mmuPerGpc */
				memcpy(dp + doff, sp + so, ct); so += st * 4u; doff += dt * 4u; /* tpcToPesMap */
				memcpy(dp + doff, sp + so, cg); so += sg * 4u; doff += dg * 4u; /* numPesPerGpc */
				memcpy(dp + doff, sp + so, cg); so += sg * 4u; doff += dg * 4u; /* zcullMask */
				if (dtail) {
					if (stail) {
						memcpy(dp + doff, sp + so, 8u);
					} else {
						/* Derive physGfxGpcMask = physGpcMask, numGfxTpc = sum(tpcCount) */
						u32 pgm = 0, g, ntpc = 0;

						memcpy(&pgm, dp + 4u + 2u * dg * 4u, 4u);
						for (g = 0; g < dg; g++) {
							u32 tc = 0;

							memcpy(&tc, dp + 4u + dg * 4u + g * 4u, 4u);
							ntpc += tc;
						}
						memcpy(dp + doff, &pgm, 4u);
						memcpy(dp + doff + 4u, &ntpc, 4u);
					}
				}
			}
			return true;
		}
	}

	if ((cmd == 0x20800a30u || cmd == TU104_CTRL_STATIC_KGR_GET_CONTEXT_BUFFERS_INFO) &&
	    (src_sz % 8u) == 0u && (req_sz % 8u) == 0u) {
		u32 s_per = src_sz / 8u, d_per = req_sz / 8u, e;

		memset(dst, 0, req_sz);
		for (e = 0; e < 8u; e++)
			memcpy(dst + e * d_per, src + e * s_per, min(s_per, d_per));
		return true;
	}

	if (cmd == 0x20800102u && src_sz >= 4u && req_sz >= 4u) {
		/* NV2080_CTRL_CMD_GPU_GET_INFO_V2: u32 listSize + {u32 idx, u32 data}[N] */
		memset(dst, 0, req_sz);
		memcpy(dst, src, min(src_sz, req_sz));
		return true;
	}

	if (cmd == 0x2080121bu && src_sz >= 0x2404u && req_sz >= 0x2404u) {
		/*
		 * NV2080_CTRL_CMD_GR_GET_GLOBAL_SM_ORDER:
		 *   570..610: 512 * 18 B + numSm@0x2400 + numTpc@0x2402 (+ route@0x2408)
		 *   620+:     512 * 20 B + numSm@0x2800 + numTpc@0x2802 (+ route@0x2808)
		 */
		bool s620 = (src_sz >= 0x2804u);
		bool d620 = (req_sz >= 0x2804u);
		u32 s_ent = s620 ? 20u : 18u, d_ent = d620 ? 20u : 18u;
		u32 s_tail = s620 ? 0x2800u : 0x2400u;
		u32 d_tail = d620 ? 0x2800u : 0x2400u;
		u16 nsm = 0, ntpc = 0;
		u32 k, lim;

		memset(dst, 0, req_sz);
		memcpy(&nsm, src + s_tail, 2u);
		memcpy(&ntpc, src + s_tail + 2u, 2u);
		lim = min_t(u32, nsm, 512u);
		for (k = 0; k < lim; k++) {
			const u8 *sp = src + k * s_ent;
			u8 *dp = dst + k * d_ent;

			memcpy(dp, sp, 10u); /* gpcId..virtualGpcId */
			if (d620 && !s620) {
				/* 18B: migTpc@10, vTpc@16 -> 20B: migTpc@12, vTpc@18 */
				memcpy(dp + 12u, sp + 10u, 6u);
				memcpy(dp + 18u, sp + 16u, 2u);
			} else if (!d620 && s620) {
				memcpy(dp + 10u, sp + 12u, 6u);
				memcpy(dp + 16u, sp + 18u, 2u);
			} else {
				memcpy(dp, sp, min(s_ent, d_ent));
			}
		}
		memcpy(dst + d_tail, &nsm, 2u);
		memcpy(dst + d_tail + 2u, &ntpc, 2u);
		if (src_sz >= s_tail + 24u && req_sz >= d_tail + 24u)
			memcpy(dst + d_tail + 8u, src + s_tail + 8u, 16u);
		return true;
	}

	if (cmd == 0x20800aa2u && src_sz > 4u && req_sz > 4u &&
	    ((src_sz - 4u) % 9u) == 0u && ((req_sz - 4u) % 9u) == 0u) {
		/*
		 * NV2080_CTRL_CMD_INTERNAL_STATIC_GRMGR_GET_SKYLINE_INFO:
		 *   9 * { u8 skylineVgpcSize[MAX_VGPCS], u32 tail[4] } + u32 validEntries
		 */
		u32 s_per = (src_sz - 4u) / 9u, d_per = (req_sz - 4u) / 9u;

		if (s_per >= 16u && d_per >= 16u) {
			u32 s_v = s_per - 16u, d_v = d_per - 16u, i;

			memset(dst, 0, req_sz);
			for (i = 0; i < 9u; i++) {
				const u8 *sp = src + i * s_per;
				u8 *dp = dst + i * d_per;

				memcpy(dp, sp, min(s_v, d_v));
				memcpy(dp + d_v, sp + s_v, 16u);
			}
			memcpy(dst + 9u * d_per, src + 9u * s_per, 4u);
			return true;
		}
	}

	if (cmd == TU104_CTRL_STATIC_KGR_GET_INFO &&
	    (src_sz % 8u) == 0u && (req_sz % 8u) == 0u) {
		u32 s_per = src_sz / 8u, d_per = req_sz / 8u;
		u32 d_cnt = d_per / 8u;
		u32 e, i;

		memset(dst, 0, req_sz);
		for (e = 0; e < 8u; e++) {
			u8 *dp = dst + e * d_per;

			for (i = 0; i < d_cnt; i++)
				memcpy(dp + i * 8u, &i, 4);
			memcpy(dp, src + e * s_per, min(s_per, d_per));
		}
		return true;
	}

	return false;
}

/*
 * Upper bound on guest-supplied RM_CONTROL paramsSize. Legitimate R620 WDDM
 * telemetry controls (e.g. 0x2080a619) reach ~397 KiB, so cap at 1 MiB while
 * keeping reply/safe_req allocations strictly bounded and overflow-safe.
 */
#define GSPRM_MAX_CTRL_PARAMS	1048576u	/* 1 MiB upper bound for guest RM_CONTROL paramsSize */

/*
 * Send a header-only RM_CONTROL error reply (0 payload bytes) without
 * allocating guest-controlled sizes, so rejected controls fail cleanly rather
 * than leaving the guest polling for an unanswered RPC under its RM lock.
 */
static void gsp_rm_send_ctrl_error(struct gsp_emu_context *ctx, u32 sequence,
				   const struct gsp_rm_control_req *req,
				   const u8 *raw_req_data, u32 avail_req,
				   u32 ctrl_hdr, u32 status)
{
	u8 hdr[40] = { 0 };
	u32 hdr_len = min_t(u32, ctrl_hdr, sizeof(hdr));
	u32 zero_ps = 0;

	if (hdr_len < sizeof(*req))
		hdr_len = sizeof(*req);
	memcpy(hdr + 0,  &req->hClient, 4);
	memcpy(hdr + 4,  &req->hObject, 4);
	memcpy(hdr + 8,  &req->cmd, 4);
	memcpy(hdr + 12, &status, 4);
	memcpy(hdr + 16, &zero_ps, 4);
	memcpy(hdr + 20, &req->flags, 4);
	if (hdr_len > 24u && avail_req >= hdr_len)
		memcpy(hdr + 24, raw_req_data + 24, hdr_len - 24u);

	if (!gsp_rm_send(ctx, GSPRM_RPC_FUNC_GSP_RM_CONTROL, sequence, 0,
			 hdr, hdr_len) && ctx->rm_emu)
		ctx->rm_emu->rpcs_replied++;
}

/* INTERNAL_MEMSYS_SET_ZBC_REFERENCED: on the subdevice, since R620 on the device */
#define GSPRM_CTRL_SET_ZBC_REFERENCED		0x20800a69u
#define GSPRM_CTRL_SET_ZBC_REFERENCED_R620	0x0080200au

/* Remember the interrupt vectors of one INTR_GET_KERNEL_TABLE entry. */
static void gsp_rm_intr_vec(struct nv_vgpu_device *vgpu,
			    const struct tu104_intr_table_entry *ent)
{
	if (ent->engineIdx == 50u && /* MC_ENGINE_IDX_GSP */
	    ent->vectorStall != 0xffffffffu && ent->vectorStall < 512u)
		vgpu->stall_vec_gsp = ent->vectorStall;
	if (ent->vectorNonStall == 0xffffffffu || ent->vectorNonStall >= 512u)
		return;
	if (ent->engineIdx == 84u) { /* MC_ENGINE_IDX_GR0 */
		vgpu->nonstall_vec_gr0 = ent->vectorNonStall;
	} else if (ent->engineIdx == TU104_MC_ENGINE_NVENC0) {
		vgpu->nonstall_vec_nvenc0 = ent->vectorNonStall;
	} else if (ent->engineIdx == TU104_MC_ENGINE_NVDEC0) {
		vgpu->nonstall_vec_nvdec0 = ent->vectorNonStall;
	} else if (ent->engineIdx >= 15u && ent->engineIdx <= 34u) {
		/* MC_ENGINE_IDX_CE0..CE19 */
		vgpu->nonstall_vec_ce[ent->engineIdx - 15u] = ent->vectorNonStall;
		if (vgpu->nonstall_vec_ce_any == U32_MAX)
			vgpu->nonstall_vec_ce_any = ent->vectorNonStall;
	}
}

static void gsp_rm_gb10b_handle_rm_control(struct gsp_emu_context *ctx,
					   const u8 *elem, size_t elem_bytes,
					   u32 sequence)
{
	const u32 host_hdr = (ctx->vgpu && ctx->vgpu->is_gb10b) ? 40u : 24u;
	struct gsp_rm_emu *rm = ctx->rm_emu;
	u32 ehdr = gsp_rm_elem_hdr_size(rm);
	const struct gsprm_rpc_header *rpc_hdr;
	const u8 *req_data;
	struct gsp_rm_control_req req;
	u32 hdr_sz;
	struct gsp_phys_backend_static_config *snap = NULL;
	u32 avail_req, avail_params = 0;
	u32 copy_in;
	u8 *reply = NULL;
	u32 out_status = 0;
	u32 out_params_size = 0;
	bool forwarded = false;
	bool zbc_unused = false;
	static u32 gb10b_ctrl_log;

	if (elem_bytes < (size_t)ehdr + sizeof(*rpc_hdr) + sizeof(req))
		return;
	rpc_hdr = (const struct gsprm_rpc_header *)(elem + ehdr);
	req_data = elem + ehdr + sizeof(struct gsprm_rpc_header);
	avail_req = (u32)min_t(size_t,
			       elem_bytes - ehdr - sizeof(struct gsprm_rpc_header),
			       rpc_hdr->length > sizeof(*rpc_hdr) ?
				       rpc_hdr->length - sizeof(*rpc_hdr) : 0u);
	if (avail_req < sizeof(req))
		return;

	memcpy(&req, req_data, sizeof(req));
	hdr_sz = gsp_rm_detect_ctrl_hdr_size(rm, ctx, rpc_hdr, &req);
	if (hdr_sz > avail_req)
		hdr_sz = sizeof(req);
	if (req.paramsSize > GSPRM_MAX_CTRL_PARAMS) {
		pr_warn_ratelimited("vgsp-gb10b-rm: rejecting oversized CTRL cmd=0x%08x paramsSize=%u\n",
				    req.cmd, req.paramsSize);
		gsp_rm_send_ctrl_error(ctx, sequence, &req, req_data, avail_req,
				       hdr_sz, 0x1fu /* NV_ERR_INVALID_ARGUMENT */);
		return;
	}
	if (avail_req > hdr_sz)
		avail_params = avail_req - hdr_sz;
	copy_in = min(req.paramsSize, avail_params);
	/*
	 * GPU_GET_INFO_V2 {u32 listSize, {u32 index, u32 data}[]}: the guest
	 * must send the count and every record it names.
	 */
	if (req.cmd == 0x20800102u) {
		u32 n = U32_MAX;

		if (copy_in >= 4u)
			memcpy(&n, req_data + hdr_sz, 4);
		if (n > (copy_in - min(copy_in, 4u)) / 8u) {
			gsp_rm_send_ctrl_error(ctx, sequence, &req, req_data,
					       avail_req, hdr_sz,
					       0x1fu /* NV_ERR_INVALID_ARGUMENT */);
			return;
		}
	}

	if (gb10b_ctrl_log < 128 || vgsp_rm_log_all) {
		gb10b_ctrl_log++;
		nv_vgpu_info(ctx->vgpu,
			     "vgsp-gb10b-rm: CTRL #%u cmd=0x%08x hc=0x%x ho=0x%x ps=%u avail=%u hdr=%u/%u flags=0x%x",
			     gb10b_ctrl_log, req.cmd, req.hClient, req.hObject,
			     req.paramsSize, avail_params, hdr_sz, host_hdr,
			     req.flags);
	}

	if (vgsp_is_host_client(ctx->vgpu) &&
	    vgsp_host_disp_is_display_ctrl(req.cmd) &&
	    vgsp_host_disp_forward_ctrl(ctx, req.hClient, req.hObject, req.cmd,
					req.paramsSize, req.flags, hdr_sz,
					req_data + hdr_sz, sequence))
		return;

	/*
	 * SET_ZBC_REFERENCED(false) means that this guest has no ZBC surfaces
	 * left. All guests share one state in the firmware, so it stays set.
	 * A truncated request is refused rather than padded with zeros.
	 */
	if (req.cmd == 0x20800a87u && ctx->vgpu &&
	    (!vgsp_is_host_client(ctx->vgpu) ||
	     ctx->vgpu->arch == VGSP_ARCH_GB202)) {
		/*
		 * INTERNAL_NVLINK_GET_NVLINK_DEVICE_INFO: vGPU mdevs never
		 * expose physical NVLink. Returning NV_ERR_NOT_SUPPORTED (0x56)
		 * tells guest knvlinkCopyNvlinkDeviceInfo() NVLink is absent
		 * (avoiding R580+ resized NVLink RPCs on GA102 and the
		 * kceGetP2PCes_GB100 <-> kceIsCeNvlinkP2P_GP100 infinite
		 * recursion on GB202).
		 */
		gsp_rm_send_ctrl_error(ctx, sequence, &req, req_data,
				       avail_req, hdr_sz,
				       0x56u /* NV_ERR_NOT_SUPPORTED */);
		return;
	}

	if (req.cmd == GSPRM_CTRL_SET_ZBC_REFERENCED ||
	    req.cmd == GSPRM_CTRL_SET_ZBC_REFERENCED_R620) {
		if (!copy_in || copy_in < req.paramsSize) {
			gsp_rm_send_ctrl_error(ctx, sequence, &req, req_data,
					       avail_req, hdr_sz,
					       0x1fu /* NV_ERR_INVALID_ARGUMENT */);
			return;
		}
		if (!req_data[hdr_sz])
			zbc_unused = true;
	}

	if (!zbc_unused &&
	    gsp_rm_gb10b_ctrl_should_forward(req.cmd,
					     ctx->vgpu && ctx->vgpu->is_gb10b) &&
	    req.paramsSize <= 100000u)
		snap = kzalloc(sizeof(*snap), GFP_KERNEL);

	if (snap &&
	    !gsp_phys_backend_static_get(snap) &&
	    snap->h_internal_client && snap->h_internal_device &&
	    snap->h_internal_subdevice) {
		u32 try_sizes[16];
		u32 n_tries = 0, ti;
		void *rsp = NULL;
		u32 rsp_len = 0;
		u32 cls = (req.cmd >> 16) & 0xffffu;
		u32 host_client = snap->h_internal_client;
		u32 host_obj = (cls == 0x2080u) ? snap->h_internal_subdevice :
			       (cls == 0x0080u) ? snap->h_internal_device :
						  snap->h_internal_client;
		u32 host_cmd = req.cmd;
		int ret = -EINVAL;

		/*
		 * Try exact guest paramsSize first; on NV_ERR_INVALID_PARAM_STRUCT
		 * (0x1f) retry known host GSP struct sizes for cross-version
		 * translatable controls so any (host_fw, guest_drv) pair works.
		 */
		try_sizes[n_tries++] = req.paramsSize;
		if (req.cmd == TU104_CTRL_STATIC_KGR_GET_GLOBAL_SM_ORDER) {
			static const u32 kgr_sm_alts[] = {
				34592u, 30752u, 26912u, 23072u, 49184u, 57376u,
				73760u, 81952u
			};
			for (ti = 0; ti < ARRAY_SIZE(kgr_sm_alts) &&
				     n_tries < ARRAY_SIZE(try_sizes); ti++)
				if (kgr_sm_alts[ti] != req.paramsSize)
					try_sizes[n_tries++] = kgr_sm_alts[ti];
		} else if (req.cmd == TU104_CTRL_STATIC_KGR_GET_INFO) {
			try_sizes[n_tries++] = (req.paramsSize == 3712u) ? 4032u : 3712u;
		} else if (req.cmd == TU104_CTRL_INTERNAL_INTR_GET_KERNEL_TABLE) {
			static const u32 intr_alts[] = { 2112u, 2128u, 2068u };

			for (ti = 0; ti < ARRAY_SIZE(intr_alts) &&
				     n_tries < ARRAY_SIZE(try_sizes); ti++)
				if (intr_alts[ti] != req.paramsSize)
					try_sizes[n_tries++] = intr_alts[ti];
		} else if (req.cmd == TU104_CTRL_FIFO_GET_DEVICE_INFO_TABLE) {
			try_sizes[n_tries++] = (req.paramsSize == 3468u) ? 3212u : 3468u;
		} else if (req.cmd == TU104_CTRL_INTERNAL_DISPLAY_GET_STATIC_INFO) {
			try_sizes[n_tries++] = (req.paramsSize == 32u) ? 36u : 32u;
		} else if (req.cmd == 0x20800a41u) {
			static const u32 ramap_alts[] = { 8204u, 12300u, 20492u };

			for (ti = 0; ti < ARRAY_SIZE(ramap_alts) &&
				     n_tries < ARRAY_SIZE(try_sizes); ti++)
				if (ramap_alts[ti] != req.paramsSize)
					try_sizes[n_tries++] = ramap_alts[ti];
		} else if (req.cmd == TU104_CTRL_STATIC_KGR_GET_FLOORSWEEPING_MASKS) {
			static const u32 fs_alts[] = {
				5504u, 5568u, 2944u, 3008u, 10624u, 10688u,
				10784u, 10848u, 11328u, 11392u, 2304u
			};

			/* The size of the 570.144 firmware on GA104. */
			if (req.paramsSize != 2368u)
				try_sizes[n_tries++] = 2368u;
			for (ti = 0; ti < ARRAY_SIZE(fs_alts) &&
				     n_tries < ARRAY_SIZE(try_sizes); ti++)
				if (fs_alts[ti] != req.paramsSize)
					try_sizes[n_tries++] = fs_alts[ti];
		} else if (req.cmd == 0x20800a30u) {
			static const u32 ppc_alts[] = { 1024u, 512u, 2048u, 384u };

			for (ti = 0; ti < ARRAY_SIZE(ppc_alts) &&
				     n_tries < ARRAY_SIZE(try_sizes); ti++)
				if (ppc_alts[ti] != req.paramsSize)
					try_sizes[n_tries++] = ppc_alts[ti];
		} else if (req.cmd == TU104_CTRL_STATIC_KGR_GET_CONTEXT_BUFFERS_INFO) {
			try_sizes[n_tries++] = (req.paramsSize == 1664u) ? 1600u : 1664u;
		} else if (req.cmd == 0x20800102u) {
			static const u32 ginfo_alts[] = {
				556u, 564u, 572u, 580u, 548u, 540u, 588u, 596u
			};

			if (req.paramsSize != 524u)
				try_sizes[n_tries++] = 524u;
			for (ti = 0; ti < ARRAY_SIZE(ginfo_alts) &&
				     n_tries < ARRAY_SIZE(try_sizes); ti++)
				if (ginfo_alts[ti] != req.paramsSize)
					try_sizes[n_tries++] = ginfo_alts[ti];
		} else if (req.cmd == 0x2080121bu) {
			static const u32 smord_alts[] = {
				9236u, 9220u, 10280u, 10264u, 10332u
			};
			for (ti = 0; ti < ARRAY_SIZE(smord_alts) &&
				     n_tries < ARRAY_SIZE(try_sizes); ti++)
				if (smord_alts[ti] != req.paramsSize)
					try_sizes[n_tries++] = smord_alts[ti];
		} else if (req.cmd == 0x20800aa2u) {
			static const u32 sky_alts[] = {
				436u, 364u, 292u, 256u, 724u
			};
			for (ti = 0; ti < ARRAY_SIZE(sky_alts) &&
				     n_tries < ARRAY_SIZE(try_sizes); ti++)
				if (sky_alts[ti] != req.paramsSize)
					try_sizes[n_tries++] = sky_alts[ti];
		} else if (req.cmd == 0x00801b02u) {
			/* MSENC_GET_CAPS_V2: 570 and R620 */
			try_sizes[n_tries++] = (req.paramsSize == 12u) ? 8u : 12u;
		} else if (req.cmd == 0x20800ab8u) {
			/* INTERNAL_GET_PCIE_P2P_CAPS: R620 adds two flags at the end */
			try_sizes[n_tries++] = (req.paramsSize == 5u) ? 3u : 5u;
		} else if (req.cmd == GSPRM_CTRL_SET_ZBC_REFERENCED_R620) {
			/* Once more with the number of older firmware. */
			try_sizes[n_tries++] = req.paramsSize;
		}

		for (ti = 0; ti < n_tries; ti++) {
			u32 fwd_ps = try_sizes[ti];
			u32 fwd_len = host_hdr + fwd_ps;
			u8 *fwd_req = kvzalloc(fwd_len, GFP_KERNEL);
			u32 st_try = 0;

			if (!fwd_req)
				break;
			memcpy(fwd_req + 0, &host_client, 4);
			memcpy(fwd_req + 4, &host_obj, 4);
			memcpy(fwd_req + 8, &host_cmd, 4);
			memcpy(fwd_req + 16, &fwd_ps, 4);
			memcpy(fwd_req + 20, &req.flags, 4);
			if (!gsp_rm_copy_ctrl_request(req.cmd,
						      req_data + hdr_sz,
						      copy_in, req.paramsSize,
						      fwd_req + host_hdr,
						      fwd_ps)) {
				kvfree(fwd_req);
				continue;
			}
			kfree(rsp);
			rsp = NULL;
			rsp_len = 0;
			ret = gsp_phys_backend_rpc(GSPRM_RPC_FUNC_GSP_RM_CONTROL,
						   fwd_req, fwd_len,
						   &rsp, &rsp_len, 2000);
			kvfree(fwd_req);
			if (ret == -EMSGSIZE || ret == -EINVAL)
				continue;
			if (ret || !rsp || rsp_len < host_hdr)
				break;
			memcpy(&st_try, (u8 *)rsp + 12, 4);
			/*
			 * Older firmware only has it on the subdevice. If it
			 * fails, so does the guest's first allocation with a
			 * ZBC kind.
			 */
			if (st_try == 0x56u &&
			    host_cmd == GSPRM_CTRL_SET_ZBC_REFERENCED_R620) {
				host_cmd = GSPRM_CTRL_SET_ZBC_REFERENCED;
				host_obj = snap->h_internal_subdevice;
				continue;
			}
			if (st_try != 0x1fu)
				break;
		}
		if (rsp) {
			if (!ret && rsp_len >= host_hdr) {
				u32 rcmd = 0, st = 0, ps = 0;

				memcpy(&rcmd, (u8 *)rsp + 8, 4);
				memcpy(&st, (u8 *)rsp + 12, 4);
				memcpy(&ps, (u8 *)rsp + 16, 4);
				if (rcmd != host_cmd) {
					nv_vgpu_warn(ctx->vgpu,
						     "vgsp-gb10b-rm: CTRL FWD cmd mismatch req=0x%08x rsp=0x%08x; ignoring stale reply",
						     req.cmd, rcmd);
					st = 0x33u; /* trigger safe local fallback */
				}
				if (ps > rsp_len - host_hdr)
					ps = rsp_len - host_hdr;
				/*
				 * The WDDM driver binds its own preemption
				 * buffers (0x20801211) and sets a FIFO property
				 * (0x20801111) on the guest channel; the host
				 * GSP does not know that channel handle. The
				 * host lane keeps its defaults.
				 */
				if (st == 0x57u &&
				    (req.cmd == 0x20801211u ||
				     req.cmd == 0x20801111u) &&
				    vgsp_wddm_ce(ctx->vgpu)) {
					if (vgsp_rm_log_all)
						nv_vgpu_info(ctx->vgpu,
							     "vgsp-gb10b-rm: WDDM cmd=0x%08x params=%*phN",
							     req.cmd,
							     (int)min_t(u32, copy_in, 64u),
							     req_data + hdr_sz);
					st = 0x33u;
				}
				if ((st == 0x33u || st == 0x23u) &&
				    req.hClient != snap->h_internal_client) {
					nv_vgpu_info(ctx->vgpu,
						     "vgsp-gb10b-rm: CTRL FWD cmd=0x%08x guest hc=0x%x -> 0x%x; falling back to local OK",
						     req.cmd, req.hClient, st);
				} else {
					u32 out_ps = (st == 0 && ps != req.paramsSize &&
						      (req.cmd == TU104_CTRL_INTERNAL_INTR_GET_KERNEL_TABLE ||
						       req.cmd == TU104_CTRL_FIFO_GET_DEVICE_INFO_TABLE ||
						       req.cmd == TU104_CTRL_INTERNAL_DISPLAY_GET_STATIC_INFO ||
						       req.cmd == TU104_CTRL_STATIC_KGR_GET_GLOBAL_SM_ORDER ||
						       req.cmd == TU104_CTRL_STATIC_KGR_GET_FLOORSWEEPING_MASKS ||
						       req.cmd == 0x20800a30u ||
						       req.cmd == TU104_CTRL_STATIC_KGR_GET_CONTEXT_BUFFERS_INFO ||
						       req.cmd == TU104_CTRL_STATIC_KGR_GET_INFO ||
						       req.cmd == 0x20800a41u ||
						       req.cmd == 0x20800102u ||
						       req.cmd == 0x2080121bu ||
						       req.cmd == 0x00801b02u ||
						       req.cmd == 0x20800ab8u ||
						       req.cmd == 0x20800aa2u)) ?
						     req.paramsSize : ps;
					u32 alloc_sz = 0;

					if (out_ps <= GSPRM_MAX_CTRL_PARAMS &&
					    !check_add_overflow(hdr_sz, out_ps, &alloc_sz))
						reply = kvzalloc(alloc_sz, GFP_KERNEL);
					if (reply) {
						memcpy(reply + 0, &req.hClient, 4);
						memcpy(reply + 4, &req.hObject, 4);
						memcpy(reply + 8, &req.cmd, 4);
						memcpy(reply + 12, &st, 4);
						memcpy(reply + 16, &out_ps, 4);
						memcpy(reply + 20, &req.flags, 4);
						if (hdr_sz > 24u)
							memcpy(reply + 24, req_data + 24, hdr_sz - 24u);
						if (out_ps) {
							if (!gsp_rm_translate_ctrl_reply(
								req.cmd,
								(const u8 *)rsp + host_hdr, ps,
								reply + hdr_sz, out_ps))
								memcpy(reply + hdr_sz,
								       (u8 *)rsp + host_hdr,
								       min(ps, out_ps));
						}
						if (req.cmd == 0x20801803u && st == 0 &&
						    ctx->vgpu && !ctx->vgpu->is_gb10b &&
						    out_ps >= 48u && ctx->vgpu->bars[1].size) {
							u32 bar_cnt = 0;

							memcpy(&bar_cnt, reply + hdr_sz, 4);
							if (bar_cnt >= 2u) {
								u64 b1_sz = ctx->vgpu->bars[1].size;
								u32 b1_mb = (u32)(b1_sz >> 20);

								memcpy(reply + hdr_sz + 36u, &b1_mb, 4);
								memcpy(reply + hdr_sz + 40u, &b1_sz, 8);
							}
						}
						if (req.cmd == TU104_CTRL_STATIC_KGR_GET_CONTEXT_BUFFERS_INFO &&
						    st == 0)
							gsp_rm_kgr_snap_sanitize_ctxbuf(
								ctx, req.cmd,
								reply + hdr_sz, out_ps);
						out_status = st;
						out_params_size = out_ps;
						forwarded = true;
						if (req.cmd == TU104_CTRL_INTERNAL_INTR_GET_KERNEL_TABLE &&
						    st == 0 && ps >= 4u) {
							u32 tlen = 0, ti;
							const u8 *tp = (const u8 *)rsp + host_hdr;

							memcpy(&tlen, tp, 4);
							if (tlen > TU104_INTR_TABLE_MAX_SIZE)
								tlen = TU104_INTR_TABLE_MAX_SIZE;
							if (4u + tlen * sizeof(struct tu104_intr_table_entry) > ps)
								tlen = (ps - 4u) / sizeof(struct tu104_intr_table_entry);
							ctx->vgpu->stall_vec_gsp = U32_MAX;
							ctx->vgpu->nonstall_vec_gr0 = U32_MAX;
							ctx->vgpu->nonstall_vec_ce_any = U32_MAX;
							ctx->vgpu->nonstall_vec_nvenc0 = U32_MAX;
							ctx->vgpu->nonstall_vec_nvdec0 = U32_MAX;
							for (ti = 0; ti < ARRAY_SIZE(ctx->vgpu->nonstall_vec_ce); ti++)
								ctx->vgpu->nonstall_vec_ce[ti] = U32_MAX;
							for (ti = 0; ti < tlen; ti++) {
								struct tu104_intr_table_entry ent;

								memcpy(&ent, tp + 4u + ti * sizeof(ent), sizeof(ent));
								gsp_rm_intr_vec(ctx->vgpu, &ent);
							}
							nv_vgpu_info(ctx->vgpu,
								     "vgsp-gb10b-rm: INTR_GET_KERNEL_TABLE len=%u stall GSP=%u nonstall GR0=%u CE0=%u CE1=%u CE2=%u CE3=%u anyCE=%u",
								     tlen,
								     ctx->vgpu->stall_vec_gsp,
								     ctx->vgpu->nonstall_vec_gr0,
								     ctx->vgpu->nonstall_vec_ce[0],
								     ctx->vgpu->nonstall_vec_ce[1],
								     ctx->vgpu->nonstall_vec_ce[2],
								     ctx->vgpu->nonstall_vec_ce[3],
								     ctx->vgpu->nonstall_vec_ce_any);
						}
						if (gb10b_ctrl_log < 128 || st == 0x1fu ||
						    (vgsp_rm_log_all && st))
							nv_vgpu_info(ctx->vgpu,
								     "vgsp-gb10b-rm: CTRL FWD cmd=0x%08x -> status=0x%x out=%u (req=%u)",
								     req.cmd, st, ps, req.paramsSize);
					}
				}
			}
			kfree(rsp);
		}
	}
	kfree(snap);

	if (!forwarded) {
		u32 alloc_sz = 0;

		out_params_size = req.paramsSize;
		if (check_add_overflow(hdr_sz, out_params_size, &alloc_sz))
			return;
		reply = kvzalloc(alloc_sz, GFP_KERNEL);
		if (!reply)
			return;
		memcpy(reply + 0, &req.hClient, 4);
		memcpy(reply + 4, &req.hObject, 4);
		memcpy(reply + 8, &req.cmd, 4);
		memcpy(reply + 12, &out_status, 4);
		memcpy(reply + 16, &out_params_size, 4);
		memcpy(reply + 20, &req.flags, 4);
		if (hdr_sz > 24u)
			memcpy(reply + 24, req_data + 24, hdr_sz - 24u);
		if (copy_in)
			memcpy(reply + hdr_sz, req_data + hdr_sz, copy_in);
		/* Guest VAS/PDB bookkeeping for Blackwell GMMU v3 walker & verbatim. */
		if (req.cmd == 0x90f10106u && copy_in >= 16) {
			nv_vgpu_info(ctx->vgpu,
				     "vgsp-gb10b-rm: COPY_SERVER_PDES hVas=0x%x sz=%u [0..64]=%*phN [64..128]=%*phN [128..%u]=%*phN",
				     req.hObject, copy_in,
				     (int)min_t(u32, copy_in, 64u), req_data + hdr_sz,
				     (int)(copy_in > 64u ? min_t(u32, copy_in - 64u, 64u) : 0u),
				     req_data + hdr_sz + 64u,
				     copy_in,
				     (int)(copy_in > 128u ? min_t(u32, copy_in - 128u, 64u) : 0u),
				     req_data + hdr_sz + 128u);
			gsp_rm_handle_copy_server_pdes(ctx, req.hClient,
						       req.hObject,
						       req_data + hdr_sz,
						       copy_in);
		} else if (req.cmd == 0x20800a9fu && copy_in >= 184) {
			nv_vgpu_info(ctx->vgpu,
				     "vgsp-gb10b-rm: SPLIT_GVAS_0a9f sz=%u [0..64]=%*phN [64..128]=%*phN [128..184]=%*phN",
				     copy_in, 64, req_data + hdr_sz,
				     64, req_data + hdr_sz + 64u,
				     56, req_data + hdr_sz + 128u);
		} else if (req.cmd == 0x00801813u && copy_in >= 20) {
			struct sema_vaspace_desc vdesc;
			u64 phys = 0;
			u32 nent = 0, fl = 0, hvas = 0;

			memcpy(&phys, req_data + hdr_sz + 0, 8);
			memcpy(&nent, req_data + hdr_sz + 8, 4);
			memcpy(&fl, req_data + hdr_sz + 12, 4);
			memcpy(&hvas, req_data + hdr_sz + 16, 4);
			if (phys && nent) {
				memset(&vdesc, 0, sizeof(vdesc));
				vdesc.vgpu = ctx->vgpu;
				vdesc.h_vaspace = hvas;
				vdesc.h_client = req.hClient;
				vdesc.pdb = phys;
				vdesc.num_entries = nent;
				vdesc.b_vidmem = (fl & 0x3u) == 0;
				vdesc.verified = true;
				gsp_sema_service_vaspace_add(&vdesc);
				gsp_phys_verbatim_vas_note(ctx->vgpu, req.hClient,
							   hvas, phys, nent,
							   vdesc.b_vidmem);
				nv_vgpu_info(ctx->vgpu,
					     "vgsp-gb10b-rm: DMA_SET_PAGE_DIRECTORY pdb=0x%llx entries=%u flags=0x%x hVas=0x%x",
					     phys, nent, fl, hvas);
			}
		} else if (req.cmd == 0x20802a0fu && out_params_size >= 24u) {
			/*
			 * R620+ NV2080_CTRL_CMD_INTERNAL_CE_GET_PCE_CONFIG_FOR_LCE_TYPE:
			 * return 0 for unsupported LCE types (e.g. DECOMP on GB10) or
			 * conservative CE config when queried with generic type 0.
			 */
			u32 lce_type = 0;

			memcpy(&lce_type, reply + hdr_sz, 4);
			if (lce_type == 0u) {
				u32 np = 4u, nl = 4u, pm = 0xfu, lm = 0xfu;

				memcpy(reply + hdr_sz + 8u, &np, 4);
				memcpy(reply + hdr_sz + 12u, &nl, 4);
				memcpy(reply + hdr_sz + 16u, &pm, 4);
				memcpy(reply + hdr_sz + 20u, &lm, 4);
			}
		} else if (req.cmd == 0x20801360u) {
			/*
			 * Never leak the host's physical display FRM/UEFI
			 * carveout into the guest VM (its addresses are absent
			 * from the guest IOMMU and fail vfio_pin_pages). On the
			 * first (StatePreInit) query return NV_ERR_NOT_SUPPORTED
			 * so the guest clears ALLOC_ISO_SYS_MEM_FROM_CARVEOUT
			 * and allocates all Xorg/GLX/Vulkan surfaces in normal
			 * guest sysmem; return NV_OK with 0 regions on later
			 * (StateInit) console queries so driver init succeeds.
			 */
			if (rm->gb10b_carveout_queries++ == 0) {
				out_status = 0x56u; /* NV_ERR_NOT_SUPPORTED */
				memcpy(reply + 12, &out_status, 4);
			}
			memset(reply + hdr_sz, 0, out_params_size);
		} else if (req.cmd == 0x20801303u && ctx->vgpu && !ctx->vgpu->is_gb10b) {
			gsp_rm_handle_fb_get_info_v2(ctx, req_data + hdr_sz, copy_in,
						     &out_status, reply + hdr_sz,
						     req.paramsSize, &out_params_size);
			memcpy(reply + 16, &out_params_size, 4);
			memcpy(reply + 12, &out_status, 4);
		} else if (req.cmd == 0x20800a6cu && ctx->vgpu && !ctx->vgpu->is_gb10b) {
			u32 l2_out_sz = 0;

			gsp_rm_handle_memsys_l2_invalidate_evict(ctx, req_data + hdr_sz,
								 copy_in, &out_status,
								 reply + hdr_sz,
								 &l2_out_sz);
			memcpy(reply + 12, &out_status, 4);
		} else if ((req.cmd == 0xc36f0108u || req.cmd == 0xc36f0301u) &&
			   out_params_size >= 4) {
			/* Guest work-submit token: Blackwell requires bit 30 RUNLIST_DOORBELL_ENABLE. */
			u32 tok = (ctx->vgpu && vgsp_arch_is_blackwell(ctx->vgpu->arch)) ?
				  0x40000001u : 0x00000001u;
			memcpy(reply + hdr_sz, &tok, 4);
		} else if (req.cmd == 0x20810107u && out_params_size >= 2) {
			/*
			 * NV2081_BINAPI method 7: libnvidia-glcore reads byte[1]
			 * as a feature gate for 3D rasterization method emission.
			 */
			u32 rep = gsp_rm_binapi07_reply(ctx->vgpu);

			reply[hdr_sz + 0] = rep & 0xffu;
			reply[hdr_sz + 1] = (rep >> 8) & 0xffu;
		} else if (req.cmd == 0x90960106u && out_params_size >= 12) {
			/* GF100_ZBC_CLEAR / table index range (matches Turing). */
			*(u32 *)(reply + hdr_sz + 0) = gsp_rm_9096_lo;
			*(u32 *)(reply + hdr_sz + 4) = gsp_rm_9096_hi;
		} else if (req.cmd == 0x90960107u && out_params_size >= 56) {
			*(u64 *)(reply + hdr_sz + 0x00) = (u64)gsp_rm_9096_ent_addr;
			*(u64 *)(reply + hdr_sz + 0x08) = (u64)gsp_rm_9096_ent_size;
			*(u32 *)(reply + hdr_sz + 0x28) = gsp_rm_9096_ent_type;
			*(u8 *)(reply + hdr_sz + 0x30) = (u8)gsp_rm_9096_ent_flag;
		} else if (req.cmd == 0x2080012bu && copy_in >= 48) {
			u32 eng = 0, ecnt = 0, hobj = 0, k;

			memcpy(&eng, req_data + hdr_sz + 0, 4);
			memcpy(&hobj, req_data + hdr_sz + 16, 4);
			memcpy(&ecnt, req_data + hdr_sz + 40, 4);
			nv_vgpu_info(ctx->vgpu,
				     "vgsp-gb10b-rm: PROMOTE_CTX eng=%u hObj=0x%x count=%u",
				     eng, hobj, ecnt);
			for (k = 0; k < ecnt && k < 16 &&
			     48u + (k + 1u) * 32u <= copy_in; k++) {
				const u8 *e = req_data + hdr_sz + 48u + k * 32u;
				u64 pa = 0, va = 0, sz = 0;
				u32 attr = 0;
				u16 bid = 0;

				memcpy(&pa, e + 0, 8);
				memcpy(&va, e + 8, 8);
				memcpy(&sz, e + 16, 8);
				memcpy(&attr, e + 24, 4);
				memcpy(&bid, e + 28, 2);
				nv_vgpu_info(ctx->vgpu,
					     "vgsp-gb10b-rm:   [%u] id=%u pa=0x%llx va=0x%llx sz=0x%llx attr=0x%x init=%u nonmap=%u",
					     k, bid, pa, va, sz, attr, e[30], e[31]);
			}
		} else if (req.cmd == 0xa06c010au && copy_in >= 84) {
			u64 b0 = 0, s0 = 0, b1 = 0, s1 = 0;
			u32 a0 = 0, a1 = 0, n = 0;

			memcpy(&b0, req_data + hdr_sz + 0, 8);
			memcpy(&s0, req_data + hdr_sz + 8, 8);
			memcpy(&a0, req_data + hdr_sz + 24, 4);
			memcpy(&b1, req_data + hdr_sz + 32, 8);
			memcpy(&s1, req_data + hdr_sz + 40, 8);
			memcpy(&a1, req_data + hdr_sz + 56, 4);
			memcpy(&n, req_data + hdr_sz + 80, 4);
			nv_vgpu_info(ctx->vgpu,
				     "vgsp-gb10b-rm: FAULT_MTHD_BUFS n=%u [0]pa=0x%llx/0x%llx/as=%u [1]pa=0x%llx/0x%llx/as=%u",
				     n, b0, s0, a0, b1, s1, a1);
		}
	}

	if (gsp_rm_send_rm_control(ctx, sequence, reply,
				   hdr_sz + out_params_size))
		nv_vgpu_err(ctx->vgpu, "vgsp-gb10b-rm: CTRL reply send failed cmd=0x%08x",
			    req.cmd);
	else
		rm->rpcs_replied++;
	kvfree(reply);
}

/*
 * Linux guests on boards with VGSP_CAP_PERF_DEFAULTS send these about 4 times
 * a second while a program
 * uses the GPU. The guest does not write page tables after them, so they must
 * not start the settle window, in which each job waits for a full walk.
 */
static bool gsp_rm_control_keeps_ptes(struct gsp_emu_context *ctx,
				      const u8 *elem, size_t elem_bytes)
{
	size_t off = gsp_rm_elem_hdr_size(ctx->rm_emu) +
		     sizeof(struct gsprm_rpc_header);
	struct gsp_rm_control_req req;

	if (!vgsp_perf_defaults(ctx->vgpu) ||
	    elem_bytes < off + sizeof(req))
		return false;
	memcpy(&req, elem + off, sizeof(req));
	return req.cmd == 0x20800a70u ||	/* BUS_FLUSH_WITH_SYSMEMBAR */
	       req.cmd == 0x2080a0d1u;		/* performance query */
}

static void gsp_rm_handle_rm_control(struct gsp_emu_context *ctx,
				     const u8 *elem, size_t elem_bytes,
				     u32 sequence)
{
	struct gsp_rm_emu *rm = ctx->rm_emu;
	u32 ehdr = gsp_rm_elem_hdr_size(rm);
	const struct gsprm_rpc_header *rpc_hdr;
	const u8 *raw_req_data;
	const u8 *req_data;
	u8 *safe_req = NULL;
	struct gsp_rm_control_req req;
	u32 ctrl_hdr;
	u32 avail_req;
	u32 reply_data_len = 0;
	u8 *reply;
	u32 out_status = 0;
	u32 out_params_size = 0;
	u64 t0 = ktime_get_ns();
	bool beef;

	if (ctx->vgpu &&
	    (ctx->vgpu->is_gb10b ||
	     vgsp_arch_is_ga10x_or_ada(ctx->vgpu->arch) ||
	     ctx->vgpu->arch == VGSP_ARCH_GB202)) {
		gsp_rm_gb10b_handle_rm_control(ctx, elem, elem_bytes, sequence);
		return;
	}

	if (elem_bytes < (size_t)ehdr + sizeof(*rpc_hdr) + sizeof(req))
		return;
	rpc_hdr = (const struct gsprm_rpc_header *)(elem + ehdr);
	raw_req_data = elem + ehdr + sizeof(struct gsprm_rpc_header);
	avail_req = (u32)min_t(size_t,
			       elem_bytes - ehdr - sizeof(struct gsprm_rpc_header),
			       rpc_hdr->length > sizeof(*rpc_hdr) ?
				       rpc_hdr->length - sizeof(*rpc_hdr) : 0u);
	if (avail_req < sizeof(req))
		return;

	memcpy(&req, raw_req_data, sizeof(req));
	ctrl_hdr = gsp_rm_detect_ctrl_hdr_size(rm, ctx, rpc_hdr, &req);
	if (ctrl_hdr > avail_req)
		ctrl_hdr = sizeof(req);
	if (req.paramsSize > GSPRM_MAX_CTRL_PARAMS) {
		pr_warn_ratelimited("vgsp-rm: rejecting oversized RM_CONTROL cmd=0x%x paramsSize=%u\n",
				    req.cmd, req.paramsSize);
		gsp_rm_send_ctrl_error(ctx, sequence, &req, raw_req_data,
				       avail_req, ctrl_hdr,
				       0x1fu /* NV_ERR_INVALID_ARGUMENT */);
		return;
	}

	/*
	 * CONT.405: bounded step trace for the direct-GL client's RM clients
	 * (the "beef" device/VAS/BINAPI client and the "bfef" channel
	 * client). Its init is a fixed control sequence; when it gives up it
	 * frees the channel and retries with a fresh client, so the LAST
	 * cmd this trace shows before the next client's device alloc is the
	 * failing step. Necessary because the default branch answers an
	 * unhandled control with generic SUCCESS and that is invisible at
	 * gsp_sema_dbg=0 - which is exactly where the retry loop lived.
	 */
	beef = (req.hClient >= 0xc1d00010u && req.hClient <= 0xc1d0002fu) ||
	       (req.hObject & 0xffff0000u) == 0xbeef0000u ||
	       (req.hObject & 0xffffff00u) == 0xbfef0000u;
	if (beef) {
		static u32 beef_step_log;

		if (beef_step_log < 128) {
			beef_step_log++;
			nv_vgpu_info(ctx->vgpu,
				     "vgsp-rm: beef step #%u cmd=0x%x hClient=0x%x hObject=0x%x in=%u",
				     beef_step_log, req.cmd, req.hClient,
				     req.hObject, req.paramsSize);
		}
	}

	if (gsp_sema_dbg)
		nv_vgpu_info(ctx->vgpu, "vgsp-rm: GSP_RM_CONTROL cmd=0x%x hClient=0x%x hObject=0x%x paramsSize=%u flags=0x%x",
			     req.cmd, req.hClient, req.hObject, req.paramsSize,
			     req.flags);

	/*
	 * Narrow virtual-display control trace: every A080/A081/A084
	 * control the guest RM forwards (device handle config, console/head
	 * setup, cleanup, vGPU config) and its host reply.  The X virtual
	 * display HAL drives these; when a control never appears here the
	 * guest RM rejected it before the RPC, which is a different defect
	 * from a host-side reply mismatch.
	 */
	if (gsp_rm_vgpu_ctrl_log &&
	    ((req.cmd >> 16) == 0xa080u || (req.cmd >> 16) == 0xa081u ||
	     (req.cmd >> 16) == 0xa084u))
		nv_vgpu_info(ctx->vgpu,
			     "vgsp-rm: VGPU-CTRL cmd=0x%x hClient=0x%x hObject=0x%x params=%u",
			     req.cmd, req.hClient, req.hObject, req.paramsSize);

	/*
	 * Allocate reply + zero-padded bounded request copy so no control handler
	 * can ever read past the guest element or wrap u32 size arithmetic.
	 */
	if (check_add_overflow(ctrl_hdr, max_t(u32, req.paramsSize, 4096),
			       &reply_data_len)) {
		pr_warn_ratelimited("vgsp-rm: RM_CONTROL size overflow cmd=0x%x hdr=%u ps=%u\n",
				    req.cmd, ctrl_hdr, req.paramsSize);
		return;
	}
	safe_req = kvzalloc(reply_data_len, GFP_KERNEL);
	reply = kvzalloc(reply_data_len, GFP_KERNEL);
	if (!safe_req || !reply) {
		kvfree(safe_req);
		kvfree(reply);
		nv_vgpu_err(ctx->vgpu, "vgsp-rm: RM_CONTROL reply alloc failed");
		return;
	}
	memcpy(safe_req, raw_req_data, min(avail_req, reply_data_len));
	req_data = safe_req;

	if (vgsp_is_host_client(ctx->vgpu) &&
	    vgsp_host_disp_is_display_ctrl(req.cmd) &&
	    vgsp_host_disp_forward_ctrl(ctx, req.hClient, req.hObject, req.cmd,
					req.paramsSize, req.flags, ctrl_hdr,
					req_data + ctrl_hdr, sequence)) {
		kvfree(safe_req);
		kvfree(reply);
		return;
	}

	if ((gsp_phys_ctrl_forward_enabled() || gsp_rm_binapi07_fwd_param) &&
	    gsp_rm_ctrl_forward(ctx, &req, req_data, ctrl_hdr,
				req_data + ctrl_hdr,
				reply, reply_data_len, sequence)) {
		kvfree(safe_req);
		kvfree(reply);
		return;
	}

	/*
	 * KGR static-data snapshots (mode-35 boot capture): the live GSP's own
	 * replies to the real client's KGR query set are served byte-identically
	 * for the same commands, so the guest's GL/3D stack sees the device's
	 * true GR static values. Falls through to the emulated switch when no
	 * snapshot exists (backend not READY, other boot mode, cmd not captured).
	 */
	if (gsp_rm_kgr_snap_serve(ctx, req.cmd, req.paramsSize,
				  reply + ctrl_hdr,
				  reply_data_len - ctrl_hdr,
				  &out_params_size))
		goto rm_control_reply;

	switch (req.cmd) {
	/*
	 * NV2081 BINAPI virtual-display support query.  The X driver's
	 * virtual display setup asks this single-byte question before it
	 * asks GET_VIRTUALIZATION_MODE; a zero reply makes it abandon the
	 * virtual HAL before any A080/A083 control.  The lane is present
	 * (gsp_disp_vgpu), so advertise support with a one-byte TRUE.
	 */
	case 0x20810103:
		if (gsp_rm_vgpu_disp_enabled(ctx)) {
			u8 *rp = reply + ctrl_hdr;

			rm->vdisp_binapi_client = req.hClient;
			if (req.paramsSize >= 1)
				rp[0] = 1;
			nv_vgpu_info(ctx->vgpu,
				     "vgsp-rm: BINAPI virtual-display support -> 1 (params=%u)",
				     req.paramsSize);
		}
		out_status = 0;
		out_params_size = req.paramsSize;
		break;

	/*
	 * NV2081 BINAPI virtual-display parameter queries used by the 570.144
	 * X driver's virtual HAL.  This driver does not query the A083 class
	 * for its head parameters: nvInitDispHalVirtual() asks
	 *
	 *   0x20810105 -> { numHeads, maxNumHeads, maxPixels, per-head max }
	 *   0x20810108 -> licensable-features blob; reply byte 0 is the
	 *                 driver's nvIsVgpu() flag.  Without it the driver
	 *                 never allocates the A080 vGPU device handle, and
	 *                 DestroyVirtual later issues the surface cleanup on
	 *                 a null handle ("NVA080 ... CLEANUP_SURFACE failed
	 *                 on vGPU" / "Failed to select a display subsystem").
	 *   0x20810109 -> frame-rate-limiter / interrupt-optimization config
	 *                 (zeros = no FRL, no interrupt optimization)
	 *
	 * Answering these makes the guest see a valid vGPU display device;
	 * the A080 controls then run through the guest RM and the vGPU
	 * surface RPCs.  Host-side only; the guest driver is unmodified.
	 */
	case 0x20810105: {
		struct {
			u32 num_heads;
			u32 max_num_heads;
			u64 max_pixels;
			struct { u32 max_h; u32 max_v; } res[4];
		} __packed p;
		u8 *rp = reply + ctrl_hdr;

		memset(&p, 0, sizeof(p));
		if (gsp_rm_vgpu_disp_enabled(ctx)) {
			rm->vdisp_binapi_client = req.hClient;
			p.num_heads = 1;
			p.max_num_heads = 1;
			p.max_pixels = GSPRM_VGPU_MAX_PIXELS;
			p.res[0].max_h = GSPRM_VGPU_MAX_H_RES;
			p.res[0].max_v = GSPRM_VGPU_MAX_V_RES;
			memcpy(rp, &p, min_t(u32, req.paramsSize, sizeof(p)));
			nv_vgpu_info(ctx->vgpu,
				     "vgsp-rm: BINAPI display params -> heads=%u/%u maxPixels=0x%llx res=%ux%u (params=%u)",
				     p.num_heads, p.max_num_heads,
				     (unsigned long long)p.max_pixels,
				     p.res[0].max_h, p.res[0].max_v,
				     req.paramsSize);
		}
		out_status = 0;
		out_params_size = req.paramsSize;
		break;
	}

	case 0x20810108: {
		u8 *rp = reply + ctrl_hdr;

		/*
		 * Set reply[0] = 1 (nvIsVgpu()) only for virtual-display
		 * clients that probed 0x20810103/0x20810105 (Xorg virtual HAL).
		 * Headless CUDA / nvidia-smi / unmodified nvdriver clients get
		 * an all-zero unlicensed bare-metal blob, satisfying nvdriver's
		 * strict R620->R580 all-zero check without guest patches.
		 */
		if (gsp_rm_vgpu_disp_enabled(ctx) && req.paramsSize >= 1 &&
		    rm->vdisp_binapi_client &&
		    req.hClient == rm->vdisp_binapi_client) {
			rp[0] = 1;
			nv_vgpu_info(ctx->vgpu,
				     "vgsp-rm: BINAPI licensable features -> isVgpu=1 features=0 (params=%u)",
				     req.paramsSize);
		}
		out_status = 0;
		out_params_size = req.paramsSize;
		break;
	}

	case 0x20810109: {
		u8 *rp = reply + ctrl_hdr;

		if (gsp_rm_vgpu_disp_enabled(ctx) && req.paramsSize >= 4) {
			/*
			 * +0x00 currentState = 5 (licensed); +0x04 fpsValue and
			 * +0x08 cudaSleepInterval remain 0. Leaving
			 * currentState == 0 while 0x20810108 sets isVgpu=1
			 * causes guest libcuda.so.570.144 context init to fail
			 * with CUDA_ERROR_DEVICE_NOT_LICENSED, while Xorg reads
			 * fpsValue=0 at +0x04.
			 */
			__le32 state = cpu_to_le32(5u);

			memcpy(rp, &state, sizeof(state));
			nv_vgpu_info(ctx->vgpu,
				     "vgsp-rm: BINAPI virtual display config -> currentState=5 fpsValue=0 cudaSleepInterval=0 (params=%u)",
				     req.paramsSize);
		} else {
			nv_vgpu_info(ctx->vgpu,
				     "vgsp-rm: BINAPI virtual display config -> zero FRL/irq opt (params=%u)",
				     req.paramsSize);
		}
		out_status = 0;
		out_params_size = req.paramsSize;
		break;
	}

	case GSPRM_VGPU_CTRL_GET_CLASSLIST_V2: {
		u8 *rp = reply + ctrl_hdr;
		u32 n = 0;
		bool vgpu_disp = gsp_rm_vgpu_disp_enabled(ctx) &&
				 rm->vdisp_binapi_client &&
				 req.hClient == rm->vdisp_binapi_client;

		gsp_rm_maybe_send_grid_displayless_params(ctx);
		if (gsp_disp_engine_vgpu_enabled())
			n = gsp_rm_vgpu_classlist_reply(rp, req.paramsSize,
							vgpu_disp);
		if (gsp_disp_engine_vgpu_enabled() || gsp_sema_dbg)
			nv_vgpu_info(ctx->vgpu,
				     "vgsp-rm: GET_CLASSLIST_V2 hClient=0x%x hObject=0x%x params=%u -> %u classes%s",
				     req.hClient, req.hObject, req.paramsSize,
				     n, n ? "" : " (generic zero reply)");
		out_status = 0;
		out_params_size = req.paramsSize;
		break;
	}

	case GSPRM_VGPU_CTRL_GET_VIRT_MODE: {
		u8 *rp = reply + ctrl_hdr;
		u32 mode = 0;

		/*
		 * Advertise VGX (2) only to virtual-display clients that probed
		 * 0x20810103/0x20810105 (Xorg virtual HAL). Headless CUDA and
		 * unmodified nvdriver clients receive NONE (0) so libcuda never
		 * allocates KEPLER_DEVICE_VGPU (0xa080) or queries 0xa0800301.
		 */
		if (gsp_rm_vgpu_disp_enabled(ctx) &&
		    rm->vdisp_binapi_client &&
		    req.hClient == rm->vdisp_binapi_client) {
			mode = 2;	/* NV0080_CTRL_GPU_VIRTUALIZATION_MODE_VGX */
			if (req.paramsSize >= 4)
				memcpy(rp, &mode, 4);
			nv_vgpu_info(ctx->vgpu,
				     "vgsp-rm: GET_VIRTUALIZATION_MODE -> VGX (2)");
		}
		out_status = 0;
		out_params_size = req.paramsSize;
		break;
	}

	case GSPRM_VGPU_CTRL_GET_NUM_HEADS: {
		u8 *rp = reply + ctrl_hdr;
		u32 heads[2] = { 1, 1 };

		if (gsp_rm_vgpu_disp_enabled(ctx))
			memcpy(rp, heads, min_t(u32, req.paramsSize,
						sizeof(heads)));
		out_status = 0;
		out_params_size = req.paramsSize;
		break;
	}

	case GSPRM_VGPU_CTRL_GET_MAX_RESOLUTION: {
		u8 *rp = reply + ctrl_hdr;
		const u8 *pp = req_data + ctrl_hdr;
		u32 r[3] = { 0, GSPRM_VGPU_MAX_H_RES, GSPRM_VGPU_MAX_V_RES };

		if (gsp_rm_vgpu_disp_enabled(ctx)) {
			if (req.paramsSize >= 4)
				memcpy(&r[0], pp, 4);
			memcpy(rp, r, min_t(u32, req.paramsSize, sizeof(r)));
			nv_vgpu_info(ctx->vgpu,
				     "vgsp-rm: VGPU_GET_MAX_RESOLUTION head=%u -> %ux%u",
				     r[0], r[1], r[2]);
		}
		out_status = 0;
		out_params_size = req.paramsSize;
		break;
	}

	case GSPRM_VGPU_CTRL_GET_DEFAULT_EDID: {
		u8 *rp = reply + ctrl_hdr;
		const u8 *pp = req_data + ctrl_hdr;
		u64 p_edid = 0;
		u32 edid_size = 0;

		if (req.paramsSize)
			memcpy(rp, pp, req.paramsSize);
		if (req.paramsSize >= 12) {
			memcpy(&p_edid, pp, 8);
			memcpy(&edid_size, pp + 8, 4);
		}
		if (gsp_rm_vgpu_disp_enabled(ctx)) {
			u32 sz = sizeof(gsp_rm_vgpu_edid);

			/*
			 * The reply carries a client pointer this emulation
			 * cannot dereference (no embedded-param whitelist
			 * entry for this control).  Report the size and let
			 * the driver allocate; the campaign's X config uses a
			 * CustomEDID file so DpyConnectVirtual takes the file
			 * path and never depends on this reply's buffer.
			 */
			if (req.paramsSize >= 12)
				memcpy(rp + 8, &sz, 4);
			nv_vgpu_info(ctx->vgpu,
				     "vgsp-rm: VGPU_GET_DEFAULT_EDID pEdid=0x%llx size=%u -> size=%u (buffer not dereferenced)",
				     p_edid, edid_size, sz);
		}
		out_status = 0;
		out_params_size = req.paramsSize;
		break;
	}

	case GSPRM_VGPU_CTRL_IS_ACTIVE:
	case GSPRM_VGPU_CTRL_IS_CONNECTED: {
		u8 *rp = reply + ctrl_hdr;
		u32 v = 1;

		if (gsp_rm_vgpu_disp_enabled(ctx) && req.paramsSize >= 4)
			memcpy(rp, &v, 4);
		out_status = 0;
		out_params_size = req.paramsSize;
		break;
	}

	case GSPRM_VGPU_CTRL_GET_MAX_PIXELS: {
		u8 *rp = reply + ctrl_hdr;
		u64 mp = GSPRM_VGPU_MAX_PIXELS;

		if (gsp_rm_vgpu_disp_enabled(ctx) && req.paramsSize >= 8)
			memcpy(rp, &mp, 8);
		out_status = 0;
		out_params_size = req.paramsSize;
		break;
	}

	case GSPRM_VGPU_CTRL_VGPU_GET_CONFIG: {
		u8 *rp = reply + ctrl_hdr;

		if (gsp_rm_vgpu_disp_enabled(ctx) && req.paramsSize) {
			u32 one = 1u;
			u32 caps = BIT(1); /* VGPU_DEV_CAPS_CUDA_ENABLED */
			u32 uvm = BIT(1);  /* UVM_FEATURES_API_ENABLED */

			memset(rp, 0, req.paramsSize);
			if (req.paramsSize >= 0x0cu)
				memcpy(rp + 0x08, &one, 4);  /* cudaEnabled */
			if (req.paramsSize >= 0x38u)
				memcpy(rp + 0x34, &caps, 4); /* vgpuDeviceCapsBits */
			if (req.paramsSize >= 0x40u)
				memcpy(rp + 0x3c, &uvm, 4);  /* uvmEnabledFeatures */
		}
		nv_vgpu_info(ctx->vgpu,
			     "vgsp-rm: VGPU_GET_CONFIG -> cudaEnabled=1 caps=0x2 uvm=0x2 (params=%u)",
			     req.paramsSize);
		out_status = 0;
		out_params_size = req.paramsSize;
		break;
	}

	case GSPRM_VGPU_CTRL_SET_SURFACE: {
		gsp_rm_handle_vgpu_surface(ctx, &req,
					   req_data + ctrl_hdr,
					   reply + ctrl_hdr,
					   &out_status, &out_params_size);
		break;
	}

	case GSPRM_VGPU_CTRL_CLEANUP_SURFACE: {
		const u8 *pp = req_data + ctrl_hdr;
		u32 head = 0;

		if (req.paramsSize >= 4)
			memcpy(&head, pp, 4);
		gsp_disp_engine_surface_cleanup(ctx->vgpu, head);
		out_status = 0;
		out_params_size = 0;
		break;
	}

	case TU104_CTRL_FIFO_GET_DEVICE_INFO_TABLE:
		gsp_rm_handle_fifo_device_table(ctx, sequence, &req,
			req_data + ctrl_hdr,
			&out_status,
			reply + ctrl_hdr, &out_params_size);
		break;

	case 0x90f10106: /* NV90F1_CTRL_CMD_VASPACE_COPY_SERVER_RESERVED_PDES */
		gsp_rm_handle_copy_server_pdes(ctx, req.hClient, req.hObject,
					       req_data + ctrl_hdr,
					       req.paramsSize);
		out_status = 0;
		out_params_size = 0;
		break;

	case 0x2080121bu: /* NV2080_CTRL_CMD_GR_GET_GLOBAL_SM_ORDER */
	{
		bool r620_sm = (req.paramsSize >= 10264u);
		u32 stride = r620_sm ? 20u : 18u;
		u32 tail_off = r620_sm ? 0x2800u : 0x2400u;
		u32 route_off = r620_sm ? 0x2808u : 0x2408u;
		u16 n_gpc = TU104_NUM_GPC, tpc_per = TU104_TPC_PER_GPC, sm_per = TU104_SM_PER_TPC;
		u16 gpc, ltpc, lsm, gtpc = 0, nsm = 0;
		u8 *dst = reply + ctrl_hdr;

		if (ctx->vgpu && vgsp_arch_is_ga10x_or_ada(ctx->vgpu->arch)) {
			if (ctx->vgpu->ga10x) {
				n_gpc = ctx->vgpu->ga10x->n_gpc;
				tpc_per = ctx->vgpu->ga10x->tpc_per_gpc;
				sm_per = ctx->vgpu->ga10x->sm_per_tpc;
			} else if (ctx->vgpu->arch == VGSP_ARCH_AD102) {
				n_gpc = 11; tpc_per = 6; sm_per = 2;
			} else {
				n_gpc = 7; tpc_per = 6; sm_per = 2;
			}
		} else if (ctx->vgpu && ctx->vgpu->arch == VGSP_ARCH_GB202) {
			n_gpc = 11; tpc_per = 8; sm_per = 2;
		}
		if (req.paramsSize >= tail_off + 4u) {
			for (gpc = 0; gpc < n_gpc; gpc++) {
				for (ltpc = 0; ltpc < tpc_per; ltpc++) {
					for (lsm = 0; lsm < sm_per && nsm < 512u; lsm++) {
						u8 *e = dst + (u32)nsm * stride;

						memcpy(e + 0, &gpc, 2);
						memcpy(e + 2, &ltpc, 2);
						memcpy(e + 4, &lsm, 2);
						memcpy(e + 6, &gtpc, 2);
						memcpy(e + 8, &gpc, 2); /* virtualGpcId */
						if (r620_sm) {
							memcpy(e + 12, &gtpc, 2); /* migratableTpcId */
							memcpy(e + 18, &gtpc, 2); /* virtualTpcId */
						} else {
							memcpy(e + 10, &gtpc, 2); /* migratableTpcId */
							memcpy(e + 16, &gtpc, 2); /* virtualTpcId */
						}
						nsm++;
					}
					gtpc++;
				}
			}
			memcpy(dst + tail_off + 0, &nsm, 2);
			memcpy(dst + tail_off + 2, &gtpc, 2);
			if (req.paramsSize >= route_off + 16u)
				memcpy(dst + route_off, req_data + ctrl_hdr + route_off, 16u);
		}
		out_status = 0;
		out_params_size = req.paramsSize;
		break;
	}

	case 0x20801228u: /* NV2080_CTRL_CMD_GR_GET_INFO_V2 */
	case 0x00801110u: /* NV0080_CTRL_CMD_GR_GET_INFO_V2 */
	{
		u8 *dst = reply + ctrl_hdr;
		const u8 *src = req_data + ctrl_hdr;
		u8 *kgr_buf = kvzalloc(4096, GFP_KERNEL);

		if (kgr_buf && req.paramsSize >= 12u) {
			u32 snap_n = 0, dummy_st = 0, dummy_sz = 0;
			u32 list_cnt = 0, i;
			u32 max_req = (req.paramsSize - 4u) / 8u;
			u32 kgr_entries;

			if (gsp_phys_kgr_snap_get(TU104_CTRL_STATIC_KGR_GET_INFO,
						  kgr_buf, 4096, &snap_n) ||
			    snap_n < 464u) {
				gsp_rm_handle_kgr_get_info(ctx, sequence, 3712u,
							   &dummy_st, kgr_buf,
							   &dummy_sz);
				snap_n = dummy_sz;
			}
			kgr_entries = (snap_n / TU104_GR_INFO_MAX_ENGINES) / 8u;
			memcpy(dst, src, req.paramsSize);
			memcpy(&list_cnt, src, 4);
			if (list_cnt > max_req)
				list_cnt = max_req;
			for (i = 0; i < list_cnt; i++) {
				u32 idx = 0, val = 0;

				memcpy(&idx, src + 4u + i * 8u, 4);
				if (idx < kgr_entries)
					memcpy(&val, kgr_buf + idx * 8u + 4u, 4);
				memcpy(dst + 4u + i * 8u + 4u, &val, 4);
			}
		}
		kvfree(kgr_buf);
		out_status = 0;
		out_params_size = req.paramsSize;
		break;
	}

	case 0x20801227u: /* NV2080_CTRL_CMD_GR_GET_CAPS_V2 */
	case 0x00801109u: /* NV0080_CTRL_CMD_GR_GET_CAPS_V2 */
	{
		u8 *dst = reply + ctrl_hdr;

		if (req.paramsSize >= 48u) {
			memcpy(dst, req_data + ctrl_hdr, req.paramsSize);
			dst[40] = 1; /* bCapsPopulated = NV_TRUE */
		}
		out_status = 0;
		out_params_size = req.paramsSize;
		break;
	}

	case 0x20801701u: /* NV2080_CTRL_CMD_MC_GET_ARCH_INFO */
	{
		u32 arch = 0x160u, impl = 0x4u, rev = 0xa1u;

		if (ctx->vgpu && vgsp_arch_is_ga10x_or_ada(ctx->vgpu->arch)) {
			arch = (ctx->vgpu->arch == VGSP_ARCH_AD102) ? 0x190u : 0x170u;
			impl = ctx->vgpu->ga10x ? ctx->vgpu->ga10x->impl : 0x2u;
		} else if (ctx->vgpu && ctx->vgpu->arch == VGSP_ARCH_GB202) {
			arch = 0x1b0u;
			impl = 0x2u;
		} else if (ctx->vgpu && ctx->vgpu->arch == VGSP_ARCH_GB10B) {
			arch = 0x1b0u;
			impl = 0xbu;
		}
		if (req.paramsSize >= 12u) {
			u8 *dst = reply + ctrl_hdr;

			memcpy(dst + 0, &arch, 4);
			memcpy(dst + 4, &impl, 4);
			memcpy(dst + 8, &rev, 4);
		}
		out_status = 0;
		out_params_size = req.paramsSize;
		break;
	}

	case 0x20801801u: /* NV2080_CTRL_CMD_BUS_GET_PCI_INFO */
	{
		u32 dev_id = 0x1ed310deu, sub_id = 0x12b410deu, rev_id = 0xa1u, ext_id = 0x1ed3u;

		if (ctx->vgpu) {
			memcpy(&dev_id, ctx->vgpu->pci_config + 0x00, 4);
			memcpy(&sub_id, ctx->vgpu->pci_config + 0x2c, 4);
			rev_id = ctx->vgpu->pci_config[0x08];
			ext_id = dev_id >> 16;
		}
		if (req.paramsSize >= 16u) {
			u8 *dst = reply + ctrl_hdr;

			memcpy(dst + 0, &dev_id, 4);
			memcpy(dst + 4, &sub_id, 4);
			memcpy(dst + 8, &rev_id, 4);
			memcpy(dst + 12, &ext_id, 4);
		}
		out_status = 0;
		out_params_size = req.paramsSize;
		break;
	}

	case 0x20800170u: /* NV2080_CTRL_CMD_GPU_GET_ENGINES_V2 */
	{
		u32 cnt = 0, ei;
		u8 *dst = reply + ctrl_hdr;

		if (req.paramsSize >= 4u) {
			u32 max_ent = (req.paramsSize - 4u) / 4u;

			for (ei = 0; ei < TU104_ENGINE_TABLE_SIZE && cnt < max_ent; ei++) {
				u32 eng = tu104_engine_table[ei].engineData[EI_RM_ENGINE_TYPE];

				memcpy(dst + 4u + cnt * 4u, &eng, 4);
				cnt++;
			}
			memcpy(dst + 0, &cnt, 4);
		}
		out_status = 0;
		out_params_size = req.paramsSize;
		break;
	}

	case 0x2080014au: /* NV2080_CTRL_CMD_GPU_GET_GID_INFO */
	{
		u8 uuid[16];
		u32 index = 0, flags = 0;

		gsp_rm_fill_gid_uuid(ctx->vgpu, uuid);
		if (req.paramsSize >= 8u) {
			memcpy(&index, req_data + ctrl_hdr + 0, 4);
			memcpy(&flags, req_data + ctrl_hdr + 4, 4);
		}
		if (req.paramsSize >= 268u) {
			u8 *dst = reply + ctrl_hdr;
			u32 len;

			memcpy(dst + 0, &index, 4);
			memcpy(dst + 4, &flags, 4);
			if (flags & 2u) { /* NV2080_GPU_CMD_GPU_GET_GID_FLAGS_FORMAT_BINARY */
				len = 16u;
				memcpy(dst + 8, &len, 4);
				memcpy(dst + 12, uuid, 16);
			} else {
				int n = snprintf((char *)(dst + 12), 256,
						 "GPU-%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
						 uuid[0], uuid[1], uuid[2], uuid[3],
						 uuid[4], uuid[5], uuid[6], uuid[7],
						 uuid[8], uuid[9], uuid[10], uuid[11],
						 uuid[12], uuid[13], uuid[14], uuid[15]);
				len = (u32)(n + 1);
				memcpy(dst + 8, &len, 4);
			}
		}
		out_status = 0;
		out_params_size = req.paramsSize;
		break;
	}

	case 0x906f0101u: /* NV906F_CTRL_GET_CLASS_ENGINEID */
	{
		u32 h_obj = 0;
		const struct gsp_rm_chan_obj *co;

		if (req.paramsSize < 16u) {
			out_status = 0x1cu; /* NV_ERR_INVALID_PARAM_STRUCT */
			out_params_size = req.paramsSize;
			break;
		}
		memcpy(&h_obj, req_data + ctrl_hdr, 4);
		if (!h_obj) {
			out_status = 0x39u; /* NV_ERR_OBJECT_NOT_FOUND */
			out_params_size = req.paramsSize;
			break;
		}
		co = gsp_rm_chan_obj_find(rm, req.hClient, req.hObject, h_obj);
		if (!co) {
			out_status = 0x39u; /* NV_ERR_OBJECT_NOT_FOUND */
			out_params_size = req.paramsSize;
			break;
		}
		{
			u8 *dst = reply + ctrl_hdr;
			u32 ceid = co->class_id & 0xffffu;

			memcpy(dst + 0, &h_obj, 4);
			memcpy(dst + 4, &ceid, 4);
			memcpy(dst + 8, &co->class_id, 4);
			memcpy(dst + 12, &co->engine_id, 4);
		}
		out_status = 0;
		out_params_size = req.paramsSize;
		break;
	}

	case 0x20800110u: /* NV2080_CTRL_CMD_GPU_GET_NAME_STRING */
	{
		const char *name = "NVIDIA GeForce RTX 2080 SUPER";
		u32 flags = 0;

		if (ctx->vgpu && vgsp_arch_is_ga10x_or_ada(ctx->vgpu->arch))
			name = ctx->vgpu->ga10x ? ctx->vgpu->ga10x->name :
			       (ctx->vgpu->arch == VGSP_ARCH_AD102 ?
				"NVIDIA GeForce RTX 4090" :
				"NVIDIA GeForce RTX 3090");
		else if (ctx->vgpu && ctx->vgpu->arch == VGSP_ARCH_GB202)
			name = "NVIDIA GeForce RTX 5090";
		else if (ctx->vgpu && ctx->vgpu->arch == VGSP_ARCH_GB10B)
			name = "NVIDIA GB10";
		if (req.paramsSize >= 4u)
			memcpy(&flags, req_data + ctrl_hdr, 4);
		if (req.paramsSize >= 68u) {
			u8 *dst = reply + ctrl_hdr;

			memcpy(dst, &flags, 4);
			if (flags == 1u && req.paramsSize >= 132u) {
				size_t k;

				for (k = 0; k < 63 && name[k]; k++) {
					dst[4 + k * 2] = (u8)name[k];
					dst[4 + k * 2 + 1] = 0;
				}
			} else {
				strscpy((char *)(dst + 4), name, 64);
			}
		}
		out_status = 0;
		out_params_size = req.paramsSize;
		break;
	}

	case 0x00801813u: /* NV0080_CTRL_CMD_DMA_SET_PAGE_DIRECTORY */
		if (req.paramsSize >= 20) {
			const u8 *pp = req_data + ctrl_hdr;
			struct sema_vaspace_desc vdesc;
			u64 phys = 0;
			u32 nent = 0, fl = 0, hvas = 0, vas_key;
			bool vidmem;

			memcpy(&phys, pp + 0, 8);
			memcpy(&nent, pp + 8, 4);
			memcpy(&fl, pp + 12, 4);
			memcpy(&hvas, pp + 16, 4);
			if (!hvas && ctx->vgpu && ctx->vgpu->is_wddm_guest)
				hvas = 0xff000850u;
			vas_key = gsp_rm_vas_key(ctx->vgpu, req.hClient, hvas);
			vidmem = (fl & 0x3u) == 0;
			nv_vgpu_info(ctx->vgpu,
				     "vgsp-rm: DMA_SET_PAGE_DIRECTORY hc=0x%x hVas=0x%x key=0x%x pdb=0x%llx entries=%u flags=0x%x (%s)",
				     req.hClient, hvas, vas_key, phys, nent, fl,
				     vidmem ? "vidmem" : "sysmem");
			if (phys && nent && vas_key) {
				memset(&vdesc, 0, sizeof(vdesc));
				vdesc.vgpu = ctx->vgpu;
				vdesc.h_vaspace = vas_key;
				vdesc.pdb = phys;
				vdesc.num_entries = nent;
				vdesc.b_vidmem = vidmem;
				vdesc.verified = true;
				gsp_sema_service_vaspace_add(&vdesc);
				gsp_phys_verbatim_vas_note(ctx->vgpu,
							   req.hClient, vas_key,
							   phys, nent, vidmem);
			}
		}
		if (req.paramsSize && ctrl_hdr + req.paramsSize <= reply_data_len)
			memcpy(reply + ctrl_hdr, req_data + ctrl_hdr, req.paramsSize);
		out_status = 0;
		out_params_size = req.paramsSize;
		break;

	case 0x00801814u: /* NV0080_CTRL_CMD_DMA_UNSET_PAGE_DIRECTORY */
		if (req.paramsSize >= 4) {
			const u8 *pp = req_data + ctrl_hdr;
			u32 hvas = 0, vas_key;

			memcpy(&hvas, pp + 0, 4);
			if (!hvas && ctx->vgpu && ctx->vgpu->is_wddm_guest)
				hvas = 0xff000850u;
			vas_key = gsp_rm_vas_key(ctx->vgpu, req.hClient, hvas);
			nv_vgpu_info(ctx->vgpu,
				     "vgsp-rm: DMA_UNSET_PAGE_DIRECTORY hc=0x%x hVas=0x%x key=0x%x",
				     req.hClient, hvas, vas_key);
			if (vas_key && hvas != 0xcu && hvas != 0xbu &&
			    vas_key != 0xff000870u &&
			    !(ctx->vgpu && ctx->vgpu->is_wddm_guest)) {
				gsp_sema_service_vaspace_del_client(ctx->vgpu,
								    req.hClient,
								    vas_key);
				gsp_phys_verbatim_vas_unset(ctx->vgpu,
							    req.hClient,
							    vas_key);
			}
		}
		if (req.paramsSize && ctrl_hdr + req.paramsSize <= reply_data_len)
			memcpy(reply + ctrl_hdr, req_data + ctrl_hdr, req.paramsSize);
		out_status = 0;
		out_params_size = req.paramsSize;
		break;

	case GSPRM_CTRL_PROMOTE_FAULT_METHOD_BUFFERS:
		gsp_rm_handle_promote_fault_method_buffers(
			ctx, &req, req_data + ctrl_hdr,
			req.paramsSize);
		out_status = 0;
		out_params_size = req.paramsSize;
		break;

	case TU104_CTRL_INTERNAL_INTR_GET_KERNEL_TABLE:
		gsp_rm_handle_intr_kernel_table(ctx, sequence, req.paramsSize,
			&out_status,
			reply + ctrl_hdr, &out_params_size);
		break;

	case TU104_CTRL_GPU_GET_CONSTRUCTED_FALCON_INFO:
		gsp_rm_handle_constructed_falcon_info(ctx, sequence,
			&out_status,
			reply + ctrl_hdr, &out_params_size);
		break;

	case TU104_CTRL_INTERNAL_GET_DEVICE_INFO_TABLE:
		gsp_rm_handle_internal_device_table(ctx, sequence,
			&out_status,
			reply + ctrl_hdr, &out_params_size);
		break;

	case 0x20800a41: /* INTERNAL_GPU_GET_USER_REGISTER_ACCESS_MAP */
		gsp_rm_handle_user_register_access_map(ctx, sequence,
			&out_status,
			reply + ctrl_hdr, &out_params_size);
		break;

	case TU104_CTRL_INTERNAL_FIFO_GET_NUM_CHANNELS:
		gsp_rm_handle_fifo_get_num_channels(ctx, sequence,
			&out_status,
			reply + ctrl_hdr, &out_params_size);
		break;

	case TU104_CTRL_BUS_GET_PCI_BAR_INFO:
		gsp_rm_handle_bus_get_pci_bar_info(ctx, sequence,
			&out_status,
			reply + ctrl_hdr, &out_params_size);
		break;

	case TU104_CTRL_CLK_DOMAIN_MASK:
	case TU104_CTRL_CLK_DOMAIN_DATA:
	case TU104_CTRL_CLK_DOMAIN_SEL:
		gsp_rm_handle_clk_domain_info(ctx, req.cmd, req.paramsSize,
			&out_status,
			reply + ctrl_hdr, &out_params_size);
		break;

	case TU104_CTRL_INTERNAL_DISPLAY_GET_STATIC_INFO:
		gsp_rm_handle_display_get_static_info(ctx, sequence,
			req.paramsSize, &out_status,
			reply + ctrl_hdr, &out_params_size);
		break;

	case TU104_CTRL_INTERNAL_DISPLAY_GET_IP_VERSION:
		gsp_rm_handle_display_get_ip_version(ctx, sequence,
			&out_status,
			reply + ctrl_hdr, &out_params_size);
		break;

	case 0xc3700104: /* NVC370_CTRL_CMD_GET_CHANNEL_INFO */
		gsp_rm_handle_display_channel_info(ctx,
			req_data + ctrl_hdr, req.paramsSize,
			&out_status,
			reply + ctrl_hdr, &out_params_size);
		break;

	case 0x20800a5d: /* NV2080_CTRL_CMD_INTERNAL_DISPLAY_GET_ACTIVE_DISPLAY_DEVICES */
		gsp_rm_handle_display_active_devices(ctx,
			&out_status,
			reply + ctrl_hdr, &out_params_size);
		break;

	case TU104_CTRL_INTERNAL_DISPLAY_CHANNEL_PUSHBUFFER: {
		/*
		 * r1621: the kernel RM programs each display channel's push
		 * buffer through this internal control right after the channel
		 * object is allocated.  It carries the guest-physical push-
		 * buffer address, its size and the display class/instance - the
		 * exact inputs the host-side EVO engine needs (see
		 * gsp_display_engine.c).  The reply stays a verbatim echo.
		 */
		const u8 *pp = req_data + ctrl_hdr;
		u8 *rp = reply + ctrl_hdr;

		/*
		 * The real struct (NV2080_CTRL_INTERNAL_DISPLAY_CHANNEL_
		 * PUSHBUFFER_PARAMS) is 56 bytes: addressSpace@0,
		 * physicalAddr@8, limit@16, cacheSnoop@24, hclass@28,
		 * channelInstance@32, valid@36 (NvBool = 1 byte!),
		 * pbTargetAperture@40, channelPBSize@44, subDeviceId@48.
		 * Read valid as a byte: the 3 padding bytes after it are not
		 * guaranteed zero, so a u32 load can turn valid=0 (PIO
		 * cursor channel) into a false positive.
		 */
		pr_info("rm-ctl: display channel pushbuffer hObject=0x%x size=%u pa=0x%llx limit=0x%llx class=0x%x inst=%u valid=%u\n",
			req.hObject, req.paramsSize,
			req.paramsSize >= 24 ? *(const u64 *)(pp + 8) : 0,
			req.paramsSize >= 24 ? *(const u64 *)(pp + 16) : 0,
			req.paramsSize >= 32 ? *(const u32 *)(pp + 28) : 0,
			req.paramsSize >= 36 ? *(const u32 *)(pp + 32) : 0,
			req.paramsSize >= 37 ? pp[36] : 0);
		if (req.paramsSize >= 40 &&
		    req.paramsSize + ctrl_hdr <=
				GSPRM_MAX_SINGLE_ELEM_DATA) {
			u32 address_space = 0, hclass = 0, instance = 0;
			u8 valid = 0;
			u64 pa = 0, limit = 0;

			memcpy(&address_space, pp + 0, 4);
			memcpy(&pa, pp + 8, 8);
			memcpy(&limit, pp + 16, 8);
			memcpy(&hclass, pp + 28, 4);
			memcpy(&instance, pp + 32, 4);
			valid = pp[36];
			memcpy(rp, pp, req.paramsSize);
			gsp_disp_engine_channel_add(ctx->vgpu, hclass, instance,
						    pa, limit, address_space,
						    valid != 0, req.hObject);
		}
		out_status = 0;
		out_params_size = req.paramsSize;
		break;
	}

	case TU104_CTRL_INTERNAL_DISPLAY_WRITE_INST_MEM: {
		/*
		 * The kernel RM announces the display instance-memory block
		 * (8 KB context-DMA hash table + context-DMA entries) and
		 * its location.  The host engine resolves the notifier
		 * context-DMA handle carried by SET_NOTIFIER_DMA through
		 * this block; without it the notifier PA stays unknown and
		 * the UPDATE FINISHED word is never written (r1627: UPDATE
		 * armed=1 handle=0x10013 -> pa=0x0).
		 *
		 * Params: instMemPhysAddr@0 (u64), instMemSize@8 (u64),
		 * instMemAddrSpace@16 (u32), instMemCpuCacheAttr@20 (u32).
		 */
		const u8 *pp = req_data + ctrl_hdr;
		u8 *rp = reply + ctrl_hdr;

		pr_info("rm-ctl: display write inst mem size=%u pa=0x%llx space=%u\n",
			req.paramsSize,
			req.paramsSize >= 16 ? *(const u64 *)(pp + 0) : 0,
			req.paramsSize >= 24 ? *(const u32 *)(pp + 16) : 0);
		if (req.paramsSize >= 24 &&
		    req.paramsSize + ctrl_hdr <=
				GSPRM_MAX_SINGLE_ELEM_DATA) {
			u64 pa = 0, size = 0;
			u32 space = 0;

			memcpy(&pa, pp + 0, 8);
			memcpy(&size, pp + 8, 8);
			memcpy(&space, pp + 16, 4);
			memcpy(rp, pp, req.paramsSize);
			gsp_disp_engine_inst_mem(ctx->vgpu, pa, size, space);
		}
		out_status = 0;
		out_params_size = req.paramsSize;
		break;
	}

	case 0x801707: /* NV0080_CTRL_CMD_FIFO_GET_ENGINE_CONTEXT_PROPERTIES */
		gsp_rm_handle_fifo_engine_ctx_props(ctx,
			req_data + ctrl_hdr, req.paramsSize,
			&out_status,
			reply + ctrl_hdr, &out_params_size);
		break;

	case 0x730102:	/* NV0073_CTRL_CMD_SYSTEM_GET_NUM_HEADS */
	case 0x730287:	/* NV0073_CTRL_CMD_SPECIFIC_GET_ALL_HEAD_MASK */
	case 0x7302ad:	/* NV0073_CTRL_CMD_SPECIFIC_GET_VALID_HEAD_WINDOW_ASSIGNMENT */
	case 0x730107:	/* NV0073_CTRL_CMD_SYSTEM_GET_SUPPORTED */
	case 0x730108:	/* NV0073_CTRL_CMD_SYSTEM_GET_CONNECT_STATE */
	case 0x730240:	/* NV0073_CTRL_CMD_SPECIFIC_GET_TYPE */
	case 0x73028a:	/* NV0073_CTRL_CMD_SPECIFIC_GET_PCLK_LIMIT */
	case 0x73028b:	/* NV0073_CTRL_CMD_SPECIFIC_OR_GET_INFO */
	case 0x730250:	/* NV0073_CTRL_CMD_SPECIFIC_GET_CONNECTOR_DATA */
	case 0x73010b:	/* NV0073_CTRL_CMD_SYSTEM_GET_HEAD_ROUTING_MAP */
	case 0x731140:	/* NV0073_CTRL_CMD_DFP_GET_INFO */
		gsp_rm_handle_display_heads(ctx, req.cmd, req.paramsSize,
			req_data + ctrl_hdr,
			&out_status,
			reply + ctrl_hdr, &out_params_size);
		break;

	case 0x730245:	/* NV0073_CTRL_CMD_SPECIFIC_GET_EDID_V2 */
		gsp_rm_handle_display_get_edid(ctx, req.paramsSize,
			req_data + ctrl_hdr,
			&out_status,
			reply + ctrl_hdr, &out_params_size);
		break;

	case 0xc3720101: { /* NVC372_CTRL_CMD_IS_MODE_POSSIBLE (IMP) */
		/*
		 * nvidia-modeset's GPU IMP check: 2048-byte params
		 * (NVC372_CTRL_IS_MODE_POSSIBLE_PARAMS) with the mode inputs
		 * and the bIsPossible answer at byte offset 1904 (NvBool is
		 * one byte).  The caller memsets the struct before filling
		 * the inputs, so echoing the request and flipping
		 * bIsPossible is coherent.  The generic zero reply answered
		 * "not possible", which made every EDID mode fail with
		 * "GPU extended capability check failed" before any mode set.
		 */
		u8 *rp = reply + ctrl_hdr;
		const u8 *pp = req_data + ctrl_hdr;

		if (req.paramsSize >= 1905 &&
		    req.paramsSize <= GSPRM_MAX_SINGLE_ELEM_DATA) {
			memcpy(rp, pp, req.paramsSize);
			rp[1904] = 1;	/* bIsPossible */
			out_params_size = req.paramsSize;
		} else {
			out_params_size = 0;
		}
		if (gsp_sema_dbg)
			nv_vgpu_info(ctx->vgpu,
				     "vgsp-rm: IS_MODE_POSSIBLE in=%u -> possible (heads=%u windows=%u)",
				     req.paramsSize,
				     req.paramsSize > 5 ? pp[4] : 0,
				     req.paramsSize > 5 ? pp[5] : 0);
		out_status = 0;
		break;
	}

	case 0x2080121fu: { /* NV2080_CTRL_CMD_GR_GFX_POOL_QUERY_SIZE (WDDM GfxP pool) */
		u8 *pp = reply + ctrl_hdr;
		u32 max_slots = 2u;
		u32 slot_stride = 0x200000u; /* 2 MiB per GfxP slot */
		u64 ctrl_sz = 0x1000ULL, ctrl_align = 0x1000ULL;
		u64 pool_sz, pool_align = 0x10000ULL;

		if (req.paramsSize >= 4)
			memcpy(&max_slots, req_data + ctrl_hdr, 4);
		if (!max_slots)
			max_slots = 2u;
		pool_sz = (u64)max_slots * (u64)slot_stride;
		out_params_size = min_t(u32, req.paramsSize, 40u);
		memset(pp, 0, out_params_size);
		if (out_params_size >= 40u) {
			memcpy(pp + 0,  &max_slots, 4);
			memcpy(pp + 4,  &slot_stride, 4);
			memcpy(pp + 8,  &ctrl_sz, 8);
			memcpy(pp + 16, &ctrl_align, 8);
			memcpy(pp + 24, &pool_sz, 8);
			memcpy(pp + 32, &pool_align, 8);
		}
		nv_vgpu_info(ctx->vgpu,
			     "vgsp-rm: GR_GFX_POOL_QUERY_SIZE slots=%u stride=0x%x pool=0x%llx",
			     max_slots, slot_stride, pool_sz);
		out_status = 0;
		break;
	}

	case 0x20803801u: { /* NV2080_CTRL_CMD_GRMGR_GET_GR_FS_INFO */
		u8 *pp = reply + ctrl_hdr;
		u32 copy_len = min_t(u32, req.paramsSize, 1928u);
		u16 nq = 0, qi;

		if (copy_len > 0)
			memcpy(pp, req_data + ctrl_hdr, copy_len);
		if (copy_len >= 8u)
			memcpy(&nq, pp, 2);
		for (qi = 0; qi < nq && (u32)(8u + (qi + 1u) * 20u) <= copy_len; qi++) {
			u8 *q = pp + 8u + qi * 20u;
			u16 qtype = 0;
			u32 st = 0, v32 = 0, gpc_id = 0;

			memcpy(&qtype, q, 2);
			memcpy(&gpc_id, q + 8, 4);
			switch (qtype) {
			case 1: /* QUERY_GPC_COUNT */
				v32 = 6u;
				memcpy(q + 8, &v32, 4);
				break;
			case 2: /* QUERY_CHIPLET_GPC_MAP */
				v32 = (gpc_id < 6u) ? BIT(gpc_id) : 0u;
				memcpy(q + 12, &v32, 4);
				break;
			case 3: /* QUERY_TPC_MASK */
				v32 = (gpc_id < 6u) ? 0xfu : 0u;
				memcpy(q + 12, &v32, 4);
				break;
			case 4: /* QUERY_PPC_MASK */
				v32 = (gpc_id < 6u) ? 0x3u : 0u;
				memcpy(q + 12, &v32, 4);
				break;
			case 6: /* QUERY_CHIPLET_SYSPIPE_MASK */
			case 11: /* QUERY_CHIPLET_GRAPHICS_SYSPIPE_MASK */
				v32 = 0x1u;
				memcpy(q + 8, &v32, 4);
				break;
			case 10: /* QUERY_ROP_MASK */
				v32 = (gpc_id < 6u) ? 0x1u : 0u;
				memcpy(q + 12, &v32, 4);
				break;
			case 12: /* QUERY_GFX_CAPABLE_GPC_MASK */
				v32 = 0x3fu;
				memcpy(q + 16, &v32, 4);
				break;
			default:
				break;
			}
			memcpy(q + 4, &st, 4);
		}
		out_params_size = copy_len;
		out_status = 0;
		nv_vgpu_info(ctx->vgpu,
			     "vgsp-rm: GRMGR_GET_GR_FS_INFO numQueries=%u", nq);
		break;
	}

	case 0x20800a36u: { /* NV2080_CTRL_CMD_INTERNAL_GPU_GET_CHIP_INFO */
		u8 *pp = reply + ctrl_hdr;
		u32 copy_len = min_t(u32, req.paramsSize, 88u);
		u16 dev_id = 0x1e81u, subdev_id = 0x13a0u, subven_id = 0x10deu;
		u32 pci_dev, pci_subdev, pci_rev = 0xa1u;

		if (ctx->vgpu) {
			memcpy(&dev_id, ctx->vgpu->pci_config + 0x02, 2);
			memcpy(&subven_id, ctx->vgpu->pci_config + 0x2c, 2);
			memcpy(&subdev_id, ctx->vgpu->pci_config + 0x2e, 2);
			pci_rev = ctx->vgpu->pci_config[0x08];
		}
		pci_dev = ((u32)dev_id << 16) | 0x10deu;
		pci_subdev = ((u32)subdev_id << 16) | (u32)subven_id;
		memset(pp, 0, copy_len);
		if (copy_len >= 24u) {
			memcpy(pp + 12, &pci_dev, 4);
			memcpy(pp + 16, &pci_subdev, 4);
			memcpy(pp + 20, &pci_rev, 4);
		}
		out_params_size = copy_len;
		out_status = 0;
		break;
	}

	case 0x0080170eu: { /* NV0080_CTRL_CMD_FIFO_GET_LATENCY_BUFFER_SIZE */
		u8 *pp = reply + ctrl_hdr;
		u32 copy_len = min_t(u32, req.paramsSize, 12u);
		u32 gp_ent = 64u, pb_ent = 64u;

		if (copy_len > 0)
			memcpy(pp, req_data + ctrl_hdr, copy_len);
		if (copy_len >= 12u) {
			memcpy(pp + 4, &gp_ent, 4);
			memcpy(pp + 8, &pb_ent, 4);
		}
		out_params_size = copy_len;
		out_status = 0;
		break;
	}

	case 0x20802a0fu: { /* NV2080_CTRL_CMD_INTERNAL_CE_GET_PCE_CONFIG_FOR_LCE_TYPE */
		u8 *pp = reply + ctrl_hdr;
		u32 copy_len = min_t(u32, req.paramsSize, 32u);
		u32 num_pces = 5u, num_lces = 5u, pce_mask = 0x1fu, lce_mask = 0x1fu;

		if (copy_len > 0)
			memcpy(pp, req_data + ctrl_hdr, copy_len);
		if (copy_len >= 24u) {
			memcpy(pp + 8,  &num_pces, 4);
			memcpy(pp + 12, &num_lces, 4);
			memcpy(pp + 16, &pce_mask, 4);
			memcpy(pp + 20, &lce_mask, 4);
		}
		out_params_size = copy_len;
		out_status = 0;
		break;
	}

	case TU104_CTRL_CE_GET_FAULT_METHOD_BUFFER_SIZE:
		gsp_rm_handle_ce_get_fault_method_buffer_size(ctx, sequence,
			&out_status,
			reply + ctrl_hdr, &out_params_size);
		break;

	case TU104_CTRL_CE_GET_PHYSICAL_CAPS:
		gsp_rm_handle_ce_physical_caps(ctx,
			req_data + ctrl_hdr, req.paramsSize,
			&out_status,
			reply + ctrl_hdr, &out_params_size);
		break;

	case TU104_CTRL_CE_GET_CE_PCE_MASK:
		gsp_rm_handle_ce_pce_mask(ctx,
			req_data + ctrl_hdr, req.paramsSize,
			&out_status,
			reply + ctrl_hdr, &out_params_size);
		break;

	case TU104_CTRL_CE_GET_ALL_CAPS:
	case TU104_CTRL_CE_GET_ALL_PHYSICAL_CAPS:
		gsp_rm_handle_ce_all_caps(ctx,
			&out_status,
			reply + ctrl_hdr, &out_params_size);
		break;

	case TU104_CTRL_INTERNAL_GMMU_GET_STATIC_INFO:
		gsp_rm_handle_gmmu_get_static_info(ctx, sequence,
			&out_status,
			reply + ctrl_hdr, &out_params_size);
		break;

	case TU104_CTRL_INTERNAL_MEMSYS_GET_STATIC_CONFIG:
		if (gsp_rm_memsys_static_config)
			gsp_rm_handle_memsys_get_static_config(ctx,
				reply + ctrl_hdr,
				reply_data_len - ctrl_hdr,
				&out_status, &out_params_size);
		else {
			/* legacy path: generic zero reply */
			out_params_size = req.paramsSize;
			out_status = 0;
		}
		break;

	case TU104_CTRL_STATIC_KGR_GET_GLOBAL_SM_ORDER:
		gsp_rm_handle_kgr_get_global_sm_order(ctx, sequence,
			req.paramsSize, &out_status,
			reply + ctrl_hdr, &out_params_size);
		break;

	case TU104_CTRL_STATIC_KGR_GET_INFO:
		gsp_rm_handle_kgr_get_info(ctx, sequence, req.paramsSize,
			&out_status,
			reply + ctrl_hdr, &out_params_size);
		break;

	case TU104_CTRL_STATIC_KGR_GET_CONTEXT_BUFFERS_INFO:
		gsp_rm_handle_kgr_get_context_buffers_info(ctx, sequence,
			&out_status,
			reply + ctrl_hdr, &out_params_size);
		break;

	case TU104_CTRL_FB_GET_INFO_V2:
		/* The shared helper takes the reply capacity as well. */
		gsp_rm_handle_fb_get_info_v2(ctx,
			req_data + ctrl_hdr, req.paramsSize,
			&out_status,
			reply + ctrl_hdr, req.paramsSize, &out_params_size);
		break;

	case TU104_CTRL_BUS_GET_INFO_V2:
		gsp_rm_handle_bus_get_info_v2(ctx,
			req_data + ctrl_hdr, req.paramsSize,
			&out_status,
			reply + ctrl_hdr, &out_params_size);
		break;

	case TU104_CTRL_STATIC_KGR_GET_FLOORSWEEPING_MASKS:
		gsp_rm_handle_kgr_get_floorsweeping_masks(ctx, sequence,
			&out_status,
			reply + ctrl_hdr, &out_params_size);
		break;

	case TU104_CTRL_INTERNAL_MEMSYS_L2_INVALIDATE_EVICT:
		gsp_rm_handle_memsys_l2_invalidate_evict(ctx,
			req_data + ctrl_hdr, req.paramsSize,
			&out_status, reply + ctrl_hdr, &out_params_size);
		break;

	case TU104_CTRL_INTERNAL_GR_GET_FECS_TRACE_HW_ENABLE:
		gsp_rm_handle_gr_get_fecs_trace_hw_enable(ctx, sequence,
			req_data + ctrl_hdr, req.paramsSize,
			&out_status, reply + ctrl_hdr, &out_params_size);
		break;

	case TU104_CTRL_SYSTEM_MAP_SHARED_DATA:
		gsp_rm_handle_system_map_shared_data(ctx, sequence,
			req_data + ctrl_hdr, req.paramsSize,
			&out_status, reply + ctrl_hdr, &out_params_size);
		break;

	case 0x2080012b: { /* NV2080_CTRL_CMD_GPU_PROMOTE_CTX */
		/*
		 * The stock guest promotes its GR virtual contexts through this
		 * control during channel setup. The emulation answers SUCCESS
		 * (the physical backend owns execution), but the guest's entry
		 * shapes are the ground truth for what a real client sends:
		 * capture them (all fields, all entries) so the physical ladder
		 * can be driven with the exact same promote shape.
		 */
		const u8 *pp = req_data + ctrl_hdr;
		u32 engine_type = 0, h_cli = 0, ch_id = 0, h_chan_cli = 0;
		u32 h_obj = 0, h_virt = 0, entry_count = 0, i, ecap;

		if (req.paramsSize >= 48) {
			memcpy(&engine_type, pp + 0, 4);
			memcpy(&h_cli, pp + 4, 4);
			memcpy(&ch_id, pp + 8, 4);
			memcpy(&h_chan_cli, pp + 12, 4);
			memcpy(&h_obj, pp + 16, 4);
			memcpy(&h_virt, pp + 20, 4);
			{
				u64 va = 0, sz = 0;

				memcpy(&va, pp + 24, 8);
				memcpy(&sz, pp + 32, 8);
				memcpy(&entry_count, pp + 40, 4);
				ecap = min_t(u32, entry_count, 16u);
				nv_vgpu_info(ctx->vgpu,
					     "vgsp-rm: PROMOTE_CTX engine=0x%x hClient=0x%x chId=%u hChanClient=0x%x hObject=0x%x hVirtMemory=0x%x va=0x%llx size=0x%llx entryCount=%u",
					     engine_type, h_cli, ch_id,
					     h_chan_cli, h_obj, h_virt, va,
					     sz, entry_count);
			}
			for (i = 0; i < ecap &&
			     48u + (i + 1u) * 32u <= req.paramsSize; i++) {
				const u8 *e = pp + 48 + i * 32;
				u64 pa = 0, eva = 0, esz = 0;
				u32 attr = 0;
				u16 bid = 0;

				memcpy(&pa, e + 0, 8);
				memcpy(&eva, e + 8, 8);
				memcpy(&esz, e + 16, 8);
				memcpy(&attr, e + 24, 4);
				memcpy(&bid, e + 28, 2);
				nv_vgpu_info(ctx->vgpu,
					     "vgsp-rm:   promote[%u] bufferId=%u bInitialize=%u bNonmapped=%u physAttr=0x%x pa=0x%llx va=0x%llx size=0x%llx",
					     i, bid, e[30], e[31], attr, pa,
					     eva, esz);
				/*
				 * r820: register the driver's own statement
				 * of this kernel buffer's backing (r817
				 * Xorg GL init: the page-table walk answered
				 * a stale zero page for the pushbuffer VA
				 * while this entry named the real one; a
				 * userspace pin scanner can never cover
				 * kernel-owned buffers). See
				 * gsp_sema_service_promote_add().
				 */
				gsp_sema_service_promote_add(ctx->vgpu, eva, pa,
							     esz, attr, bid);
				/*
				 * SESSION 153-CONTINUED-95: keep the latest
				 * MAIN (0) / PATCH (2) statement per engine
				 * for the launch-time CTX-BIND receipt (the
				 * bInitialize flag is the client's "server,
				 * initialize this buffer" request; the
				 * emulation answers OK but never installs
				 * the buffer on the engine channel - the
				 * receipt makes that visible).
				 */
				gsp_sema_service_ctx_promote_note(engine_type,
								  bid, pa, eva,
								  esz, attr,
								  e[30]);
			}
		}
		out_status = 0;
		out_params_size = req.paramsSize;
		if (req.paramsSize &&
		    req.paramsSize + ctrl_hdr <=
				GSPRM_MAX_SINGLE_ELEM_DATA) {
			u8 *rp = reply + ctrl_hdr;
			u32 init_entries = 0, k;

			/*
			 * PROMOTE_CTX is an in/out control: the client allocates
			 * one NV2080_CTRL_GPU_PROMOTE_CTX_PARAMS, fills the
			 * entries that still need work (bInitialize=1 for a PA
			 * initialization; the prepare helpers also emit VA
			 * promotion entries), sends it, and reads the SAME
			 * buffer back after the call. The reply decides whether
			 * the client marks the ctx buffer initialized and stops
			 * re-promoting it (kernel_graphics_object.c,
			 * kgrobjPromoteContext_IMPL):
			 *
			 *   status = pRmApi->Control(..., &params, ...);
			 *   if (status == NV_OK) {
			 *       for (i = 0; i < entryCount; ++i) {
			 *           if (!params.promoteEntry[i].bInitialize)
			 *               continue;
			 *           kgrctxMarkCtxBufferInitialized(...,
			 *               params.promoteEntry[i].bufferId);
			 *       }
			 *   }
			 *
			 * The flag is therefore the server's "context buffer is
			 * initialized" acknowledgement: an entry the client
			 * asked to initialize must come back with bInitialize
			 * STILL SET, or the client skips the mark, re-prepares
			 * the same buffer on every pass and the context never
			 * becomes usable. The physical backend owns the actual
			 * residency and the emulation answers SUCCESS, so the
			 * correct reply is a verbatim echo - the request's
			 * flags already carry the values the client checks.
			 * (fa9296af briefly cleared the flag believing the
			 * check was inverted; that made the client re-promote
			 * forever. This is the corrected semantics.)
			 */
			memcpy(rp, pp, req.paramsSize);
			if (req.paramsSize >= 48) {
				u32 ec = 0;

				memcpy(&ec, pp + 40, 4);
				for (k = 0; k < ec &&
				     48u + (k + 1u) * 32u <= req.paramsSize;
				     k++) {
					if (rp[48 + k * 32 + 30])
						init_entries++;
				}
			}
			if (init_entries)
				nv_vgpu_info(ctx->vgpu,
					     "vgsp-rm: PROMOTE_CTX reply confirms %u initialize entr%s (bInitialize kept; client will mark ctx buffers initialized)",
					     init_entries,
					     init_entries == 1 ? "y" : "ies");
		}
		break;
	}

	case 0x20800afe: { /* NV2080_CTRL_CMD_INTERNAL_INIT_USER_SHARED_DATA
			   *
			   * The guest kernel driver hands the GSP-RM the physical
			   * address of the RUSD (RM user shared data) page it
			   * allocated; on real hardware the GSP registers the
			   * memdesc and keeps the page's sequence-guarded fields
			   * (clocks, BAR1, utilisation, ...) populated, and 0
			   * de-initialises it. Nothing here performs that upkeep,
			   * and consumers treat a zeroed sequence word as "data
			   * invalid" and skip the fields, so the correct emulated
			   * behaviour is to acknowledge the registration, echo the
			   * request (the caller may read the address back) and log
			   * the address once so the page can be correlated with
			 * guest RAM during diagnosis.
			 */
		u8 *rp = reply + ctrl_hdr;
		const u8 *pp = req_data + ctrl_hdr;

		if (req.paramsSize >= 8) {
			u64 phys_addr = 0;
			u32 pa_off = (req.paramsSize >= 16u) ? 8u : 0u;

			memcpy(&phys_addr, pp + pa_off, 8);
			memcpy(rp, pp, req.paramsSize);
			rm->rusd_phys_addr = phys_addr;
			rm->rusd_init_seen = true;
			nv_vgpu_info(ctx->vgpu,
				     "vgsp-rm: INIT_USER_SHARED_DATA physAddr=0x%llx (RUSD registered; fields left at sequence 0 = 'data invalid', consumers skip)",
				     phys_addr);
			out_status = 0;
			out_params_size = req.paramsSize;
		} else {
			out_status = 0;
			out_params_size = 0;
		}
		break;
	}

	case 0x2080a097: { /* client-pending engine-context query (session 75)
			   *
			   * libnvidia-eglcore issues this via NVOS54 and then
			   * POLLS the reply's params words: the request sets
			   * +0x204 = 0, and the caller re-issues the whole
			   * control every ~1.8 s while its readiness check
			   * stays negative (observed: 32-36 polls against the
			   * generic all-zero reply, then the client gives up
			   * and vkCreateDevice returns -4). The params are an
			   * in/out record block: u32 count at +0, then count
			   * 16-byte records, then +0x204, and the client reads
			   * back +0, +0x204, +0x488 and +0x48c after the call
			   * (libnvidia-eglcore.so.570.144 file offsets
			   * 0xecd45f..0xecd475). The readiness wait itself
			   * lives in the client's engine loop
			   * (0xd6ef40..0xd6f0ab polling byte +0x1b038 of the
			   * engine object, which a91ea0 recomputes from many
			   * state fields), so the reply words below are
			   * runtime-tunable for a single-cycle sweep without
			   * rebuilding: the wall2_a097_* module parameters.
			   *
			   * Reply: verbatim echo (the request records are the
			   * client's own query data) with the tunable words
			 * applied. Defaults keep the completion-style flag.
			 */
		u8 *rp = reply + ctrl_hdr;
		const u8 *pp = req_data + ctrl_hdr;

		if (req.paramsSize >= 0x490 &&
		    req.paramsSize + ctrl_hdr <=
				GSPRM_MAX_SINGLE_ELEM_DATA) {
			u32 count = 0, flag;
			static const u32 *const recp[8] = {
				&gsp_rm_a097_rec0, &gsp_rm_a097_rec1,
				&gsp_rm_a097_rec2, &gsp_rm_a097_rec3,
				&gsp_rm_a097_rec4, &gsp_rm_a097_rec5,
				&gsp_rm_a097_rec6, &gsp_rm_a097_rec7,
			};
			int i;

			memcpy(rp, pp, req.paramsSize);
			memcpy(&count, pp, 4);
			memcpy(&flag, pp + 0x204, 4);
			if (gsp_rm_a097_count != ~0u)
				*(u32 *)(rp + 0) = gsp_rm_a097_count;
			for (i = 0; i < 8; i++) {
				if (*recp[i] != ~0u)
					*(u32 *)(rp + 4 + i * 4) = *recp[i];
			}
			*(u32 *)(rp + 0x204) = gsp_rm_a097_flag;
			*(u32 *)(rp + 0x488) = gsp_rm_a097_v488;
			*(u32 *)(rp + 0x48c) = gsp_rm_a097_v48c;
			if (gsp_sema_dbg)
				nv_vgpu_info(ctx->vgpu,
					     "vgsp-rm: ctrl 0x2080a097: echoed %u bytes (count=%u, req flag=%u) -> flag=%u v488=0x%x v48c=0x%x",
					     req.paramsSize, count, flag,
					     gsp_rm_a097_flag, gsp_rm_a097_v488,
					     gsp_rm_a097_v48c);
			out_status = 0;
			out_params_size = req.paramsSize;
		} else {
			out_status = 0;
			out_params_size = 0;
		}
		break;
	}

	case 0x90960106: { /* NV04_VID_HEAP_CONTROL block-index range (m112b) */
		u8 *rp = reply + ctrl_hdr;
		const u8 *pp = req_data + ctrl_hdr;

		if (req.paramsSize >= 12) {
			memcpy(rp, pp, req.paramsSize);
			*(u32 *)(rp + 0) = gsp_rm_9096_lo;
			*(u32 *)(rp + 4) = gsp_rm_9096_hi;
			if (gsp_sema_dbg)
				nv_vgpu_info(ctx->vgpu,
					     "vgsp-rm: ctrl 0x90960106 -> first=%u last=%u",
					     gsp_rm_9096_lo, gsp_rm_9096_hi);
		}
		out_status = 0;
		out_params_size = req.paramsSize;
		break;
	}

	case 0x90960107: { /* NV04_VID_HEAP_CONTROL block entry by index (m112b) */
		u8 *rp = reply + ctrl_hdr;
		const u8 *pp = req_data + ctrl_hdr;

		if (req.paramsSize >= 56) {
			memcpy(rp, pp, req.paramsSize);
			*(u64 *)(rp + 0x00) = (u64)gsp_rm_9096_ent_addr;
			*(u64 *)(rp + 0x08) = (u64)gsp_rm_9096_ent_size;
			*(u32 *)(rp + 0x28) = gsp_rm_9096_ent_type;
			*(u8 *)(rp + 0x30) = (u8)gsp_rm_9096_ent_flag;
			if (gsp_sema_dbg)
				nv_vgpu_info(ctx->vgpu,
					     "vgsp-rm: ctrl 0x90960107 -> addr=0x%x size=0x%x type=%u flag=%u",
					     gsp_rm_9096_ent_addr,
					     gsp_rm_9096_ent_size,
					     gsp_rm_9096_ent_type,
					     gsp_rm_9096_ent_flag);
		}
		out_status = 0;
		out_params_size = req.paramsSize;
		break;
	}

	default:
		/*
		 * Unknown control command - return success with zeroed params.
		 * Do NOT echo the request: pure queries pass uninitialized
		 * stack structs as input (e.g. DISPLAY_GET_IP_VERSION), so an
		 * echo hands the driver its own stack garbage as the answer.
		 */
		if (gsp_sema_dbg)
			nv_vgpu_info(ctx->vgpu, "vgsp-rm: RM_CONTROL unknown cmd=0x%x -> generic SUCCESS",
				     req.cmd);
		/*
		 * Dump small request params so mapping/alloc controls that
		 * carry PAs can be identified (rate-limited).
		 */
		if (gsp_sema_dbg && req.paramsSize && req.paramsSize <= 96 &&
		    rm->ctrl_param_dumps < 400) {
			rm->ctrl_param_dumps++;
			nv_vgpu_info(ctx->vgpu,
				     "vgsp-rm:   ctrl 0x%x params[0..%u]=%*phN",
				     req.cmd, req.paramsSize, req.paramsSize,
				     req_data + ctrl_hdr);
		}
		out_status = 0;
		out_params_size = req.paramsSize;
		break;

	case 0x20810107: { /* NV2081_BINAPI reserved-interface method 7 */
		/*
		 * SESSION 153-CONTINUED-17: the guest GL client
		 * (libnvidia-glcore 570.144, file offset 0xFC74A6) sends this
		 * 2-byte query right after allocating its BINAPI object and
		 * CONSUMES REPLY BYTE [1] AS A FEATURE FLAG:
		 *
		 *   glcore+0xFC74D9: cmpb $0x0, 0x131(%rsp)
		 *   glcore+0xFC74E1: setne 0x203(%r14)   ; flag = replies[1]
		 *
		 * and the flag gates 3D method emission into the command
		 * buffer:
		 *
		 *   glcore+0xB5B48B: mov 0x1248(%r14),%rax
		 *                    cmpb $0x0,0x203(%rax)
		 *                    je <skip>
		 *   glcore+0xB5B49B: movabs $0xf020010e66,%rdi
		 *                    mov %rdi,(0x80(%r14))  ; emit + advance
		 *
		 * With the historical {0,0} generic reply the flag stays 0 and
		 * the client's submission pipeline never activates (no GL
		 * channel, no pushes, black window). binapi07_rep selects the
		 * reply word (LE u16) at runtime so one boot can test the
		 * feature without a rebuild: 0x0101 = both bytes set,
		 * 0x0100 = byte[1] only, 0 = {0,0}. The default depends on the
		 * card, see gsp_rm_binapi07_reply().
		 */
		u8 *rp = reply + ctrl_hdr;
		const u8 *pp = req_data + ctrl_hdr;
		u32 rep = gsp_rm_binapi07_reply(ctx->vgpu);

		if (req.paramsSize >= 2 && req.paramsSize <= 16) {
			memcpy(rp, pp, req.paramsSize);
			rp[0] = rep & 0xff;
			rp[1] = (rep >> 8) & 0xff;
			out_params_size = req.paramsSize;
		} else {
			out_params_size = 0;
		}
		if (gsp_sema_dbg)
			nv_vgpu_info(ctx->vgpu,
				     "vgsp-rm: BINAPI 0x20810107 reply in=%u rep=0x%04x bytes=%02x %02x",
				     req.paramsSize, rep,
				     rp[0], rp[1]);
		out_status = 0;
		break;
	}

	case TU104_CTRL_I2C_TRANSACTION:
		/*
		 * I2C transactions have variable-length FINN-serialized
		 * params: an all-zero reply fails the driver's DeserializeUp
		 * and the calling ioctl never completes (nvidia-smi hang).
		 * Echo the request's serialized params (valid stream) and
		 * report NOT_SUPPORTED - headless vGPU has no DDC/I2C bus.
		 */
		nv_vgpu_info(ctx->vgpu, "vgsp-rm: I2C_TRANSACTION -> NOT_SUPPORTED (echo)");
		out_status = 0x56; /* NV_ERR_NOT_SUPPORTED */
		out_params_size = req.paramsSize;
		if (req.paramsSize &&
		    req.paramsSize + ctrl_hdr <= GSPRM_MAX_SINGLE_ELEM_DATA)
			memcpy(reply + ctrl_hdr,
			       req_data + ctrl_hdr, req.paramsSize);
		break;
	}

	/*
	 * r487/r489 THE GL/VULKAN VASPACE WALL (Xorg/EGL/GZDOOM, every
	 * session to date): the reply must follow the GSP's own large-reply
	 * framing. r487 clamped the echo to fit one 64 KB record; the guest
	 * then refused the record ("Incorrect message length 65528") and,
	 * when it fit, waited for CONTINUATION records that never came
	 * ("rpcRecvPoll timedout for fn 71 continuation record
	 * (remainingSize=0x940)") - rpc.c's _issueRpcLarge consumes the
	 * first frame up to pRpc->maxRpcSize (65080) and then requires
	 * NV_VGPU_MSG_FUNCTION_CONTINUATION_RECORD frames for the rest
	 * (the GSP's own _rpcWriteContinuationEntries). The size is left
	 * unclamped here; gsp_rm_send_rm_control() frames it per that
	 * protocol. Root evidence: cmd 0x2080a0a4 (PERF_VPSTATES_INFO,
	 * paramsSize 67392, FINN-serialized) sent during Xorg VASpace
	 * construction; its failure made vmmCreateVaspace return ffff and
	 * killed GL - and, after the length was fixed, the 3D-engine
	 * selection ("Failed to select a 3D engine") until the framing was
	 * correct.
	 */

rm_control_reply:
	/*
	 * r1791 diagnostic: log every reply that carries a 0xFFFFFFFF word in
	 * its params. The guest's V_Init 4 GiB sysmem/page-table wave has a
	 * 0xFFFFFFFF-1/0xFFFFFFFF-shaped size; this scan decides whether any
	 * host-served control reply could be feeding it (vs the guest's own
	 * RM default). Off by default; read-only.
	 */
	if (gsp_rm_log_ffff_param && out_params_size) {
		u8 *rp = reply + ctrl_hdr;
		u32 off;

		for (off = 0; off + 4 <= out_params_size; off += 4) {
			u32 val;

			memcpy(&val, rp + off, sizeof(val));
			if (val != 0xffffffffu)
				continue;
			/*
			 * A second 0xffffffff word right after means an
			 * all-ones 64-bit value; report it as such.
			 */
			if (off + 8 <= out_params_size) {
				u64 v64;

				memcpy(&v64, rp + off, sizeof(v64));
				if (v64 == ~0ull) {
					nv_vgpu_info(ctx->vgpu,
						     "vgsp-rm: reply FFFF64 cmd=0x%x off=%u (out=%u status=0x%x)",
						     req.cmd, off, out_params_size,
						     out_status);
					off += 4;
					continue;
				}
			}
			nv_vgpu_info(ctx->vgpu,
				     "vgsp-rm: reply FFFFFFFF cmd=0x%x off=%u (out=%u status=0x%x)",
				     req.cmd, off, out_params_size, out_status);
		}
	}
	/*
	 * Real GSP-RM always returns the full requested paramsSize on NV_OK
	 * (zero-padded beyond populated entries). Strict clients such as
	 * nvdriver require n >= hdr + req.paramsSize before copying back.
	 */
	if (out_status == 0 && out_params_size < req.paramsSize &&
	    ctrl_hdr + req.paramsSize <= reply_data_len)
		out_params_size = req.paramsSize;

	/* Build the reply header */
	memcpy(reply + 0, &req.hClient, 4);
	memcpy(reply + 4, &req.hObject, 4);
	memcpy(reply + 8, &req.cmd, 4);
	memcpy(reply + 12, &out_status, 4);
	memcpy(reply + 16, &out_params_size, 4);
	memcpy(reply + 20, &req.flags, 4);
	if (ctrl_hdr > 24u)
		memcpy(reply + 24, req_data + 24, ctrl_hdr - 24u);

	{
		u64 dt_us = div_u64(ktime_get_ns() - t0, 1000);

		if (gsp_sema_dbg)
			nv_vgpu_info(ctx->vgpu,
				     "vgsp-rm: RM_CONTROL reply cmd=0x%x hClient=0x%x hObject=0x%x in=%u out=%u status=0x%x us=%llu",
				     req.cmd, req.hClient, req.hObject,
				     req.paramsSize, out_params_size,
				     out_status, dt_us);
		/*
		 * CONT.405: close the beef step row with its outcome so the
		 * last completed step before the retry is unambiguous.
		 */
		if (beef) {
			static u32 beef_done_log;

			if (beef_done_log < 128) {
				beef_done_log++;
				nv_vgpu_info(ctx->vgpu,
					     "vgsp-rm: beef done cmd=0x%x -> status=0x%x out=%u",
					     req.cmd, out_status,
					     out_params_size);
			}
		}
	}

	if (gsp_rm_send_rm_control(ctx, sequence, reply,
				   ctrl_hdr + out_params_size))
		nv_vgpu_err(ctx->vgpu, "vgsp-rm: RM_CONTROL reply send failed cmd=0x%x",
			    req.cmd);
	else
		rm->rpcs_replied++;

	kvfree(safe_req);
	kvfree(reply);
}

/*
 * r510gl: DUP_OBJECT (function 21) - NVOS55_PARAMETERS echo with status=NV_OK.
 *
 * The guest driver dups an object into a second client at EGL/GLX
 * MakeCurrent time (memory and VASpace objects: the GL context's client
 * shares the device's allocations), and the historical generic-SUCCESS
 * default replied with an EMPTY payload - the driver's reply must carry the
 * params struct back (rpc_dup_object_v03_00 = NVOS55_PARAMETERS
 * {hClient, hParent, hObject, hClientSrc, hObjectSrc, flags, status}), so
 * an empty reply failed the call and the driver tore the whole EGL session
 * down (guest witness: 'RPC UNKNOWN(21) seq=0 len=60 -> generic SUCCESS',
 * immediately followed by the session's FREE cascade and
 * eglMakeCurrent -> EGL_BAD_ALLOC (0x3003), 2026-10-23 r510).
 *
 * The emulation does not model per-object state for these classes (controls
 * and allocs are answered from the request), so the echo with NV_OK is the
 * complete answer; the dup'd handle is used by later calls exactly like the
 * source handle.
 */
static void gsp_rm_handle_dup_object(struct gsp_emu_context *ctx,
				     const u8 *elem, u32 sequence)
{
	struct gsp_rm_emu *rm = ctx->rm_emu;
	const struct gsprm_rpc_header *hdr =
		(const struct gsprm_rpc_header *)(elem + gsp_rm_elem_hdr_size(rm));
	const u8 *req = elem + gsp_rm_elem_hdr_size(rm) + sizeof(*hdr);
	u8 params[28];	/* NVOS55_PARAMETERS_v03_00 */
	u32 hDstClient = 0, hDstObject = 0, hSrcClient = 0, hSrcObject = 0;

	if (hdr->length >= sizeof(*hdr) + sizeof(params))
		memcpy(params, req, sizeof(params));
	else
		memset(params, 0, sizeof(params));

	memcpy(&hDstClient, params + 0, 4);
	memcpy(&hDstObject, params + 8, 4);
	memcpy(&hSrcClient, params + 12, 4);
	memcpy(&hSrcObject, params + 16, 4);
	memset(params + 24, 0, 4);	/* status = NV_OK */

	nv_vgpu_info(ctx->vgpu,
		     "vgsp-rm: DUP_OBJECT hDstClient=0x%x hDstObject=0x%x hSrcClient=0x%x hSrcObject=0x%x seq=%u -> NV_OK echo",
		     hDstClient, hDstObject, hSrcClient, hSrcObject, sequence);

	/*
	 * CONT.407: when the duplicated object is a published VA space, the
	 * destination client's new handle names the SAME page directory (the
	 * GL client dups X's VAS 0x10005 as 0xbfef0001 and allocates its GR
	 * channel with that hVASpace). Register the alias so the channel-
	 * scoped lookup resolves the gpfifo VA through the client's own
	 * directory instead of the newest-first global walk (r1702/r1703
	 * answered 0x1bcfff0/ap=2 because 0xbfef0001 was never known).
	 * Non-VAS dups simply return false and stay a pure handle echo.
	 */
	{
		u32 dst_vas_key = gsp_rm_vas_key(ctx->vgpu, hDstClient,
						 hDstObject);
		u32 src_vas_key = gsp_rm_vas_key(ctx->vgpu, hSrcClient,
						 hSrcObject);

		if (gsp_sema_service_vaspace_alias_client(ctx->vgpu,
							  hDstClient,
							  dst_vas_key,
							  hSrcClient,
							  src_vas_key))
			nv_vgpu_info(ctx->vgpu,
				     "vgsp-rm: DUP_OBJECT VAS alias h=0x%x -> src h=0x%x (gpfifo VA now resolves through the source directory)\n",
				     dst_vas_key, src_vas_key);
	}
	gsp_phys_verbatim_vas_alias(ctx->vgpu, hDstClient, hDstObject,
				    hSrcClient, hSrcObject);

	/*
	 * CONT.438: a duplicated memory object keeps the same physical base
	 * under the destination client's handle (the client may pass the dup
	 * as hUserdMemory).
	 */
	if (gsp_rm_mem_object_alias(rm, hDstClient, hDstObject,
				    hSrcClient, hSrcObject))
		nv_vgpu_info(ctx->vgpu,
			     "vgsp-rm: DUP_OBJECT mem-object alias h=0x%x (client 0x%x) -> src h=0x%x (client 0x%x)\n",
			     hDstObject, hDstClient, hSrcObject, hSrcClient);

	/*
	 * Small delay before the reply: same reply-matching race mitigation as
	 * FREE/UNLOADING.
	 */
	udelay(2000);

	if (gsp_rm_send(ctx, GSPRM_RPC_FUNC_DUP_OBJECT, sequence, 0,
			params, sizeof(params)))
		nv_vgpu_err(ctx->vgpu, "vgsp-rm: DUP_OBJECT reply send failed");
	else
		rm->rpcs_replied++;
}

/*
 * GSP_RM_FREE (function 10) - NVOS00_PARAMETERS echo with status=NV_OK.
 *
 * rpc_gsp_free: { hRoot, hObjectParent, hObjectOld, status }. Echo the
 * request's params back with status=0 so the driver's free rpc_message is a
 * complete well-formed record. (The poll match is function-only; the echo
 * keeps the post-poll result struct self-consistent.)
 */
static void gsp_rm_handle_free(struct gsp_emu_context *ctx, const u8 *elem,
			       u32 sequence)
{
	struct gsp_rm_emu *rm = ctx->rm_emu;
	const struct gsprm_rpc_header *hdr =
		(const struct gsprm_rpc_header *)(elem + gsp_rm_elem_hdr_size(rm));
	const u8 *req = elem + gsp_rm_elem_hdr_size(rm) + sizeof(*hdr);
	u8 params[16]; /* NVOS00_PARAMETERS: hRoot, hObjectParent, hObjectOld, status */
	u32 hObjOld = 0, hRoot = 0;
	u32 removed = 0, i;

	if (hdr->length >= sizeof(*hdr) + sizeof(params))
		memcpy(params, req, sizeof(params));
	else
		memset(params, 0, sizeof(params));

	memcpy(&hRoot, params + 0, 4);
	memcpy(&hObjOld, params + 8, 4);
	memset(params + 12, 0, 4); /* status = NV_OK */

	gsp_rm_mem_object_retire(rm, hRoot, hObjOld);
	if (vgsp_is_host_client(ctx->vgpu))
		vgsp_host_disp_free_object(ctx->vgpu, hRoot, hObjOld);
	/* Retire the service channel and hardware lane together, before its VAS. */
	gsp_phys_verbatim_on_free(ctx->vgpu, hRoot, hObjOld);
	/*
	 * Kernel CeUtils scrubber (hVas=0xc on R570/R580, 0xb on R620+) and
	 * GB10B RC watchdog (hVas=0xcaf00000) free their temporary
	 * SHARED_MANAGEMENT handle right after COPY_SERVER_PDES while their
	 * channels continue using the underlying kernel PDB; keep those
	 * kernel PDBs in svc.vas[] until UNSET_PAGE_DIRECTORY / guest reset
	 * so memmgrInitCeUtils / svc_scrub_pass() resolve VAs cleanly.
	 */
	if (hObjOld == hRoot && ctx->vgpu && hRoot) {
		if (ctx->vgpu->is_wddm_guest)
			gsp_sema_service_vaspace_del_client(ctx->vgpu, hRoot,
							    hRoot ^ 0xff000850u);
		/* Never a key that a live client registered, see above. */
		gsp_rm_kern_vas_retire(rm, ctx->vgpu, hRoot);
		/* Evict any parked VAS candidates owned by the exiting client. */
		gsp_sema_service_vaspace_del_client(ctx->vgpu, hRoot, 0);
	}
	if (hObjOld != hRoot &&
	    !(hObjOld == 0xcu || hObjOld == 0xbu || hObjOld == 0xff000870u ||
	      (ctx->vgpu && ctx->vgpu->is_gb10b && hObjOld == 0xcaf00000u)))
		gsp_sema_service_vaspace_del_client(ctx->vgpu, hRoot,
						    (hObjOld == 0xff000850u) ?
						    (hRoot ^ hObjOld) : hObjOld);
	gsp_rm_dev_vas_retire(ctx, hRoot, hObjOld);
	gsp_rm_tsg_vas_retire(ctx->vgpu, hRoot, hObjOld);
	gsp_rm_ctxshare_vas_retire(ctx->vgpu, hRoot, hObjOld);
	gsp_rm_chan_obj_retire(rm, hRoot, hObjOld);

	/*
	 * Retire event records that refer to the object being freed. Posting an
	 * event for a freed (hClient, hEvent) pair makes the guest RM assert in
	 * CliGetEventInfo (kernel_gsp.c:466) and drop the record; a freed
	 * client's notifier events (hSrcResource 0) linger across runs and the
	 * fallback wake-up nudge would hit them. Also retire a client's events
	 * when its root object is freed (hObjOld == hRoot).
	 *
	 * m176: the hEvent match must also match the owning client. Handle
	 * values are recycled across runs, so a late FREE of an old client's
	 * hEvent must never retire a new client's record with the same numeric
	 * handle - the new client's completion wake-up would be lost and it
	 * would wait forever (late-client stall class). hRoot is the freeing
	 * client's own handle in NVOS00_PARAMETERS.
	 */
	for (i = 0; i < rm->events_n; i++) {
		if (!rm->events[i].valid)
			continue;
		if ((rm->events[i].h_event == hObjOld &&
		     (!hRoot || rm->events[i].h_client == hRoot)) ||
		    (hObjOld && hObjOld == hRoot &&
		     rm->events[i].h_client == hRoot)) {
			rm->events[i].valid = false;
			removed++;
		}
	}
	if (removed)
		nv_vgpu_info(ctx->vgpu,
			     "vgsp-rm: retired %u event record(s) on FREE hObjOld=0x%x hRoot=0x%x",
			     removed, hObjOld, hRoot);

	/*
	 * CONT.406: if this is a GR object we noted at alloc time, name the
	 * class and the keep time. A ~0 ms keep means the alloc reply (or the
	 * client's params copy-out) was rejected; a longer keep means the
	 * client proceeded and cleaned up after a later step failed.
	 */
	{
		u32 gcls = 0;
		unsigned long gat = 0;

		if (gsp_rm_grobj_retire(hObjOld, &gcls, &gat) &&
		    rm->gr3d_free_log < GSPRM_GR3D_LOG_MAX) {
			rm->gr3d_free_log++;
			nv_vgpu_info(ctx->vgpu,
				     "vgsp-rm: gr-obj free h=0x%x class=0x%x after %ums (client kept it)",
				     hObjOld, gcls,
				     jiffies_to_msecs(jiffies - gat));
		}
	}

	if (gsp_sema_dbg)
		nv_vgpu_info(ctx->vgpu, "vgsp-rm: FREE hObjOld=0x%x seq=%u cmd_read=%u stat_write=%u",
			     hObjOld, sequence, rm->cmd_read, rm->stat_write);

	/*
	 * Small delay before FREE/UNLOADING replies: mitigates an intermittent
	 * driver-side reply-matching race in the cleanup path.
	 */
	udelay(2000);

	if (gsp_rm_send(ctx, GSPRM_RPC_FUNC_FREE, sequence, 0,
			params, sizeof(params)))
		nv_vgpu_err(ctx->vgpu, "vgsp-rm: FREE reply send failed");
	else
		rm->rpcs_replied++;
}

/*
 * Handle one command-queue record (first element). For async init RPCs we
 * just consume. Synchronous RPCs get a reply; per-function handlers are
 * implemented iteratively (unknown ones get a generic success reply).
 */
static bool gsp_rm_alloc_interesting(u32 class_id)
{
	/* Boring classes already decoded: root/device/subdevice */
	switch (class_id) {
	case 0x00:	/* NV01_ROOT */
	case 0x80:	/* NV01_DEVICE_0 */
	case 0x2080:	/* NV20_SUBDEVICE_0 */
	case 0x2081:	/* NV2081_BINAPI */
		return false;
	default:
		return true;
	}
}

/*
 * SET_PAGE_DIRECTORY (54) / UNSET_PAGE_DIRECTORY (79)
 *
 * The driver builds the page tables of the GPU VA spaces it owns and hands the
 * top-level directory to the GPU here. The parameters are
 *   { u64 physAddress; u32 numEntries; u32 flags; u32 hVASpace; u32 chId;
 *     u32 subDeviceId; u32 pasid; }
 * (flags bits 1:0: 0 = vidmem aperture, 1 = sysmem coherent,
 * 2 = sysmem non-coherent).
 *
 * Recording the directory lets the progress service translate that VA space's
 * addresses directly (four-level walk), which is how the client's semaphore
 * waits are completed; it also removes the need for heuristic discovery.
 */
static void gsp_rm_handle_set_page_directory(struct gsp_emu_context *ctx,
					     const u8 *elem, u32 sequence,
					     u32 length)
{
	const u8 *p = elem + gsp_rm_elem_hdr_size(ctx->rm_emu) +
		      sizeof(struct gsprm_rpc_header);
	struct sema_vaspace_desc desc;
	u64 phys = 0;
	u32 h_client = 0;
	u32 num_entries = 0, flags = 0, h_vas = 0, ch_id = 0, subdev = 0, pasid = 0;

	/*
	 * Wire layout: a 16-byte message header (hClient, hObject, ...)
	 * followed by the control's own parameters
	 * { u64 physAddress; u32 numEntries; u32 flags; u32 hVASpace; u32 chId;
	 *   u32 subDeviceId; u32 pasid; }.
	 */
	if (length >= 4)
		memcpy(&h_client, p + 0, 4);
	if (length >= 44) {
		memcpy(&phys, p + 16, 8);
		memcpy(&num_entries, p + 24, 4);
		memcpy(&flags, p + 28, 4);
		memcpy(&h_vas, p + 32, 4);
		memcpy(&ch_id, p + 36, 4);
		memcpy(&subdev, p + 40, 4);
		memcpy(&pasid, p + 44, 4);
	}

	{
		char dump[200];
		int o = 0, i;
		u32 dlen = min_t(u32, length, 80);

		for (i = 0; i < (int)dlen; i += 4) {
			u32 v = 0;

			memcpy(&v, p + i, 4);
			o += snprintf(dump + o, sizeof(dump) - o, "%08x ",
				      v);
		}
		nv_vgpu_info(ctx->vgpu,
			     "vgsp-rm: SET_PAGE_DIRECTORY len=%u payload: %s",
			     length, dump);
	}
	nv_vgpu_info(ctx->vgpu,
		     "vgsp-rm: SET_PAGE_DIRECTORY pdb=0x%llx entries=%u flags=0x%x hVASpace=0x%x chId=0x%x subDev=%u pasid=%u len=%u",
		     phys, num_entries, flags, h_vas, ch_id, subdev, pasid,
		     length);

	if (phys && num_entries) {
		u32 vas_key = gsp_rm_vas_key(ctx->vgpu, h_client, h_vas);

		if (h_vas == 0xbu || h_vas == 0xcu)
			gsp_rm_kern_vas_note(ctx->rm_emu, h_client, h_vas);

		memset(&desc, 0, sizeof(desc));
		desc.vgpu = ctx->vgpu;
		desc.h_vaspace = vas_key;
		desc.h_client = h_client;
		desc.pdb = phys;
		desc.num_entries = num_entries;
		desc.b_vidmem = (flags & 0x3) == 0;
		/* CONT.400: RM's own SET_PAGE_DIRECTORY is authoritative. */
		desc.verified = true;
		gsp_sema_service_vaspace_add(&desc);
		gsp_phys_verbatim_vas_note(ctx->vgpu, h_client, vas_key, phys,
					   num_entries, desc.b_vidmem);

		/*
		 * Show the first entries of the directory: they are the ground
		 * truth for the walk.
		 */
		{
			u64 peek[4] = {0};
			char b[128];
			int i, o = 0, rc = -ENODEV;

			if (desc.b_vidmem) {
				u8 *base = ctx->vgpu->bars[1].vaddr;

				/*
				 * Bound against the emulated vidmem shadow
				 * size, not the physical BAR1 aperture: vidmem
				 * offsets above the aperture (e.g. 262M in the
				 * 512M turing type) are legitimate (ISSUE-0002
				 * r75b).
				 */
				if (base && phys + sizeof(peek) <=
					    nv_vgpu_fb_emul_size(ctx->vgpu)) {
					memcpy(peek, base + phys, sizeof(peek));
					rc = 0;
				}
			} else {
				rc = gsp_rm_read_dev(ctx->vgpu, phys, peek,
						     sizeof(peek));
			}
			if (!rc) {
				for (i = 0; i < 4; i++)
					o += snprintf(b + o, sizeof(b) - o,
						      "%016llx ", peek[i]);
				nv_vgpu_info(ctx->vgpu,
					     "vgsp-rm:   directory[0..3]: %s", b);
			}
		}
	}

	if (gsp_rm_send(ctx, GSPRM_RPC_FUNC_SET_PAGE_DIRECTORY, sequence, 0,
			NULL, 0))
		nv_vgpu_err(ctx->vgpu, "vgsp-rm: SET_PAGE_DIRECTORY reply send failed");
}

static void gsp_rm_handle_unset_page_directory(struct gsp_emu_context *ctx,
					       const u8 *elem, u32 sequence,
					       u32 length)
{
	const u8 *p = elem + gsp_rm_elem_hdr_size(ctx->rm_emu) +
		      sizeof(struct gsprm_rpc_header);
	u32 h_client = 0, h_vas = 0, vas_key = 0;

	if (length >= 12) {
		memcpy(&h_client, p + 0, 4);
		memcpy(&h_vas, p + 8, 4);
	} else if (length >= 4) {
		memcpy(&h_vas, p, 4);
	}

	vas_key = gsp_rm_vas_key(ctx->vgpu, h_client, h_vas);

	nv_vgpu_info(ctx->vgpu,
		     "vgsp-rm: UNSET_PAGE_DIRECTORY hClient=0x%x hVASpace=0x%x key=0x%x len=%u",
		     h_client, h_vas, vas_key, length);
	if (vas_key && h_vas != 0xcu && h_vas != 0xbu &&
	    vas_key != 0xff000870u) {
		gsp_sema_service_vaspace_del_client(ctx->vgpu, h_client,
						    vas_key);
		gsp_phys_verbatim_vas_unset(ctx->vgpu, h_client, vas_key);
	}

	if (gsp_rm_send(ctx, GSPRM_RPC_FUNC_UNSET_PAGE_DIRECTORY, sequence, 0,
			NULL, 0))
		nv_vgpu_err(ctx->vgpu, "vgsp-rm: UNSET_PAGE_DIRECTORY reply send failed");
}

/*
 * NVA080 virtual-display surface RPCs.
 *
 * The guest kernel's vgpuapiCtrlCmdVgpuDisplaySetSurfaceProperties_IMPL
 * converts the X driver's hMemory surface to a physical offset inside the
 * vGPU frame buffer and forwards it as NV_VGPU_MSG_FUNCTION_SET_SURFACE_
 * PROPERTIES.  The payload is rpc_set_surface_properties_v07_07: hClient
 * followed by the 18-word NVA080_CTRL_VGPU_DISPLAY_SET_SURFACE_PROPERTIES_
 * v07_07 structure.  The emulated vGPU frame buffer is the BAR1 shadow, so
 * the physical offset is a shadow offset; record it and present it through
 * the same scanout window the physical path uses.  CLEANUP_SURFACE clears
 * the head (headIndex is the first word of rpc_cleanup_surface_v03_00).
 *
 * This is the console/VNC surface hand-off the X virtual display HAL uses;
 * it is a vGPU RPC, not a GSP_RM_CONTROL, so it needs its own reply.
 */
#define GSPRM_VGPU_SURF_WORDS	18
static void gsp_rm_handle_vgpu_surface_rpc(struct gsp_emu_context *ctx,
					   const struct gsprm_rpc_header *hdr,
					   u32 sequence)
{
	const u8 *p = (const u8 *)hdr + sizeof(*hdr);
	u32 plen = hdr->length > sizeof(*hdr) ? hdr->length - sizeof(*hdr) : 0;
	u32 v[GSPRM_VGPU_SURF_WORDS] = { 0 };

	if (hdr->function == GSPRM_RPC_FUNC_SET_SURFACE_PROPERTIES) {
		struct gsp_disp_surface s;
		u32 h_client = 0;

		if (plen >= 4)
			memcpy(&h_client, p, 4);
		if (plen > 4)
			memcpy(v, p + 4, min_t(u32, plen - 4, sizeof(v)));
		memset(&s, 0, sizeof(s));
		s.head = v[0];
		s.is_primary = v[1];
		s.offset = v[2];
		s.layout = v[3];
		s.block_height = v[4];
		s.pitch = v[5];
		s.format = v[6];
		s.width = v[7];
		s.height = v[8];
		s.rect_width = v[11];
		s.rect_height = v[12];
		s.size = v[13];
		s.fb_offset = v[2];
		s.from_fb = true;
		nv_vgpu_info(ctx->vgpu,
			     "vgsp-rm: VGPU SET_SURFACE hClient=0x%x head=%u primary=%u off=0x%x type=%u blk=%u pitch=%u fmt=0x%x %ux%u rect=%ux%u size=0x%x kind=0x%x hwdev=0x%x hwh=0x%x page=0x%x plen=%u",
			     h_client, v[0], v[1], v[2], v[3], v[4], v[5],
			     v[6], v[7], v[8], v[11], v[12], v[13], v[14],
			     v[15], v[16], v[17], plen);
		if (gsp_rm_vgpu_disp_enabled(ctx))
			gsp_disp_engine_surface_set(ctx->vgpu, &s);
	} else {
		u32 head = 0;

		if (plen >= 4)
			memcpy(&head, p, 4);
		nv_vgpu_info(ctx->vgpu,
			     "vgsp-rm: VGPU CLEANUP_SURFACE head=%u plen=%u",
			     head, plen);
		if (gsp_rm_vgpu_disp_enabled(ctx))
			gsp_disp_engine_surface_cleanup(ctx->vgpu, head);
	}

	if (gsp_rm_send(ctx, hdr->function, sequence, 0, NULL, 0))
		nv_vgpu_err(ctx->vgpu, "vgsp-rm: %s reply send failed",
			    gsp_rm_rpc_name(hdr->function));
	else
		ctx->rm_emu->rpcs_replied++;
}

static void gsp_rm_handle_element(struct gsp_emu_context *ctx, const u8 *elem,
				  size_t elem_bytes)
{
	struct gsp_rm_emu *rm = ctx->rm_emu;
	u32 ehdr = gsp_rm_elem_hdr_size(rm);
	const struct gsprm_rpc_header *hdr;
	u32 function, sequence, msg_len = 0;

	if (!elem || elem_bytes < (size_t)ehdr + sizeof(*hdr))
		return;
	hdr = (const struct gsprm_rpc_header *)(elem + ehdr);
	if (hdr->length < sizeof(*hdr) ||
	    check_add_overflow(ehdr, hdr->length, &msg_len) ||
	    (size_t)msg_len > elem_bytes) {
		pr_warn_ratelimited("vgsp-rm: rejecting malformed RPC element ehdr=%u len=%u avail=%zu fn=%u\n",
				    ehdr, hdr->length, elem_bytes, hdr->function);
		return;
	}
	function = hdr->function;
	sequence = hdr->sequence;

	rm->rpcs_seen++;

	if (ctx->vgpu && ctx->vgpu->is_gb10b && rm->rpcs_seen <= 140) {
		u32 extra0 = 0, extra1 = 0, extra2 = 0;
		const u8 *pl = elem + ehdr + sizeof(struct gsprm_rpc_header);

		if (hdr->length >= sizeof(struct gsprm_rpc_header) + 16) {
			memcpy(&extra0, pl + 0, 4);
			memcpy(&extra1, pl + 8, 4);
			memcpy(&extra2, pl + 12, 4);
		}
		nv_vgpu_info(ctx->vgpu,
			     "vgsp-gb10b-seq #%3llu: fn=%u(%s) len=%u w0=0x%x w2=0x%x w3=0x%x",
			     rm->rpcs_seen, function, gsp_rm_rpc_name(function),
			     hdr->length, extra0, extra1, extra2);
	}

	/*
	 * The handlers below send the reply. Start the settle window first, or
	 * a job sent right after the reply could still skip its walk.
	 */
	if (vgsp_perf_defaults(ctx->vgpu) &&
	    !(function == GSPRM_RPC_FUNC_GSP_RM_CONTROL &&
	      gsp_rm_control_keeps_ptes(ctx, elem, elem_bytes)))
		gsp_phys_verbatim_note_pte_dirty();

	switch (function) {
	case GSPRM_RPC_FUNC_GSP_SET_SYSTEM_INFO:
	case GSPRM_RPC_FUNC_SET_REGISTRY:
		/*
		 * Async init RPCs - fire and forget, no reply expected.
		 * Guest was treating SUCCESS replies as "unexpected events".
		 */
		nv_vgpu_info(ctx->vgpu, "vgsp-rm: async RPC %s(%u) seq=%u len=%u -> NO REPLY (fire-and-forget)",
			     gsp_rm_rpc_name(function), function, sequence,
			     hdr->length);
		/*
		 * Detect Windows WDDM early from GspSystemInfo.bTdrEventSupported
		 * (offset 909 across 570..610+ GspSystemInfo ABI) before
		 * FIFO_GET_DEVICE_INFO_TABLE is queried.
		 */
		if (ctx->vgpu && !ctx->vgpu->is_gb10b &&
		    function == GSPRM_RPC_FUNC_GSP_SET_SYSTEM_INFO) {
			const u8 *pl = elem + ehdr +
				       sizeof(struct gsprm_rpc_header);
			u32 plen = hdr->length > sizeof(struct gsprm_rpc_header) ?
				   hdr->length - sizeof(struct gsprm_rpc_header) : 0;
			if (plen >= 920 && pl[909]) {
				ctx->vgpu->is_wddm_guest = true;
				nv_vgpu_info(ctx->vgpu,
					     "vgsp-rm: WDDM guest detected via GSP_SET_SYSTEM_INFO (bTdrEventSupported=%u)",
					     pl[909]);
			}
		}
		if (ctx->vgpu && ctx->vgpu->is_gb10b) {
			const u8 *pl = elem + ehdr +
				       sizeof(struct gsprm_rpc_header);
			u32 plen = hdr->length > sizeof(struct gsprm_rpc_header) ?
				   hdr->length - sizeof(struct gsprm_rpc_header) : 0;
			if (function == GSPRM_RPC_FUNC_GSP_SET_SYSTEM_INFO && plen >= 928) {
				u8 gargs[96];

				if (rm->gsp_args_gpa &&
				    !gsp_rm_read(ctx, rm->gsp_args_gpa, gargs, sizeof(gargs))) {
					nv_vgpu_info(ctx->vgpu,
						     "vgsp-gb10b-bootdump: gsp_args[0..48]=%*phN gsp_args[48..96]=%*phN",
						     48, gargs, 48, gargs + 48);
				}
				nv_vgpu_info(ctx->vgpu,
					     "vgsp-gb10b-bootdump: SYSINFO len=%u [0..64]=%*phN",
					     plen, 64, pl);
				nv_vgpu_info(ctx->vgpu,
					     "vgsp-gb10b-bootdump: SYSINFO [64..128]=%*phN",
					     64, pl + 64);
				nv_vgpu_info(ctx->vgpu,
					     "vgsp-gb10b-bootdump: SYSINFO [128..160]=%*phN [836..888]=%*phN",
					     32, pl + 128, 52, pl + 836);
				nv_vgpu_info(ctx->vgpu,
					     "vgsp-gb10b-bootdump: SYSINFO [888..%u]=%*phN",
					     min_t(u32, plen, 936u),
					     (int)(min_t(u32, plen, 936u) - 888u),
					     pl + 888);
			} else if (function == GSPRM_RPC_FUNC_SET_REGISTRY && plen >= 8) {
				u32 tsz = 0, nent = 0, k;

				memcpy(&tsz, pl, 4);
				memcpy(&nent, pl + 4, 4);
				nv_vgpu_info(ctx->vgpu,
					     "vgsp-gb10b-bootdump: REGISTRY len=%u tsz=%u nent=%u",
					     plen, tsz, nent);
				for (k = 0; k < nent && k < 64 &&
				     8u + (k + 1u) * 16u <= plen; k++) {
					u32 noff = 0, val = 0, nmax;
					u8 typ = pl[8u + k * 16u + 4u];
					const char *nm;

					memcpy(&noff, pl + 8u + k * 16u, 4);
					memcpy(&val, pl + 8u + k * 16u + 8u, 4);
					if (noff < plen) {
						nm = (const char *)(pl + noff);
						nmax = plen - noff;
					} else {
						nm = "?";
						nmax = 1u;
					}
					nv_vgpu_info(ctx->vgpu,
						     "vgsp-gb10b-bootdump:   reg[%2u] typ=%u %.*s = 0x%x (%u)",
						     k, typ,
						     (int)strnlen(nm, nmax),
						     nm, val, val);
				}
			}
		}
		rm->rpcs_replied++;
		return;

	case GSPRM_RPC_FUNC_CONTINUATION_RECORD:
		/*
		 * r489: a CONTINUATION_RECORD from the driver is ONE-WAY data
		 * - the tail of a multi-frame request (its _issueRpcLarge
		 * sends frame 1 then continuation records). The old reply
		 * here was a guess ("driver expects a reply"); it injected an
		 * extra fn-71 record into the reply stream that the driver
		 * drained as an event ("Unexpected RPC event from GPU0: 0x47")
		 * and it corrupted the framing of our own large replies
		 * (which use fn-71 continuations the other way). Consume
		 * silently: the driver waits only for the reply to frame 1.
		 */
		rm->rpcs_replied++;
		return;

	case GSPRM_RPC_FUNC_SET_GUEST_SYSTEM_INFO:
		gsp_rm_handle_set_guest_system_info(ctx, elem, sequence);
		return;

	case GSPRM_RPC_FUNC_GET_GSP_STATIC_INFO:
		gsp_rm_handle_get_static_info(ctx, elem, sequence);
		return;

	case GSPRM_RPC_FUNC_GSP_RM_ALLOC:
		gsp_rm_handle_rm_alloc(ctx, elem, sequence);
		gsp_phys_verbatim_note_pte_dirty();
		return;

	case GSPRM_RPC_FUNC_GSP_RM_CONTROL:
		gsp_rm_handle_rm_control(ctx, elem, elem_bytes, sequence);
		if (gsp_rm_control_keeps_ptes(ctx, elem, elem_bytes))
			gsp_phys_verbatim_note_pte_flushed();
		else
			gsp_phys_verbatim_note_pte_dirty();
		return;

	case GSPRM_RPC_FUNC_FREE:
		gsp_rm_handle_free(ctx, elem, sequence);
		gsp_phys_verbatim_note_pte_dirty();
		return;

	case GSPRM_RPC_FUNC_DUP_OBJECT:
		gsp_rm_handle_dup_object(ctx, elem, sequence);
		gsp_phys_verbatim_note_pte_dirty();
		return;

	case GSPRM_RPC_FUNC_SET_PAGE_DIRECTORY:
		gsp_rm_handle_set_page_directory(ctx, elem, sequence, hdr->length);
		gsp_phys_verbatim_note_pte_dirty();
		return;

	case GSPRM_RPC_FUNC_UNSET_PAGE_DIRECTORY:
		gsp_rm_handle_unset_page_directory(ctx, elem, sequence, hdr->length);
		gsp_phys_verbatim_note_pte_dirty();
		return;

	case GSPRM_RPC_FUNC_SET_SURFACE_PROPERTIES:
	case GSPRM_RPC_FUNC_CLEANUP_SURFACE:
		gsp_rm_handle_vgpu_surface_rpc(ctx, hdr, sequence);
		return;

	case GSPRM_RPC_FUNC_UPDATE_BAR_PDE:
		/*
		 * UPDATE_BAR_PDE: guest updates BAR page directory entries.
		 * For vGPU, we just acknowledge success. */		nv_vgpu_info(ctx->vgpu, "vgsp-rm: RPC UPDATE_BAR_PDE(%u) seq=%u len=%u -> SUCCESS",
			     function, sequence, hdr->length);
		{
			const u8 *pl = (const u8 *)hdr + sizeof(*hdr);
			u32 n = hdr->length > sizeof(*hdr) ?
				min_t(u32, hdr->length - sizeof(*hdr), 64) & ~3u : 0;
			char dump[256] = "";
			int o = 0;
			u32 i;

			for (i = 0; i < n; i += 4) {
				u32 v = 0;

				memcpy(&v, pl + i, 4);
				o += snprintf(dump + o, sizeof(dump) - o,
					      "%08x ", v);
			}
			nv_vgpu_info(ctx->vgpu,
				     "vgsp-rm:   bar-pde payload: %s", dump);
		}
		/*
		 * GA10x: the BAR2 entry (barType 1, PD3 level) is the root of
		 * the guest's BAR2 page tables; translate BAR3 through it.
		 */
		if (nv_vgpu_bar2_trapped(ctx->vgpu) &&
		    hdr->length >= sizeof(*hdr) + 16) {
			const u8 *pl = (const u8 *)hdr + sizeof(*hdr);
			u32 bar_type;
			u64 entry;

			memcpy(&bar_type, pl, 4);
			memcpy(&entry, pl + 8, 8);
			if (bar_type == 1u)
				nv_vgpu_bar2_set_root(ctx->vgpu, entry);
		}
		if (gsp_rm_send(ctx, function, sequence, 0, NULL, 0))
			nv_vgpu_err(ctx->vgpu, "vgsp-rm: UPDATE_BAR_PDE reply send failed");
		else
			rm->rpcs_replied++;
		gsp_phys_verbatim_note_pte_dirty();
		return;

	case GSPRM_RPC_FUNC_UNLOADING_GUEST_DRIVER:
		/* UNLOADING_GUEST_DRIVER: log for unload-cycle debugging */
		nv_vgpu_info(ctx->vgpu, "vgsp-rm: RPC UNLOADING_GUEST_DRIVER(%u) seq=%u cmd_read=%u stat_write=%u stat_seq=%u",
			     function, sequence,
			     rm->cmd_read, rm->stat_write, rm->stat_seq);
		/*
		 * Small delay before UNLOADING replies: mitigates an intermittent
		 * driver-side reply-matching race in the cleanup path.
		 */
		udelay(2000);
		if (gsp_rm_send(ctx, function, sequence, 0, NULL, 0))
			nv_vgpu_err(ctx->vgpu, "vgsp-rm: UNLOADING reply send failed");
		else
			rm->rpcs_replied++;
		if (ctx->vgpu && ctx->vgpu->arch == VGSP_ARCH_GB202)
			gsp_emu_clear_boot_state(ctx, "GB202 UNLOADING_GUEST_DRIVER");
		else
			gsp_emu_shadow_write32(ctx, GSP_EMU_REG_GSP_MAILBOX0,
					       0x80000000u);
		return;

	default:
		/*
		 * Synchronous RPC: echo function+sequence with success so the
		 * driver's rpcRecvPoll completes.
		 */
		rm->unknown_rpcs++;
		if (gsp_sema_dbg)
			nv_vgpu_info(ctx->vgpu, "vgsp-rm: RPC %s(%u) seq=%u len=%u -> generic SUCCESS reply (unknown #%llu)",
				     gsp_rm_rpc_name(function), function,
				     sequence, hdr->length, rm->unknown_rpcs);
		/*
		 * Bounded payload dump for the first unknown RPCs: the vGPU
		 * guest maps its client VA spaces through some RPC; the
		 * mapping data (va pages / PAs / memdesc handles) must be
		 * visible here to be captured. Never echo it back (pure
		 * queries would eat their own stack garbage).
		 */
		if (rm->unknown_rpcs <= 96 && hdr->length) {
			const u8 *pl = (const u8 *)hdr + sizeof(*hdr);
			u32 n = hdr->length > sizeof(*hdr) ?
				min_t(u32, hdr->length - sizeof(*hdr), 64) & ~3u : 0;
			char dump[256] = "";
			int o = 0;
			u32 i;

			for (i = 0; i < n; i += 4) {
				u32 v = 0;

				memcpy(&v, pl + i, 4);
				o += snprintf(dump + o, sizeof(dump) - o,
					      "%08x ", v);
			}
			nv_vgpu_info(ctx->vgpu,
				     "vgsp-rm:   unknown fn=%u seq=%u len=%u payload: %s",
				     function, sequence, hdr->length, dump);
		}
		if (gsp_rm_send(ctx, function, sequence, 0, NULL, 0))
			nv_vgpu_err(ctx->vgpu, "vgsp-rm: reply send failed fn=%u", function);
		else
			rm->rpcs_replied++;
		gsp_phys_verbatim_note_pte_dirty();
		return;
	}
}

/*
 * ============================================================
 * OpenRM 620+ GMCAPI + NVKV handler (NVDM_TYPE_GMCAPI = 0x26)
 * ============================================================
 */

struct gsp_nvkv_enc {
	u64 *words;
	u32 pos;
	u32 cap;
};

static void nvkv_put_imm32(struct gsp_nvkv_enc *e, u16 idx, u16 key, u32 val)
{
	if (e->pos >= e->cap)
		return;
	e->words[e->pos++] = ((u64)val << 32) | (0ULL << 28) |
			     ((u64)(idx & 0xfffu) << 16) | (u64)key;
}

static void nvkv_put_u64(struct gsp_nvkv_enc *e, u16 idx, u16 key, u64 val)
{
	if (e->pos + 2u > e->cap)
		return;
	e->words[e->pos++] = (1ULL << 32) | (2ULL << 28) |
			     ((u64)(idx & 0xfffu) << 16) | (u64)key;
	e->words[e->pos++] = val;
}

static void nvkv_put_array8(struct gsp_nvkv_enc *e, u16 idx, u16 key,
			    const void *src, u32 len)
{
	u32 n64 = DIV_ROUND_UP(len, 8u);

	if (!len || e->pos + 1u + n64 > e->cap)
		return;
	e->words[e->pos++] = ((u64)len << 32) | (3ULL << 28) |
			     ((u64)(idx & 0xfffu) << 16) | (u64)key;
	memset(&e->words[e->pos], 0, (size_t)n64 * 8u);
	memcpy(&e->words[e->pos], src, len);
	e->pos += n64;
}

static void nvkv_put_array64(struct gsp_nvkv_enc *e, u16 idx, u16 key,
			     const u64 *vals, u32 cnt)
{
	if (!cnt || e->pos + 1u + cnt > e->cap)
		return;
	e->words[e->pos++] = ((u64)cnt << 32) | (5ULL << 28) |
			     ((u64)(idx & 0xfffu) << 16) | (u64)key;
	memcpy(&e->words[e->pos], vals, (size_t)cnt * 8u);
	e->pos += cnt;
}

/* Scan NVKV-encoded GspSystemInfo (GMCAPI_CMD_GSP_INIT request) for OS type. */
static void gsp_rm_gmcapi_scan_sysinfo(struct gsp_emu_context *ctx,
				       const u8 *data, u32 len)
{
	u32 n = len / 8u, i = 0;

	while (i < n) {
		u64 w = 0;
		u16 key;
		u32 op, cnt;

		memcpy(&w, data + i * 8u, 8);
		i++;
		key = (u16)(w & 0xffffu);
		op  = (u32)((w >> 28) & 0xfu);
		cnt = (u32)(w >> 32);

		if (op == 0u) { /* IMM32 */
			if (key == 0x0071u && cnt == 2u && ctx->vgpu &&
			    !ctx->vgpu->is_wddm_guest) {
				ctx->vgpu->is_wddm_guest = true;
				nv_vgpu_info(ctx->vgpu,
					     "vgsp-rm: WDDM guest detected via GMCAPI_CMD_GSP_INIT (HOST_OS_TYPE=WINDOWS)");
			}
		} else if (op == 1u || op == 4u) { /* SEQ32 / ARRAY32 */
			u32 skip = DIV_ROUND_UP(cnt * 4u, 8u);

			if (i + skip > n)
				break;
			i += skip;
		} else if (op == 2u || op == 5u) { /* SEQ64 / ARRAY64 */
			if (i + cnt > n)
				break;
			i += cnt;
		} else if (op == 3u) { /* ARRAY8 */
			u32 skip = DIV_ROUND_UP(cnt, 8u);

			if (i + skip > n)
				break;
			i += skip;
		} else {
			break;
		}
	}
}

/* Encode a 610-layout GspStaticConfigInfo buffer into R620+ NVGMC_SC NVKV. */
static u32 gsp_rm_encode_sci_nvkv(struct gsp_emu_context *ctx,
				  const u8 *sci,
				  const struct gsp_sci_layout *l,
				  u64 *out_words, u32 max_words)
{
	struct gsp_nvkv_enc e = { .words = out_words, .pos = 0, .cap = max_words };
	u64 fb_len = 0, bar1_pde = 0, bar2_pde = 0, non_wpr = 0, frts = 0;
	u64 sriov_b0 = 0, sriov_b1 = 0, sriov_b2 = 0, branding = 0, misc = 0;
	u64 eng_masks[20] = { 0 };
	u32 v32 = 0, num_reg = 0, i;
	bool is_gb10b = ctx->vgpu && ctx->vgpu->is_gb10b;
	const char *name = (const char *)(sci + l->off_gpuNameString);
	const char *sname = (const char *)(sci + l->off_gpuShortNameString);
	size_t nlen = strnlen(name, 63), snlen = strnlen(sname, 63);

	/* Strings & GID */
	if (nlen)
		nvkv_put_array8(&e, 0, 0x2000u, name, (u32)nlen + 1u);
	if (snlen)
		nvkv_put_array8(&e, 0, 0x2001u, sname, (u32)snlen + 1u);
	nvkv_put_array8(&e, 0, 0x2002u, sci + l->off_gidInfo + 12u, 16u);

	/*
	 * SKU info (NV2080_CTRL_BIOS_GET_SKU_INFO_PARAMS, 48 B):
	 *   BoardID@0(4), chipSKU@4(9), chipSKUMod@13(5), skuConfigVersion@20(4),
	 *   project@24(5), projectSKU@29(5), CDP@34(6), projectSKUMod@40(2),
	 * businessCycle@44(4).
	 */
	memcpy(&v32, sci + l->off_SKUInfo + 0, 4);
	nvkv_put_imm32(&e, 0, 0x0001u, v32);
	nvkv_put_array8(&e, 0, 0x2003u, sci + l->off_SKUInfo + 4,  9u);
	nvkv_put_array8(&e, 0, 0x2004u, sci + l->off_SKUInfo + 13, 5u);
	memcpy(&v32, sci + l->off_SKUInfo + 20, 4);
	nvkv_put_imm32(&e, 0, 0x0002u, v32);
	nvkv_put_array8(&e, 0, 0x2005u, sci + l->off_SKUInfo + 24, 5u);
	nvkv_put_array8(&e, 0, 0x2006u, sci + l->off_SKUInfo + 29, 5u);
	nvkv_put_array8(&e, 0, 0x2008u, sci + l->off_SKUInfo + 34, 6u);
	nvkv_put_array8(&e, 0, 0x2007u, sci + l->off_SKUInfo + 40, 2u);
	memcpy(&v32, sci + l->off_SKUInfo + 44, 4);
	nvkv_put_imm32(&e, 0, 0x0003u, v32);

	/* Internal RM handles */
	memcpy(&v32, sci + l->off_hInternalClient, 4);
	nvkv_put_imm32(&e, 0, 0x0FF0u, v32);
	memcpy(&v32, sci + l->off_hInternalDevice, 4);
	nvkv_put_imm32(&e, 0, 0x0FF1u, v32);
	memcpy(&v32, sci + l->off_hInternalSubdevice, 4);
	nvkv_put_imm32(&e, 0, 0x0FF2u, v32);

	/* FB regions (count MUST precede indexed region entries) */
	memcpy(&num_reg, sci + l->off_fbRegionInfoParams, 4);
	if (num_reg > 16u)
		num_reg = 16u;
	nvkv_put_imm32(&e, 0, 0x0010u, num_reg);
	for (i = 0; i < num_reg; i++) {
		const u8 *r = sci + l->off_fbRegionInfoParams + 8u +
			      i * l->fb_region_stride;
		u64 base = 0, limit = 0, rsvd = 0;
		u32 perf = 0, rflags = 0;

		memcpy(&base,  r + 0,  8);
		memcpy(&limit, r + 8,  8);
		memcpy(&rsvd,  r + 16, 8);
		memcpy(&perf,  r + 24, 4);
		/*
		 * R620+ puts page directories at the start of the FB. Address 0
		 * means "not known" in many places here, so keep it free.
		 */
		if (!base && !ctx->vgpu->is_wddm_guest &&
		    !vgsp_is_host_client(ctx->vgpu) && limit > SZ_2M &&
		    vgsp_has_cap(ctx->vgpu, VGSP_CAP_FB_ORIGIN_2M))
			base = SZ_2M;
		if (r[28])
			rflags |= BIT(0); /* supportCompressed */
		if (r[29])
			rflags |= BIT(1); /* supportISO */
		if (r[30])
			rflags |= BIT(2); /* bProtected */
		nvkv_put_u64(&e, (u16)i, 0x1011u, base);
		nvkv_put_u64(&e, (u16)i, 0x1012u, limit);
		nvkv_put_u64(&e, (u16)i, 0x1013u, rsvd);
		nvkv_put_imm32(&e, (u16)i, 0x0011u, perf);
		nvkv_put_imm32(&e, (u16)i, 0x0012u, rflags);
	}

	/* Memory, BAR PDE bases, WPR layout, SR-IOV, VBIOS */
	memcpy(&fb_len, sci + l->off_fb_length, 8);
	nvkv_put_u64(&e, 0, 0x1010u, fb_len);
	memcpy(&bar1_pde, sci + l->off_bar1PdeBase, 8);
	memcpy(&bar2_pde, sci + l->off_bar2PdeBase, 8);
	nvkv_put_u64(&e, 0, 0x1020u, bar1_pde);
	nvkv_put_u64(&e, 0, 0x1021u, bar2_pde);
	memcpy(&non_wpr, sci + l->off_fwWprLayoutOffset, 8);
	memcpy(&frts, sci + l->off_fwWprLayoutOffset + 8, 8);
	nvkv_put_u64(&e, 0, 0x1080u, non_wpr);
	nvkv_put_u64(&e, 0, 0x1081u, frts);

	memcpy(&v32, sci + l->off_sriovMaxGfid, 4);
	nvkv_put_imm32(&e, 0, 0x0200u, v32);
	memcpy(&sriov_b0, sci + l->off_sriovCaps + 16, 8);
	memcpy(&sriov_b1, sci + l->off_sriovCaps + 24, 8);
	memcpy(&sriov_b2, sci + l->off_sriovCaps + 32, 8);
	nvkv_put_u64(&e, 0, 0x1200u, sriov_b0);
	nvkv_put_u64(&e, 0, 0x1201u, sriov_b1);
	nvkv_put_u64(&e, 0, 0x1202u, sriov_b2);

	if (sci[l->off_bVbiosValid]) {
		memcpy(&v32, sci + l->off_vbiosSubVendor, 4);
		nvkv_put_imm32(&e, 0, 0x0050u, v32);
		memcpy(&v32, sci + l->off_vbiosSubDevice, 4);
		nvkv_put_imm32(&e, 0, 0x0051u, v32);
	}

	/* Branding & Misc feature bitmasks */
	if (sci[l->off_bIsMobile])
		branding |= BIT_ULL(6);
	nvkv_put_u64(&e, 0, 0x1000u, branding);

	if (sci[l->off_poisonFuseEnabled])
		misc |= BIT_ULL(9);
	if (is_gb10b) {
		misc |= BIT_ULL(1);  /* bSelfHosted */
		misc |= BIT_ULL(7);  /* bSplitVasBetweenServerClientRm */
		misc |= BIT_ULL(10); /* bSysL2CacheCoherent */
	} else {
		misc |= BIT_ULL(7);  /* bSplitVasBetweenServerClientRm */
	}
	nvkv_put_u64(&e, 0, 0x1001u, misc);

	/* Engine capability masks (indexed by NVGMC_ENGINE_TYPE 0..19) */
	eng_masks[1]  = 0x1ULL;                    /* GR0 */
	eng_masks[2]  = (ctx->vgpu && vgsp_arch_is_blackwell(ctx->vgpu->arch)) ?
			0x3ffULL : 0x1fULL;        /* COPY (CE0..4 / CE0..9) */
	eng_masks[3]  = 0x1ULL;                    /* NVDEC0 */
	eng_masks[4]  = 0x1ULL;                    /* NVENC0 */
	eng_masks[9]  = 0x1ULL;                    /* SW */
	eng_masks[13] = 0x1ULL;                    /* SEC2 */
	eng_masks[14] = 0x1ULL;                    /* HOST */
	/*
	 * R620 reads the decoded engine types a second time as NV2080 types:
	 * NVDEC0 (0x13) and NVENC0 (0x1b) are only seen if COPY10 and COPY18,
	 * which have these numbers in the RM list, are set. Drivers that do not
	 * do this take the entries above; they get the copy engines from the
	 * device info table, so the two extra bits do not add any.
	 */
	if (vgsp_has_cap(ctx->vgpu, VGSP_CAP_HW_VIDEO) &&
	    !ctx->vgpu->is_wddm_guest)
		eng_masks[2] |= BIT_ULL(10) | BIT_ULL(18);
	nvkv_put_array64(&e, 0, 0x1100u, eng_masks, ARRAY_SIZE(eng_masks));

	/* VGX RPC IP version: major=0x30 (48), minor=0x0C (12) -> 0x300C0000 */
	nvkv_put_imm32(&e, 0, 0x0210u, 0x300C0000u);

	return e.pos * 8u;
}

static void gsp_rm_handle_gmcapi(struct gsp_emu_context *ctx,
				 const u8 *gmc_buf, u32 gmc_len)
{
	struct gsp_rm_emu *rm = ctx->rm_emu;
	u32 raw_cmd = 0, cmd_id, payload_sz = 0, max_rsp = 0;
	u64 seq = 0;

	if (gmc_len < GSPRM_GMCAPI_HDR_SIZE)
		return;
	memcpy(&raw_cmd,    gmc_buf + 0,  4);
	memcpy(&payload_sz, gmc_buf + 4,  4);
	memcpy(&seq,        gmc_buf + 8,  8);
	memcpy(&max_rsp,    gmc_buf + 16, 4);
	cmd_id = raw_cmd & 0x00ffffffu;
	rm->rpcs_seen++;

	if (cmd_id == GSPRM_GMCAPI_CMD_GSP_INIT) {
		const struct gsp_sci_layout *lay610 = gsp_sci_layout_for_size(1600u);
		u8 *sci;
		u64 *kv;
		u32 kv_bytes = 0;
		bool got_live = false;

		if (payload_sz && GSPRM_GMCAPI_HDR_SIZE + payload_sz <= gmc_len)
			gsp_rm_gmcapi_scan_sysinfo(ctx,
						   gmc_buf + GSPRM_GMCAPI_HDR_SIZE,
						   payload_sz);

		sci = kzalloc(lay610->total_size, GFP_KERNEL);
		kv = kvzalloc(8192u, GFP_KERNEL);
		if (!sci || !kv) {
			kfree(sci);
			kvfree(kv);
			return;
		}
		if (ctx->vgpu &&
		    (ctx->vgpu->is_gb10b ||
		     vgsp_arch_is_ga10x_or_ada(ctx->vgpu->arch) ||
		     ctx->vgpu->arch == VGSP_ARCH_GB202)) {
			struct gsp_phys_backend_static_config *snap =
				kzalloc(sizeof(*snap), GFP_KERNEL);
			int sret = snap ? gsp_phys_backend_static_wait(snap, 5000) : -ENOMEM;

			if (!sret && snap && snap->raw_sci_len >= 1592u &&
			    gsp_rm_translate_static_info(snap->raw_sci,
							 snap->raw_sci_len,
							 sci, lay610)) {
				if (!ctx->vgpu->is_gb10b)
					gsp_rm_patch_slice_static_info_layout(
						ctx->vgpu, sci, lay610,
						nv_vgpu_fb_emul_size(ctx->vgpu));
				got_live = true;
			}
			kfree(snap);
		}
		if (!got_live) {
			u64 fb_sz = nv_vgpu_fb_emul_size(ctx->vgpu);

			gsp_rm_build_static_info_layout(sci, lay610, fb_sz);
			gsp_rm_apply_static_overlay_layout(ctx, sci, lay610);
			gsp_rm_stamp_gid_uuid(ctx->vgpu, sci, lay610);
		}
		kv_bytes = gsp_rm_encode_sci_nvkv(ctx, sci, lay610, kv, 8192u / 8u);
		nv_vgpu_info(ctx->vgpu,
			     "vgsp-rm: GMCAPI_CMD_GSP_INIT seq=%llu in=%u -> NVKV %u bytes (live=%d wddm=%d)",
			     seq, payload_sz, kv_bytes, got_live,
			     ctx->vgpu ? ctx->vgpu->is_wddm_guest : 0);
		if (!gsp_rm_send_gmcapi(ctx, cmd_id, seq, 0, kv, kv_bytes))
			rm->rpcs_replied++;
		kfree(sci);
		kvfree(kv);
		return;
	}

	if (cmd_id == GSPRM_GMCAPI_CMD_GSP_SUSPEND) {
		nv_vgpu_info(ctx->vgpu,
			     "vgsp-rm: GMCAPI_CMD_GSP_SUSPEND seq=%llu (fire-and-forget)",
			     seq);
		if (ctx->vgpu && vgsp_arch_is_blackwell(ctx->vgpu->arch))
			gsp_emu_clear_boot_state(ctx, "Blackwell GMCAPI_CMD_GSP_SUSPEND");
		else
			gsp_emu_shadow_write32(ctx, GSP_EMU_REG_GSP_MAILBOX0,
					       0x80000000u);
		return;
	}

	nv_vgpu_info(ctx->vgpu,
		     "vgsp-rm: GMCAPI cmd=0x%08x seq=%llu in=%u max_rsp=%u -> generic OK",
		     cmd_id, seq, payload_sz, max_rsp);
	if (!gsp_rm_send_gmcapi(ctx, cmd_id, seq, 0, NULL, 0))
		rm->rpcs_replied++;
}

/*
 * Poll the command queue TX writePtr; consume and handle new records.
 * A record spans elemCount consecutive queue elements.
 *
 * msgq pointers are SLOT INDICES that wrap at msgCount (msgq.c:
 * "writePtr += n; if (>= msgCount) -= msgCount"). Empty when
 * writePtr == readPtr. A 62->0 transition is a legitimate wrap, NOT
 * queue death.
 */
static void gsp_rm_unpin_cmd_hdr_locked(struct gsp_rm_emu *rm)
{
	if (!rm || !rm->cmd_hdr_page)
		return;
	if (rm->vgpu)
		vfio_unpin_pages(&rm->vgpu->vfio_dev,
				 (dma_addr_t)rm->cmd_hdr_gpa, 1);
	rm->cmd_hdr_page = NULL;
	rm->cmd_hdr_gpa = 0;
}

static int gsp_rm_read_cmd_hdr(struct gsp_emu_context *ctx,
			       struct gsprm_msgq_tx_header *tx)
{
	struct gsp_rm_emu *rm = ctx->rm_emu;
	struct nv_vgpu_device *vgpu = ctx->vgpu;

	if (vgpu && !vgsp_is_host_client(vgpu) && vgpu->is_gb10b && rm->ptes &&
	    atomic_read(&vgpu->vfio_dev_open_count) > 0) {
		u32 pte_idx = (u32)(rm->cmd_off >> 12);
		u32 pg_off = (u32)(rm->cmd_off & 0xfffu);

		if (pte_idx < rm->mq.pageTableEntryCount &&
		    pg_off + sizeof(*tx) <= PAGE_SIZE) {
			u64 gpa = rm->ptes[pte_idx] & ~0xfffULL;
			void *k;

			mutex_lock(&rm->stat_lock);
			if (rm->cmd_hdr_page && rm->cmd_hdr_gpa != gpa)
				gsp_rm_unpin_cmd_hdr_locked(rm);
			if (!rm->cmd_hdr_page && gpa) {
				struct page *pg = NULL;
				int n = vfio_pin_pages(&vgpu->vfio_dev,
						       (dma_addr_t)gpa, 1,
						       IOMMU_READ, &pg);
				if (n == 1 && pg) {
					rm->cmd_hdr_page = pg;
					rm->cmd_hdr_gpa = gpa;
				}
			}
			if (rm->cmd_hdr_page) {
				k = kmap_local_page(rm->cmd_hdr_page);
				memcpy(tx, (const u8 *)k + pg_off, sizeof(*tx));
				kunmap_local(k);
				mutex_unlock(&rm->stat_lock);
				return 0;
			}
			mutex_unlock(&rm->stat_lock);
		}
	}
	return gsp_rm_read_buf(ctx, rm->cmd_off, tx, sizeof(*tx));
}

void gsp_rm_emu_dma_unmap(struct nv_vgpu_device *vgpu, u64 iova, u64 length)
{
	struct gsp_emu_context *ctx;
	struct gsp_rm_emu *rm;
	u64 end;

	if (!vgpu || !vgpu->is_gb10b || !length)
		return;
	ctx = vgpu->gsp_comm_ctx;
	if (!ctx || !ctx->rm_emu)
		return;
	rm = ctx->rm_emu;
	if (!READ_ONCE(rm->cmd_hdr_page))
		return;
	end = (iova + length < iova) ? ~0ULL : (iova + length);
	mutex_lock(&rm->stat_lock);
	if (rm->cmd_hdr_page && rm->cmd_hdr_gpa >= iova && rm->cmd_hdr_gpa < end)
		gsp_rm_unpin_cmd_hdr_locked(rm);
	mutex_unlock(&rm->stat_lock);
}

static bool gsp_rm_poll_commands(struct gsp_emu_context *ctx)
{
	struct gsp_rm_emu *rm = ctx->rm_emu;
	struct gsprm_msgq_tx_header tx;
	u32 write_ptr;
	bool handled = false;
	int ret;

	if (rm->elem_is_mctp_v2) {
		write_ptr = gsp_emu_shadow_read32(ctx, 0x110c00u);
		if (rm->cmd_read == write_ptr)
			return false;
		if ((u32)(write_ptr - rm->cmd_read) > rm->cmd_msgcount) {
			nv_vgpu_warn(ctx->vgpu, "vgsp-rm: insane v2 cmd QUEUE_HEAD %u vs read %u (mc=%u), GSP boot declared dead",
				     write_ptr, rm->cmd_read, rm->cmd_msgcount);
			gsp_emu_clear_boot_state(ctx, "stale GSP-RM v2 queue header");
			gsp_rm_emu_reset(ctx);
			return false;
		}
	} else {
		ret = gsp_rm_read_cmd_hdr(ctx, &tx);
		if (ret) {
			/* VM may be gone or device closed; stay quiet, retry later */
			return false;
		}

		/*
		 * A healthy driver ALWAYS has writePtr < msgCount. Anything else
		 * means the queue header is garbage (buffer freed on unload/crash
		 * without an observable GSP shutdown) - declare the emulated GSP
		 * dead so the next probe's WPR2-up check passes and it re-boots.
		 */
		if (tx.writePtr >= rm->cmd_msgcount) {
			nv_vgpu_warn(ctx->vgpu, "vgsp-rm: insane cmd writePtr %u (msgCount=%u), GSP boot declared dead",
				     tx.writePtr, rm->cmd_msgcount);
			gsp_emu_clear_boot_state(ctx, "stale GSP-RM queue header");
			gsp_rm_emu_reset(ctx);
			return false;
		}
		write_ptr = tx.writePtr;
		if (rm->cmd_read == write_ptr)
			return false;
	}

	/* Consume records until we catch up with write_ptr */
	while (rm->cmd_read != write_ptr) {
		u8 *elem, *full_elem = NULL;
		u64 elem_off = rm->cmd_off + rm->entry_off +
			       (u64)(rm->cmd_read % rm->cmd_msgcount) * GSPRM_QUEUE_ELEMENT_SIZE;
		u32 ehdr = gsp_rm_elem_hdr_size(rm);
		u32 signature, elem_count = 0;
		const struct gsprm_rpc_header *hdr;

		elem = kmalloc(GSPRM_QUEUE_ELEMENT_SIZE, GFP_KERNEL);
		if (!elem)
			return handled;
		ret = gsp_rm_read_buf(ctx, elem_off, elem, GSPRM_QUEUE_ELEMENT_SIZE);
		if (ret) {
			kfree(elem);
			return handled;
		}

		if (rm->elem_is_mctp_v2) {
			u32 mctp_magic = 0, mctp_psz = 0, nvdm_hdr = 0, nvdm_psz = 0;
			u8 nvdm_type;

			memcpy(&mctp_magic, elem + 0x00, 4);
			memcpy(&mctp_psz,   elem + 0x04, 4);
			memcpy(&nvdm_hdr,   elem + 0x0c, 4);
			memcpy(&nvdm_psz,   elem + 0x10, 4);
			nvdm_type = (u8)((nvdm_hdr >> 24) & 0xffu);
			elem_count = (mctp_magic == GSPRM_MCTP_MAGIC &&
				      mctp_psz >= ehdr &&
				      mctp_psz <= 16u * GSPRM_QUEUE_ELEMENT_SIZE) ?
				     DIV_ROUND_UP(mctp_psz, GSPRM_QUEUE_ELEMENT_SIZE) : 0u;
			if (elem_count == 0 || elem_count > rm->cmd_msgcount) {
				if (gsp_sema_dbg)
					pr_info_ratelimited("vgsp-rm: garbage MCTP v2 elem idx=%u magic=0x%x psz=%u\n",
							    rm->cmd_read, mctp_magic, mctp_psz);
				kfree(elem);
				return handled;
			}
			if (elem_count > 1u && elem_count <= 16u) {
				u32 ei;

				full_elem = kvzalloc(elem_count * GSPRM_QUEUE_ELEMENT_SIZE,
						     GFP_KERNEL);
				if (full_elem) {
					memcpy(full_elem, elem, GSPRM_QUEUE_ELEMENT_SIZE);
					for (ei = 1u; ei < elem_count; ei++) {
						u32 s = (rm->cmd_read + ei) % rm->cmd_msgcount;
						u64 soff = rm->cmd_off + rm->entry_off +
							   (u64)s * GSPRM_QUEUE_ELEMENT_SIZE;
						if (gsp_rm_read_buf(ctx, soff,
								    full_elem + ei * GSPRM_QUEUE_ELEMENT_SIZE,
								    GSPRM_QUEUE_ELEMENT_SIZE)) {
							kvfree(full_elem);
							full_elem = NULL;
							break;
						}
					}
				}
			}
			if (elem_count == 1u || full_elem) {
				const u8 *src = full_elem ? full_elem : elem;
				size_t src_bytes = (size_t)elem_count * GSPRM_QUEUE_ELEMENT_SIZE;

				if (nvdm_type == GSPRM_NVDM_TYPE_GMCAPI) {
					u32 max_p = (u32)(src_bytes - ehdr);

					gsp_rm_handle_gmcapi(ctx, src + ehdr,
							     min(nvdm_psz, max_p));
				} else {
					gsp_rm_handle_element(ctx, src, src_bytes);
				}
			}
			kvfree(full_elem);
			kfree(elem);
			handled = true;
			rm->cmd_read += elem_count;
			continue;
		}

		hdr = (const struct gsprm_rpc_header *)(elem + ehdr);
		signature = hdr->signature;
		/*
		 * Fallback auto-detect if a 610+ MCTP/NVDM guest arrives without
		 * prior queueElementHdrSize discovery.
		 */
		if (!rm->elem_is_mctp && signature != GSPRM_RPC_SIGNATURE) {
			const struct gsprm_rpc_header *mhdr =
				(const struct gsprm_rpc_header *)(elem + GSPRM_ELEM_HDR_SIZE_MCTP);
			if (mhdr->signature == GSPRM_RPC_SIGNATURE &&
			    mhdr->header_version == GSPRM_RPC_HEADER_VERSION) {
				rm->elem_hdr_size = GSPRM_ELEM_HDR_SIZE_MCTP;
				rm->elem_is_mctp = true;
				rm->guest_ctrl_hdr_size = 40u;
				rm->cont_seq_inc = true;
				ehdr = GSPRM_ELEM_HDR_SIZE_MCTP;
				hdr = mhdr;
				signature = hdr->signature;
				nv_vgpu_info(ctx->vgpu,
					     "vgsp-rm: fallback-detected OpenRM 610+ MCTP/NVDM framing");
			}
		}

		if (rm->elem_is_mctp) {
			/* 610+ removed elemCount; derive element span from hdr->length */
			u32 msg_len = 0;

			elem_count = (hdr->length >= sizeof(*hdr) &&
				      !check_add_overflow(ehdr, hdr->length, &msg_len) &&
				      msg_len <= 16u * GSPRM_QUEUE_ELEMENT_SIZE) ?
				     DIV_ROUND_UP(msg_len, GSPRM_QUEUE_ELEMENT_SIZE) : 0u;
		} else {
			memcpy(&elem_count, elem + 0x28, 4);
		}

		if (signature != GSPRM_RPC_SIGNATURE || elem_count == 0 ||
		    elem_count > 16u || elem_count > rm->cmd_msgcount) {
			if (gsp_sema_dbg)
				pr_info_ratelimited("vgsp-rm: garbage element idx=%u sig=0x%x elemCount=%u fn=%u, stopping poll (teardown?)\n",
						    rm->cmd_read, signature, elem_count,
						    hdr->function);
			kfree(elem);
			return handled;
		}

		if (elem_count > 1u) {
			u32 ei;

			full_elem = kvzalloc(elem_count * GSPRM_QUEUE_ELEMENT_SIZE,
					     GFP_KERNEL);
			if (full_elem) {
				memcpy(full_elem, elem, GSPRM_QUEUE_ELEMENT_SIZE);
				for (ei = 1u; ei < elem_count; ei++) {
					u32 s = (rm->cmd_read + ei) % rm->cmd_msgcount;
					u64 soff = rm->cmd_off + rm->entry_off +
						   (u64)s * GSPRM_QUEUE_ELEMENT_SIZE;
					if (gsp_rm_read_buf(ctx, soff,
							    full_elem + ei * GSPRM_QUEUE_ELEMENT_SIZE,
							    GSPRM_QUEUE_ELEMENT_SIZE)) {
						kvfree(full_elem);
						full_elem = NULL;
						break;
					}
				}
			}
		}

		if (elem_count == 1u || full_elem)
			gsp_rm_handle_element(ctx, full_elem ? full_elem : elem,
					      (size_t)elem_count * GSPRM_QUEUE_ELEMENT_SIZE);
		kvfree(full_elem);
		kfree(elem);
		handled = true;

		/*
		 * consume the whole record (all its elements), wrapping
		 * at msgCount like the driver's own writePtr
		 */
		rm->cmd_read = (rm->cmd_read + elem_count) % rm->cmd_msgcount;
	}

	/*
	 * Publish our command-queue read position:
	 *   - MSGQ v2.0 (R620+): monotonic counter in NV_PGSP_QUEUE_TAIL(0) (0x110c04)
	 * - MSGQ v0 (570..610): wrapped slot in status queue RX header (+0x20)
	 */
	if (rm->elem_is_mctp_v2)
		gsp_emu_shadow_write32(ctx, 0x110c04u, rm->cmd_read);
	else
		gsp_rm_write_buf(ctx, rm->stat_off + 0x20,
				 &rm->cmd_read, sizeof(rm->cmd_read));
	return handled;
}

/*
 * ============================================================
 * Public interface
 * ============================================================
 */

int gsp_rm_emu_init(struct nv_vgpu_device *vgpu, struct gsp_emu_context *ctx)
{
	struct gsp_rm_emu *rm;

	rm = kvzalloc(sizeof(*rm), GFP_KERNEL);
	if (!rm)
		return -ENOMEM;

	rm->vgpu = vgpu;
	mutex_init(&rm->stat_lock);
	ctx->rm_emu = rm;
	return 0;
}

void gsp_rm_emu_fini(struct gsp_emu_context *ctx)
{
	struct gsp_rm_emu *rm = ctx->rm_emu;

	if (ctx->vgpu)
		gsp_rm_vas_tab_cleanup_vgpu(ctx->vgpu);
	if (!rm)
		return;
	mutex_lock(&rm->stat_lock);
	gsp_rm_unpin_cmd_hdr_locked(rm);
	mutex_unlock(&rm->stat_lock);
	kfree(rm->ptes);
	kvfree(rm);
	ctx->rm_emu = NULL;
}

/*
 * The guest shut its GSP down: no guest memory named by the old boot may be
 * read or written any more. A stale queue is not just noise: once the guest
 * reuses the header page, old records with a valid signature look new again,
 * get executed and their replies land in somebody else's pages.
 * gsp_rm_emu_reset() releases the rest of the state.
 */
void gsp_rm_emu_stop(struct gsp_emu_context *ctx)
{
	struct gsp_rm_emu *rm = ctx ? ctx->rm_emu : NULL;

	if (!rm)
		return;
	mutex_lock(&rm->stat_lock);
	rm->active = false;
	rm->stopped = true;
	mutex_unlock(&rm->stat_lock);
	if (ctx->vgpu) {
		gsp_sema_service_vgpu_cleanup(ctx->vgpu);
		gsp_phys_verbatim_vgpu_stop(ctx->vgpu);
	}
}

/*
 * Reset the GSP-RM emulation state on GSP ENGINE reset (guest driver reboots
 * the GSP on every probe/unload). The queue buffer GPAs from the previous
 * boot are stale (freed by the guest) - drop all parsed state so the next
 * Booter completion re-parses the chain.
 */
void gsp_rm_emu_reset(struct gsp_emu_context *ctx)
{
	struct gsp_rm_emu *rm;
	u32 i, stale;

	if (!ctx)
		return;
	if (ctx->vgpu) {
		gsp_rm_vas_tab_cleanup_vgpu(ctx->vgpu);
		gsp_phys_verbatim_vgpu_cleanup(ctx->vgpu);
		nv_vgpu_bar1_reset(ctx->vgpu);
	}

	rm = ctx->rm_emu;
	if (!rm)
		return;

	/*
	 * m176: a reset means the emulated GSP is gone and every RM client
	 * with it (probe/unload, engine reset). Event records left valid from
	 * the previous session would be posted to with stale
	 * (hClient, hEvent) pairs - the guest RM asserts in CliGetEventInfo
	 * and drops the record - and a recycled hEvent can absorb a wake-up
	 * meant for the new client. Drop them regardless of parse state.
	 */
	stale = 0;
	for (i = 0; i < GSPRM_MAX_EVENTS; i++) {
		if (rm->events[i].valid) {
			rm->events[i].valid = false;
			stale++;
		}
	}
	memset(rm->chan_objs, 0, sizeof(rm->chan_objs));
	rm->chan_objs_next = 0;
	memset(rm->dev_vas, 0, sizeof(rm->dev_vas));
	memset(rm->kern_vas, 0, sizeof(rm->kern_vas));
	rm->kern_vas_seq = 0;
	if (stale)
		nv_vgpu_info(ctx->vgpu,
			     "vgsp-rm: reset dropped %u stale event record(s)",
			     stale);

	/*
	 * m177: RM reload means a new guest boot: the guest's direct-map base
	 * and every content-scanned translation may have changed. Raise the
	 * boot-scoped wipe (executed on the sema svc thread; client session
	 * flushes intentionally keep that state - see svc_session_flush).
	 */
	if (!vgsp_is_host_client(ctx->vgpu))
		gsp_sema_service_guest_reset();

	if (!rm->parsed)
		return;

	if (ctx->vgpu) {
		/* gsp_rm_emu_stop() has done this already. */
		if (!rm->stopped)
			gsp_sema_service_vgpu_cleanup(ctx->vgpu);
		vgsp_host_on_reset(ctx->vgpu);
	}

	nv_vgpu_info(ctx->vgpu, "vgsp-rm: reset (rpcs=%llu replied=%llu unknown=%llu)",
		     rm->rpcs_seen, rm->rpcs_replied, rm->unknown_rpcs);

	/*
	 * Serialize with the status-queue producers (the sema service posts
	 * events from its own thread; an unsynchronized reset here raced a
	 * post and desynced the write pointer/sequence - see the PART 27
	 * "Bad sequence number" incident class).
	 */
	mutex_lock(&rm->stat_lock);
	gsp_rm_unpin_cmd_hdr_locked(rm);
	kfree(rm->ptes);
	rm->ptes = NULL;
	rm->parsed = false;
	rm->active = false;
	rm->bar2_test_armed = false;
	rm->bar2_test_hint_valid = false;
	rm->init_done_sent = false;
	rm->grid_displayless_params_sent = false;
	rm->vdisp_binapi_client = 0;
	rm->elem_hdr_size = 0;
	rm->elem_is_mctp = false;
	rm->elem_is_mctp_v2 = false;
	rm->guest_ctrl_hdr_size = 0;
	rm->guest_sci_size = 0;
	rm->cont_seq_inc = false;
	rm->libos_args_gpa = 0;
	rm->gsp_args_gpa = 0;
	rm->cmd_read = 0;
	rm->stat_write = 0;
	rm->stat_seq = 0;
	mutex_unlock(&rm->stat_lock);
	/*
	 * Fresh parse-retry budget for the next boot: a stale timestamp from
	 * the previous probe would delay the first retry on the new boot,
	 * and every retry tick counts against the guest's 4 s
	 * GspStatusQueueInit wait.
	 */
	rm->last_parse_retry = 0;
	memset(&rm->mq, 0, sizeof(rm->mq));
	rm->cmd_gpa = 0;
	rm->stat_gpa = 0;
	rm->cmd_size = 0;
	rm->stat_size = 0;
	rm->cmd_msgcount = 0;
	rm->stat_msgcount = 0;
}

/*
 * Called when the guest's Booter Load completes. The GSP MAILBOX0/1 now hold
 * the libos init args GPA; parse the queue chain, link the status queue and
 * emit GSP_INIT_DONE so the driver's kgspWaitForRmInitDone completes.
 */
static void gsp_rm_emu_start_with_gpa(struct gsp_emu_context *ctx,
				      u64 libos_args_gpa)
{
	struct gsp_rm_emu *rm = ctx->rm_emu;
	u32 b_is_d3hot = 0;
	int ret;

	if (!rm || rm->parsed)
		return;

	rm->libos_args_gpa = libos_args_gpa;
	if (!rm->libos_args_gpa) {
		pr_warn_ratelimited("vgsp-rm: libos args GPA is 0, will retry\n");
		return;
	}

	ret = gsp_rm_parse_queue_chain(ctx);
	if (ret) {
		nv_vgpu_err(ctx->vgpu, "vgsp-rm: queue chain parse failed: %d", ret);
		return;
	}

	rm->stopped = false;
	ret = gsp_rm_link_status_queue(ctx);
	if (ret)
		return;

	rm->parsed = true;
	rm->active = true;
	rm->gb10b_carveout_queries = 0;

	if (rm->elem_is_mctp_v2) {
		/*
		 * OpenRM 620+ drives init via GMCAPI_CMD_GSP_INIT once the status
		 * queue is linked; do not emit a legacy GSP_INIT_DONE event.
		 */
		rm->init_done_sent = true;
		nv_vgpu_info(ctx->vgpu, "vgsp-rm: status queue linked (R620+ GMCAPI/MCTP v2 loop active)");
		return;
	}

	/* Emit GSP_INIT_DONE (function 0x1001, sequence 0, init_done_v17_00) */
	ret = gsp_rm_send(ctx, GSPRM_RPC_EVENT_GSP_INIT_DONE, 0, 0,
			  &b_is_d3hot, sizeof(b_is_d3hot));
	if (ret) {
		nv_vgpu_err(ctx->vgpu, "vgsp-rm: GSP_INIT_DONE send failed: %d (will retry)",
			    ret);
		rm->parsed = false;
		rm->active = false;
		return;
	}
	rm->init_done_sent = true;

	nv_vgpu_info(ctx->vgpu, "vgsp-rm: GSP_INIT_DONE emitted, RPC loop active");
}

void gsp_rm_emu_on_gb10b_cot_done(struct gsp_emu_context *ctx,
				  u64 libos_args_gpa)
{
	nv_vgpu_info(ctx->vgpu, "vgsp-gb10b-rm: libos args at iova=0x%llx (via SEC2 COT)",
		     libos_args_gpa);
	gsp_rm_emu_start_with_gpa(ctx, libos_args_gpa);
}

void gsp_rm_emu_on_booter_done(struct gsp_emu_context *ctx)
{
	u32 mb_lo, mb_hi;
	u64 gpa;

	if (!ctx->rm_emu || ctx->rm_emu->parsed)
		return;

	if (ctx->vgpu && vgsp_arch_is_blackwell(ctx->vgpu->arch)) {
		if (ctx->rm_emu->libos_args_gpa)
			gsp_rm_emu_start_with_gpa(ctx, ctx->rm_emu->libos_args_gpa);
		return;
	}

	mb_lo = gsp_emu_shadow_read32(ctx, GSP_EMU_REG_GSP_MAILBOX0);
	mb_hi = gsp_emu_shadow_read32(ctx, GSP_EMU_REG_GSP_MAILBOX0 + 4);
	gpa = ((u64)mb_hi << 32) | mb_lo;

	nv_vgpu_info(ctx->vgpu, "vgsp-rm: libos args at gpa=0x%llx (mailbox 0x%x:0x%x)",
		     gpa, mb_hi, mb_lo);
	gsp_rm_emu_start_with_gpa(ctx, gpa);
}

bool gsp_rm_emu_poll(struct gsp_emu_context *ctx)
{
	struct gsp_rm_emu *rm = ctx->rm_emu;

	if (!rm)
		return false;

	/*
	 * Retry chain parsing if the first attempt at BOOTER_DONE failed
	 * (e.g. mailbox not yet visible). Boot stage 2 == BOOTER_DONE.
	 * Cadence matters: the guest's GspStatusQueueInit gives the link only
	 * 4 s, so retries are throttled just enough to keep a persistent
	 * failure from spamming dmesg (the failure log is ratelimited), not
	 * at 250 ms which burns a fifth of the guest's budget per attempt.
	 */
	if (!rm->parsed) {
		if (ctx->boot_stage == 2 &&
		    time_after(jiffies, rm->last_parse_retry + HZ / 20)) {
			rm->last_parse_retry = jiffies;
			gsp_rm_emu_on_booter_done(ctx);
		}
		return false;
	}

	if (!rm->active)
		return false;

	return gsp_rm_poll_commands(ctx);
}
