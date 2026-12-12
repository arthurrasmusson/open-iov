/*
 * GSP-RM Emulation (physical-path) for Host-Side vGPU
 *
 * Emulates the GSP-RM msgq RPC channel in guest system memory.
 * See gsp_rm_emulation.h for the design overview.
 */

#include <linux/module.h>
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
#include "gsp_rm_tu104.h"
#include "gsp_sema_service.h"
#include "gsp_phys_booter.h"
#include "gsp_phys_gpu.h"
#include "gsp_phys_verbatim.h"
#include "gsp_display_engine.h"

/* ============================================================
 * Guest-memory access ("virtual DMA" on behalf of the device)
 * ============================================================ */

static int gsp_rm_read(struct gsp_emu_context *ctx, u64 gpa, void *buf,
		       size_t len)
{
	struct nv_vgpu_device *vgpu = ctx->vgpu;

	if (atomic_read(&vgpu->vfio_dev_open_count) <= 0)
		return -ENODEV;

	return vfio_dma_rw(&vgpu->vfio_dev, gpa, buf, len, false);
}

static int gsp_rm_read_dev(struct nv_vgpu_device *vgpu, u64 gpa, void *buf,
			   size_t len)
{
	if (atomic_read(&vgpu->vfio_dev_open_count) <= 0)
		return -ENODEV;

	return vfio_dma_rw(&vgpu->vfio_dev, gpa, buf, len, false);
}

static int gsp_rm_write(struct gsp_emu_context *ctx, u64 gpa, void *buf,
			size_t len)
{
	struct nv_vgpu_device *vgpu = ctx->vgpu;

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
}static u64 gsp_rm_off_to_gpa(struct gsp_rm_emu *rm, u64 off)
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

/* ============================================================
 * Status queue element construction
 * ============================================================ */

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
 * 570.144 GSP_MSG_QUEUE_ELEMENT wire layout (guest driver is 570.144 stock):
 *   0x00  authTagBuffer[16]  (zero - no CC)
 *   0x10  aadBuffer[16]      (zero - no CC)
 *   0x20  checkSum           (XOR-fold over msgLen, makes total 0)
 *   0x24  seqNum             (per-record sequence)
 *   0x28  elemCount          (elements this record spans)
 *   0x30  rpc_message_header_v (32 bytes) + payload
 * GSP_MSG_QUEUE_ELEMENT_HDR_SIZE = offsetof(rpc) = 0x30.
 */
#define GSPRM_ELEM_HDR_SIZE	0x30

/* rpc_gsp_rm_alloc_v03_00 fixed header: hClient, hParent, hObject, hClass,
 * status, paramsSize, flags, reserved[4]. */
#define GSPRM_ALLOC_HDR_SIZE	32

/*
 * Max RPC data that fits in one queue element:
 * 4096 (element) - 0x30 (element hdr) - 32 (rpc hdr) = 4016 bytes.
 */
#define GSPRM_MAX_SINGLE_ELEM_DATA	(GSPRM_QUEUE_ELEMENT_SIZE - \
					 GSPRM_ELEM_HDR_SIZE - \
					 sizeof(struct gsprm_rpc_header))

/*
 * Build a multi-element record into a contiguous buffer.
 *
 * The record spans elem_count consecutive queue elements:
 *   [0]: element header (0x30) + rpc header (32) + data[0..4015]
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
	struct gsprm_rpc_header *hdr =
		(struct gsprm_rpc_header *)(buf + GSPRM_ELEM_HDR_SIZE);
	u32 rpc_len = sizeof(*hdr) + data_len;
	u32 msg_len = GSPRM_ELEM_HDR_SIZE + rpc_len;
	u32 aligned_len;
	u32 elem_count;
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

	/* First element: header + rpc header + start of data */
	memcpy(buf + 0x24, &rm->stat_seq, 4);		/* seqNum */
	memcpy(buf + 0x28, &elem_count, 4);		/* elemCount */

	hdr->header_version = GSPRM_RPC_HEADER_VERSION;
	hdr->signature = GSPRM_RPC_SIGNATURE;
	hdr->length = rpc_len;
	hdr->function = function;
	hdr->rpc_result = result;
	hdr->rpc_result_private = result;
	hdr->sequence = sequence;
	hdr->spare = 0;

	/* Copy data across element boundaries */
	first_data = min(data_len, (u32)GSPRM_MAX_SINGLE_ELEM_DATA);
	if (data && first_data)
		memcpy((u8 *)(hdr + 1), data, first_data);

	remaining = data_len - first_data;
	if (remaining > 0 && data) {
		const u8 *src = (const u8 *)data + first_data;
		u8 *dst = buf + GSPRM_QUEUE_ELEMENT_SIZE;

		for (i = 1; i < elem_count && remaining > 0; i++) {
			u32 chunk = min(remaining,
					(u32)GSPRM_QUEUE_ELEMENT_SIZE);

			memcpy(dst, src, chunk);
			src += chunk;
			dst += GSPRM_QUEUE_ELEMENT_SIZE;
			remaining -= chunk;
		}
	}

	/* checksum covers msg_len zero-padded to 8 (buffer already zeroed) */
	aligned_len = (msg_len + 7) & ~7U;
	*(u32 *)(buf + 0x20) = gsp_rm_checksum32(buf, aligned_len);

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
/* Strictly shorter than the service's 0.5 s hint cadence: an equal window
 * races the boundary and every later hint skips forever (observed r181:
 * 'completion hint rc=-2' forever after one success and the stream client
 * still stalled - the late-waiter wake-up never fired again). */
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
		   ((data_len + GSPRM_MAX_SINGLE_ELEM_DATA +
		     GSPRM_QUEUE_ELEMENT_SIZE - 1) /
		    GSPRM_QUEUE_ELEMENT_SIZE + 1);
	if (buf_size < GSPRM_QUEUE_ELEMENT_SIZE)
		buf_size = GSPRM_QUEUE_ELEMENT_SIZE;

	buf = kzalloc(buf_size, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	/* The status queue is shared: RPC replies run on the GSP emulation
	 * thread, channel-completion events are posted from the progress
	 * service's thread. */
	mutex_lock(&rm->stat_lock);

	/*
	 * Bound the number of event records written between replies. Events are
	 * only wake-ups (the client re-reads channel state), so dropping some is
	 * harmless, but an unbounded event burst can wrap the status ring while
	 * a client is blocked waiting for its reply - the read then returns a
	 * newer record and the client aborts with "Bad sequence number".
	 */
	if (function == GSPRM_RPC_EVENT_POST_EVENT) {
		u32 cap = critical ? GSPRM_EVENT_BURST_CRIT_MAX
				   : GSPRM_EVENT_BURST_MAX;

		/* m171: expire the budget by wall time so a long-ago
		 * flood can never starve a fresh completion post.  Only an
		 * admitted record moves the window: a refused attempt that
		 * retried (the display completion retry runs every 250 ms)
		 * must not keep the window perpetually fresh, or the budget
		 * would never expire and the retry would livelock. */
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
			kfree(buf);
			return -EAGAIN;
		}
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
		kfree(buf);
		mutex_unlock(&rm->stat_lock);
		return -EOVERFLOW;
	}

	/* Check we don't overflow the status queue */
	if (elem_count > rm->stat_msgcount) {
		nv_vgpu_err(ctx->vgpu, "vgsp-rm: record too large: %u elements > queue %u",
			    elem_count, rm->stat_msgcount);
		kfree(buf);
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
			msleep(1);
			mutex_lock(&rm->stat_lock);
		}
		if (have_peer) {
			u32 used = (rm->stat_write + rm->stat_msgcount -
				    peer_read) % rm->stat_msgcount;
			u32 space = rm->stat_msgcount - used - 1u;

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
				kfree(buf);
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

	/* Write all elements to consecutive queue slots. Page-aware: the
	 * queue buffer is non-contiguous, so translate per page. */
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
			kfree(buf);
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
				kfree(buf);
				mutex_unlock(&rm->stat_lock);
				return ret;
			}
		}
	}

	kfree(buf);

	/* Advance the write pointer with the same wrap semantics as the
	 * driver's msgq (slot index in [0, msgCount) - the peer's free-space
	 * and slot math breaks on unbounded values). stat_seq stays
	 * monotonic per-record. */
	rm->stat_write = (rm->stat_write + elem_count) % rm->stat_msgcount;
	rm->stat_seq++;

	/* bump status TX header writePtr (offset 0x10) */
	new_wp = rm->stat_write;
	ret = gsp_rm_write_buf(ctx, rm->stat_off + 0x10,
			       &new_wp, sizeof(new_wp));
	if (ret) {
		nv_vgpu_err(ctx->vgpu, "vgsp-rm: status writePtr update failed ret=%d", ret);
		mutex_unlock(&rm->stat_lock);
		return ret;
	}

	/* Notify the guest. An event must also raise the GSP engine interrupt
	 * (falcon SWGEN0 + CPU_INTR leaf/top) so the guest's ISR drains the
	 * status queue and nv_post_event() wakes a client blocked in poll() on
	 * /dev/nvidia0 (e.g. a GLX swap). Replies only need the MSI-X ping
	 * because the client polls the queue for them. */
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
unsigned gsp_rm_ev_log_max;
static unsigned gsp_rm_ev_log;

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
unsigned gsp_rm_ev_seq;
unsigned gsp_rm_ev_nlist;
unsigned gsp_rm_ev_cl;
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
unsigned gsp_rm_ev_func;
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
	/* Never post across a queue reset: the guest has freed the old queue
	 * and re-parses on the next Booter completion. */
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

		/* m171: retired slots are not errors - skipping them
		 * keeps the hint's rc meaningful (a valid table must not
		 * report EINVAL because the last allocated slot is dead). */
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
	/* -EAGAIN: valid events existed but every one was dedup-skipped
	 * (normal during an active post burst); -ENOENT: nothing to post. */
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
		     "vgsp-rm: rmstate cmd{gpa=0x%llx->0x%llx off=0x%llx size=0x%x mc=%u ptes=%u read=%d our_read=%u hdr{wr=%u fl=0x%x rxoff=0x%x entryoff=0x%x}} "
		     "stat{gpa=0x%llx->0x%llx off=0x%llx size=0x%x mc=%u read=%d our_write=%u seq=%u hdr{wr=%u fl=0x%x rxoff=0x%x ours_written=%u} guest_read=%u gr_ret=%d}",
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

/* ============================================================
 * Queue-chain discovery (libos args -> RMARGS -> GSP_ARGUMENTS_CACHED)
 * ============================================================ */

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

	/* 3. Read GSP_ARGUMENTS_CACHED (MESSAGE_QUEUE_INIT_ARGUMENTS first) */
	ret = gsp_rm_read(ctx, gsp_args_gpa, &rm->mq, sizeof(rm->mq));
	if (ret) {
		nv_vgpu_err(ctx->vgpu, "vgsp-rm: GSP_ARGUMENTS_CACHED read failed ret=%d", ret);
		goto out;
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

	/* 5. Compute queue geometry. NOTE: the shared buffer is
	 * NV_MEMORY_NONCONTIGUOUS - only queue-offsets are linear, GPAs are
	 * not. Every access must translate through rm->ptes (gsp_rm_off_to_gpa). */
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

/* ============================================================
 * Command processing
 * ============================================================ */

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
	default:					return "UNKNOWN";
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
	const u8 *req_data = elem + GSPRM_ELEM_HDR_SIZE +
			     sizeof(struct gsprm_rpc_header);
	u8 *reply;
	u32 major, minor;

	memcpy(&major, req_data + 0, 4);
	memcpy(&minor, req_data + 4, 4);
	if (!major)
		major = GSPRM_VGX_VERSION_MAJOR;
	if (!minor && major != GSPRM_VGX_VERSION_MAJOR)
		minor = GSPRM_VGX_VERSION_MINOR;

	/* Detect Windows WDDM guests early from guestVersion/guestTitle before
	 * FIFO_GET_DEVICE_INFO_TABLE so OS-specific engine topology applies. */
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
	if (!reply) {
		nv_vgpu_err(ctx->vgpu, "vgsp-rm: SET_GUEST_SYSTEM_INFO reply alloc failed");
		return;
	}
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

/* ============================================================
 * GET_GSP_STATIC_INFO (function 65)
 *
 * Builds the 1656-byte GspStaticConfigInfo for TU104.
 * ============================================================ */

static void gsp_rm_build_static_info(u8 *buf, u64 fb_size)
{
	u64 val64;
	u32 val32;
	u8 *p;

	memset(buf, 0, TU104_GSCI_SIZE);

	/* grCapsBits (offset 0, 23 bytes) - basic GR caps */
	buf[0] = 0x01;	/* GR present */

	/* gidInfo (offset 24, 268 bytes): index(4) + flags(4) + length(4) + data(256) */
	p = buf + TU104_GSCI_OFF_gidInfo;
	val32 = 0;		memcpy(p + 0, &val32, 4);	/* index */
	val32 = 0x80000000;	memcpy(p + 4, &val32, 4);	/* flags: valid */
	val32 = 16;		memcpy(p + 8, &val32, 4);	/* length = 16 (UUID) */
	/* GPU UUID - deterministic fake for TU104 */
	memcpy(p + 12, "GPU-9da5e221-18", 15);

	/* SKUInfo (offset 292, 48 bytes) */
	p = buf + TU104_GSCI_OFF_SKUInfo;
	memcpy(p + 4, "TU104", 5);	/* chipSKU */
	memcpy(p + 13, "400", 3);	/* chipSKUMod */
	memcpy(p + 20, "N18E", 4);	/* project */
	memcpy(p + 24, "G3", 2);	/* projectSKU */

	/* fbRegionInfoParams (offset 344, 776 bytes) */
	p = buf + TU104_GSCI_OFF_fbRegionInfoParams;
	val32 = 1;		memcpy(p, &val32, 4);		/* numFBRegions = 1 */
	/* Region 0: base=0, limit=512MB-1, reserved=0 */
	{
		struct tu104_fb_region *region = (void *)(p + 8); /* 8-aligned */
		val64 = 0;		memcpy(&region->base, &val64, 8);
		val64 = (fb_size - 1);
		memcpy(&region->limit, &val64, 8);
		val64 = 0;		memcpy(&region->reserved, &val64, 8);
		val32 = 0;		memcpy(&region->performance, &val32, 4);
		region->supportCompressed = 0;
		/* memmgrCalcReservedFbSpace asserts that SOME region supports
		 * ISO "even if we have no display" - without it the reserved
		 * space split fails and kdisp can't allocate its channel
		 * table. A single ISO-capable region satisfies fast/slow/iso
		 * assignment. */
		region->supportISO = 1;
		region->bProtected = 0;
		memset(region->blackList, 0, sizeof(region->blackList));
	}

	/* sriovCaps (offset 1120, 80 bytes) - all zeros (not SR-IOV) */

	/* sriovMaxGfid (offset 1200, 4 bytes) */
	val32 = 0;
	memcpy(buf + TU104_GSCI_OFF_sriovMaxGfid, &val32, 4);

	/* engineCaps (offset 1204, 12 bytes)
	 *
	 * Bit N = RM_ENGINE_TYPE_<N> present (RM_ENGINE_TYPE_* equals the bit
	 * index, see gpu_engine_type.h). The async copy engine is
	 * RM_ENGINE_TYPE_COPY14 (0x17); clients (libcuda) refuse to create a
	 * context without it: the secondary/async engine record stays empty and
	 * the engine-context RM alloc is issued with class 0 (NV01_ROOT), which
	 * the driver must reject. */
	val32 = 0x60803E02;	/* GR0|CE0-4|COPY14|NVDEC0|NVDEC1 */
	memcpy(buf + TU104_GSCI_OFF_engineCaps, &val32, 4);
	val32 = 0x00362020;	/* NVENC0|SW|SEC2|HOST|PMU|FBFLCN */
	memcpy(buf + TU104_GSCI_OFF_engineCaps + 4, &val32, 4);
	val32 = 0;
	memcpy(buf + TU104_GSCI_OFF_engineCaps + 8, &val32, 4);

	/* poisonFuseEnabled (offset 1216, 1 byte) */
	buf[TU104_GSCI_OFF_poisonFuseEnabled] = 0;

	/* fb_length (offset 1224, 8 bytes) - this mdev's emulated FB size.
	 * Kept in lockstep with NV_PFB_PRI_MMU_LOCAL_MEMORY_RANGE and
	 * wpr2_addr_lo (all derive from nv_vgpu_fb_emul_size). */
	val64 = fb_size;
	memcpy(buf + TU104_GSCI_OFF_fb_length, &val64, 8);

	/* fbio_mask (offset 1232, 8 bytes) - 8 FBIOs for 256-bit bus */
	val64 = 0xFF;
	memcpy(buf + TU104_GSCI_OFF_fbio_mask, &val64, 8);

	/* fb_bus_width (offset 1240, 4 bytes) - 256-bit */
	val32 = 256;
	memcpy(buf + TU104_GSCI_OFF_fb_bus_width, &val32, 4);

	/* fb_ram_type (offset 1244, 4 bytes) - GDDR6 = 6 */
	val32 = 6;
	memcpy(buf + TU104_GSCI_OFF_fb_ram_type, &val32, 4);

	/* fbp_mask (offset 1248, 8 bytes) - 6 FBPs for 6 GPCs */
	val64 = 0x3F;
	memcpy(buf + TU104_GSCI_OFF_fbp_mask, &val64, 8);

	/* l2_cache_size (offset 1256, 4 bytes) - 4MB */
	val32 = 0x400000;
	memcpy(buf + TU104_GSCI_OFF_l2_cache_size, &val32, 4);

	/* gpuNameString (offset 1260, 64 bytes) */
	strncpy((char *)(buf + TU104_GSCI_OFF_gpuNameString),
		"NVIDIA GeForce RTX 2080 SUPER", 64);

	/* gpuShortNameString (offset 1324, 64 bytes) */
	strncpy((char *)(buf + TU104_GSCI_OFF_gpuShortNameString),
		"TU104", 64);

	/* gpuNameString_Unicode (offset 1388, 128 bytes) - skip for now */

	/* Branding booleans */
	buf[TU104_GSCI_OFF_bIsMobile] = 1;	/* Mobile/Max-Q */

	/* bar1PdeBase (offset 1536, 8 bytes) */
	val64 = (fb_size >= 0x400000ULL) ? (fb_size - 0x200000ULL) : 0;
	memcpy(buf + TU104_GSCI_OFF_bar1PdeBase, &val64, 8);

	/* bar2PdeBase (offset 1544, 8 bytes) */
	val64 = (fb_size >= 0x400000ULL) ? (fb_size - 0x1ff000ULL) : 0;
	memcpy(buf + TU104_GSCI_OFF_bar2PdeBase, &val64, 8);

	/* bVbiosValid (offset 1552, 1 byte) */
	buf[TU104_GSCI_OFF_bVbiosValid] = 1;

	/* vbiosSubVendor (offset 1556, 4 bytes) - ASUS */
	val32 = 0x1043;
	memcpy(buf + TU104_GSCI_OFF_vbiosSubVendor, &val32, 4);

	/* vbiosSubDevice (offset 1560, 4 bytes) */
	val32 = 0x1F01;
	memcpy(buf + TU104_GSCI_OFF_vbiosSubDevice, &val32, 4);

	/* hInternalClient/Device/Subdevice */
	val32 = TU104_H_INTERNAL_CLIENT;
	memcpy(buf + TU104_GSCI_OFF_hInternalClient, &val32, 4);
	val32 = TU104_H_INTERNAL_DEVICE;
	memcpy(buf + TU104_GSCI_OFF_hInternalDevice, &val32, 4);
	val32 = TU104_H_INTERNAL_SUBDEVICE;
	memcpy(buf + TU104_GSCI_OFF_hInternalSubdevice, &val32, 4);

	/* ecidInfo (offset 1616, 24 bytes) - leave zeroed */

	/* fwWprLayoutOffset (offset 1640, 16 bytes): nonWprHeapOffset, frtsOffset */
	val64 = 0;
	memcpy(buf + TU104_GSCI_OFF_fwWprLayoutOffset, &val64, 8);
	val64 = fb_size - 0x200000; /* frtsOffset = fbSize - 2MB */
	memcpy(buf + TU104_GSCI_OFF_fwWprLayoutOffset + 8, &val64, 8);
}

/*
 * P2 static-config identity overlay: replace the emulated identity fields
 * (GPU name, short name, VBIOS valid/subvendor/subdevice) with the live
 * decode from the backend snapshot. FB geometry, masks, engine caps, PDE
 * bases and handles stay emulated in this phase. The wait is bounded and
 * sleeps; any miss leaves the emulated reply intact (fail-open).
 */
#define GSPRM_STATIC_LIVE_WAIT_MS	2000

static void gsp_rm_apply_static_overlay(struct gsp_emu_context *ctx, u8 *buf)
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

	/* Wire slots: name 64 B at 1260, short name 64 B at 1324. An empty
	 * live string never clears the emulated one. */
	if (snap->gpu_name[0])
		strscpy((char *)(buf + TU104_GSCI_OFF_gpuNameString),
			snap->gpu_name,
			TU104_GSCI_OFF_gpuShortNameString -
				TU104_GSCI_OFF_gpuNameString);
	if (snap->gpu_short_name[0])
		strscpy((char *)(buf + TU104_GSCI_OFF_gpuShortNameString),
			snap->gpu_short_name,
			TU104_GSCI_OFF_gpuNameString_Unicode -
				TU104_GSCI_OFF_gpuShortNameString);

	/* Only overlay the VBIOS identity when the live decode carries a valid
	 * VBIOS; never clear an emulated valid flag. */
	if (snap->b_vbios_valid) {
		buf[TU104_GSCI_OFF_bVbiosValid] = 1;
		val16 = (u16)snap->vbios_sub_vendor;
		memcpy(buf + TU104_GSCI_OFF_vbiosSubVendor, &val16, sizeof(val16));
		val16 = (u16)snap->vbios_sub_device;
		memcpy(buf + TU104_GSCI_OFF_vbiosSubDevice, &val16, sizeof(val16));
	}

	rm->static_live++;
	nv_vgpu_info(ctx->vgpu,
		     "vgsp-rm: static-info overlay applied (generation=%u): name='%s' short='%s' vbiosValid=%u subVendor=0x%04x subDevice=0x%04x",
		     snap->generation, snap->gpu_name, snap->gpu_short_name,
		     snap->b_vbios_valid, (u16)snap->vbios_sub_vendor,
		     (u16)snap->vbios_sub_device);
	kfree(snap);
}

static void gsp_rm_patch_slice_static_info(u8 *buf, u32 len, u64 fb_size)
{
	u64 val64;
	u32 val32;

	if (len < TU104_GSCI_SIZE || fb_size < 0x02000000ULL)
		return;

	/* Expose only the guest VM's isolated VRAM slice [0 .. fb_size - 1]. */
	memset(buf + TU104_GSCI_OFF_fbRegionInfoParams, 0, 776);
	val32 = 1;
	memcpy(buf + TU104_GSCI_OFF_fbRegionInfoParams, &val32, 4);
	{
		struct tu104_fb_region *region =
			(void *)(buf + TU104_GSCI_OFF_fbRegionInfoParams + 8);
		val64 = 0;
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
	memcpy(buf + TU104_GSCI_OFF_sriovMaxGfid, &val32, 4);
	val64 = fb_size;
	memcpy(buf + TU104_GSCI_OFF_fb_length, &val64, 8);
	val64 = fb_size - 0x00200000ULL;
	memcpy(buf + TU104_GSCI_OFF_bar1PdeBase, &val64, 8);
	val64 = fb_size - 0x001ff000ULL;
	memcpy(buf + TU104_GSCI_OFF_bar2PdeBase, &val64, 8);
	val64 = fb_size - 0x01000000ULL;
	memcpy(buf + TU104_GSCI_OFF_fwWprLayoutOffset, &val64, 8);
	val64 = fb_size - 0x00100000ULL;
	memcpy(buf + TU104_GSCI_OFF_fwWprLayoutOffset + 8, &val64, 8);
}

static void gsp_rm_handle_get_static_info(struct gsp_emu_context *ctx,
					   u32 sequence)
{
	struct gsp_rm_emu *rm = ctx->rm_emu;
	u8 *reply;

	if (ctx->vgpu && ctx->vgpu->is_gb10b) {
		struct gsp_phys_backend_static_config *snap =
			kmalloc(sizeof(*snap), GFP_KERNEL);
		int sret = snap ? gsp_phys_backend_static_wait(snap, 5000) : -ENOMEM;

		if (!sret && snap && snap->raw_sci_len >= 1792) {
			nv_vgpu_info(ctx->vgpu,
				     "vgsp-gb10b-rm: GET_GSP_STATIC_INFO seq=%u -> live %u B (name='%s' short='%s' int=0x%x/0x%x/0x%x)",
				     sequence, snap->raw_sci_len, snap->gpu_name,
				     snap->gpu_short_name, snap->h_internal_client,
				     snap->h_internal_device,
				     snap->h_internal_subdevice);
			if (gsp_rm_send(ctx, GSPRM_RPC_FUNC_GET_GSP_STATIC_INFO,
					sequence, 0, snap->raw_sci,
					snap->raw_sci_len))
				nv_vgpu_err(ctx->vgpu, "vgsp-gb10b-rm: GET_GSP_STATIC_INFO reply send failed");
			else
				rm->rpcs_replied++;
			kfree(snap);
			return;
		}
		nv_vgpu_warn(ctx->vgpu,
			     "vgsp-gb10b-rm: live static-info unavailable (ret=%d len=%u); returning zeroed 1792B fallback",
			     sret, snap ? snap->raw_sci_len : 0u);
		kfree(snap);
		reply = kzalloc(1792, GFP_KERNEL);
		if (!reply)
			return;
		if (!gsp_rm_send(ctx, GSPRM_RPC_FUNC_GET_GSP_STATIC_INFO,
				 sequence, 0, reply, 1792))
			rm->rpcs_replied++;
		kfree(reply);
		return;
	}

	if (ctx->vgpu &&
	    (ctx->vgpu->arch == VGSP_ARCH_GA102 ||
	     ctx->vgpu->arch == VGSP_ARCH_GB202)) {
		struct gsp_phys_backend_static_config *snap =
			kmalloc(sizeof(*snap), GFP_KERNEL);
		int sret = snap ? gsp_phys_backend_static_wait(snap, 5000) : -ENOMEM;

		if (!sret && snap && snap->raw_sci_len >= TU104_GSCI_SIZE) {
			u64 fb_sz = nv_vgpu_fb_emul_size(ctx->vgpu);

			gsp_rm_patch_slice_static_info(snap->raw_sci,
						       snap->raw_sci_len,
						       fb_sz);
			nv_vgpu_info(ctx->vgpu,
				     "vgsp-rm: %s GET_GSP_STATIC_INFO seq=%u -> live %u B patched to fb=%lluMB (name='%s')",
				     vgsp_arch_name(ctx->vgpu->arch), sequence,
				     snap->raw_sci_len,
				     (unsigned long long)(fb_sz >> 20),
				     snap->gpu_name);
			if (gsp_rm_send(ctx, GSPRM_RPC_FUNC_GET_GSP_STATIC_INFO,
					sequence, 0, snap->raw_sci,
					snap->raw_sci_len))
				nv_vgpu_err(ctx->vgpu, "vgsp-rm: GET_GSP_STATIC_INFO reply send failed");
			else
				rm->rpcs_replied++;
			kfree(snap);
			return;
		}
		kfree(snap);
	}

	reply = kzalloc(TU104_GSCI_SIZE, GFP_KERNEL);
	if (!reply) {
		nv_vgpu_err(ctx->vgpu, "vgsp-rm: GET_GSP_STATIC_INFO reply alloc failed");
		return;
	}

	gsp_rm_build_static_info(reply, nv_vgpu_fb_emul_size(ctx->vgpu));
	gsp_rm_apply_static_overlay(ctx, reply);

	nv_vgpu_info(ctx->vgpu, "vgsp-rm: GET_GSP_STATIC_INFO seq=%u -> %u bytes (fb=%lluMB, engines=0x%x/0x%x)",
		     sequence, TU104_GSCI_SIZE,
		     (unsigned long long)(nv_vgpu_fb_emul_size(ctx->vgpu) >> 20),
		     0x60003E02, 0x362020);

	if (gsp_rm_send(ctx, GSPRM_RPC_FUNC_GET_GSP_STATIC_INFO, sequence, 0,
			reply, TU104_GSCI_SIZE))
		nv_vgpu_err(ctx->vgpu, "vgsp-rm: GET_GSP_STATIC_INFO reply send failed");
	else
		rm->rpcs_replied++;

	kfree(reply);
}

/* ============================================================
 * GSP_RM_CONTROL (function 76) - sub-command dispatch
 *
 * rpc_gsp_rm_control_v03_00: hClient(4) + hObject(4) + cmd(4) + status(4)
 *                            + paramsSize(4) + flags(4) + params[]
 * ============================================================ */

struct gsp_rm_control_req {
	u32 hClient;
	u32 hObject;
	u32 cmd;
	u32 status;
	u32 paramsSize;
	u32 flags;
	/* params[] follows */
};

#define GSP_RM_CTRL_HDR_SIZE	24
static void gsp_rm_handle_fifo_device_table(struct gsp_emu_context *ctx,
					     u32 sequence,
					     struct gsp_rm_control_req *req,
					     const u8 *req_params,
					     u32 *out_status,
					     u8 *out_params, u32 *out_params_size)
{
	struct tu104_fifo_get_device_info_params *fifo_params;
	u32 base, count, i, copy_count;

	fifo_params = (struct tu104_fifo_get_device_info_params *)out_params;
	base = 0;
	/* baseIndex is the first field of the request params, which live in
	 * the queue element buffer (NOT after the local header struct!). Only
	 * readable when the whole request fits in the first element. */
	if (req->paramsSize >= 4 &&
	    req->paramsSize + GSP_RM_CTRL_HDR_SIZE <= GSPRM_MAX_SINGLE_ELEM_DATA)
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
		memcpy(&fifo_params->entries[i], &tu104_engine_table[base + i],
		       sizeof(struct tu104_fifo_device_entry));
		/* Windows WDDM expects CE2 on GR0 runlist 0 (GRCE); Linux UVM
		 * requires CE2 on its own async runlist 2 so TSG keys
		 * (runlist_id << 32 | tsg_id) never collide with GR0. */
		if (ctx->vgpu && ctx->vgpu->is_wddm_guest &&
		    base + i == 3 &&
		    fifo_params->entries[i].engineData[EI_RM_ENGINE_TYPE] ==
		    TU104_RM_ENGINE_CE2) {
			fifo_params->entries[i].engineData[EI_RUNLIST] = 0;
			fifo_params->entries[i].pbdmaIds[0] = 0;
			fifo_params->entries[i].pbdmaFaultIds[0] =
				TU104_PBDMA_FAULT_ID_BASE + 0;
		}
	}

	*out_params_size = offsetof(struct tu104_fifo_get_device_info_params,
				     entries) +
			   copy_count * sizeof(struct tu104_fifo_device_entry);
	*out_status = 0; /* NV_OK */

	nv_vgpu_info(ctx->vgpu, "vgsp-rm: FIFO_GET_DEVICE_INFO_TABLE base=%u count=%u more=%u",
		     base, copy_count, fifo_params->bMore);
}

static void gsp_rm_handle_intr_kernel_table(struct gsp_emu_context *ctx,
					     u32 sequence,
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

	/* Subtree map - must match intrInitSubtreeMap_TU102 (the values
	 * physical-path guests receive from real GSP-RM):
	 *   ESCHED_DRIVEN_ENGINE            = {3,3} (STALL_SUBTREE)
	 *   ESCHED_DRIVEN_ENGINE_NOTIF      = {0,0}
	 *   UVM_OWNED                       = {1,1} (fault 64, access cntr 72)
	 *   UVM_SHARED                      = {2,2} (doorbells/GSP/DISP)
	 *   DEFAULT/RUNLIST/RUNLIST_NOTIF   = INVALID (unset on Turing)
	 * intrCacheIntrFields requires accessCntrSubtree(=1) within
	 * UVM_OWNED and UVM_SHARED to be a single subtree. */
	{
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
	}

	/* The driver reads subtreeMap at offset 2052 (after the full
	 * 128-entry array), so the reply must span the whole struct -
	 * not just the used entries. */
	*out_params_size = offsetof(struct tu104_intr_get_kernel_table_params,
				     subtreeMap) +
			   sizeof(intr_params->subtreeMap);
	*out_status = 0;

	nv_vgpu_info(ctx->vgpu, "vgsp-rm: INTR_GET_KERNEL_TABLE tableLen=%u",
		     TU104_INTR_KERNEL_TABLE_SIZE);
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
	/* NV2080_CTRL_INTERNAL_GPU_GET_USER_REGISTER_ACCESS_MAP_PARAMS:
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
						  u32 *out_status,
						  u8 *out_params,
						  u32 *out_params_size)
{
	u32 val32;

	memset(out_params, 0, 36);

	/*
	 * feHwSysCap: NV_PDISP_FE_HW_SYS_CAP_HEAD_EXISTS(i) occupies bit i
	 * (dev_disp.h v03_00); head 0 exists on the emulated board.
	 */
	val32 = 0x1;
	memcpy(out_params + 0, &val32, 4);

	/*
	 * windowPresentMask: bit i = window instance i present. Mirrors the
	 * caps notifier's SYS_CAPB=0xff and the NV0073 window assignment
	 * (windows 0/1 flexible) - eight usable windows.
	 */
	val32 = 0xff;
	memcpy(out_params + 4, &val32, 4);

	val32 = 1;	/* numHeads */
	memcpy(out_params + 12, &val32, 4);

	/*
	 * numDispChannels sizes pClientChannelTable[], indexed by the packed
	 * channel number kdispGetChannelNum returns: CORE=0, WIN(i)=1+i,
	 * WINIM(i)=33+i, CURS(i)=73+i. Cover CURS(7)=80 -> 81 entries so any
	 * instance the guest allocates stays in bounds.
	 */
	val32 = 81;
	memcpy(out_params + 32, &val32, 4);

	*out_params_size = 36;
	*out_status = 0;

	nv_vgpu_info(ctx->vgpu,
		     "vgsp-rm: DISPLAY_GET_STATIC_INFO -> heads=1 dispChannels=81 winMask=0xff feHwSysCap=0x1");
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
		/* Same rejection the real RM's VF handler uses for ids
		 * outside the engine context properties range. */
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
			 * flexible (0xFF), the rest absent (0). */
		if (sz >= 36) {
			out_params[4] = 0xff;
			out_params[5] = 0xff;
		}
		break;
	case 0x730107:	/* SYSTEM_GET_SUPPORTED: {subDev, displayMask,
			 * displayMaskDDC} - display id 0 supported + DDC. */
		if (sz >= 12) {
			memcpy(out_params + 4, &one, 4);
			memcpy(out_params + 8, &one, 4);
		}
		break;
	case 0x730108:	/* SYSTEM_GET_CONNECT_STATE: {subDev, flags,
			 * displayMask, retryTimeMs} - report the requested
			 * display 0 connected (NVKMS polls this ~126x while
			 * opening the display; zero made it set NoScanout). */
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
			 * displayType} - display 0 is our static DFP. */
		if (sz >= 12) {
			v = 2;	/* NV0073_CTRL_SPECIFIC_DISPLAY_TYPE_DFP */
			memcpy(out_params + 8, &v, 4);
		}
		break;
	case 0x73028a:	/* SPECIFIC_GET_PCLK_LIMIT: {subDev, displayId,
			 * pclkLimit, orPclkLimit, vbPclkLimit} in kHz. The
			 * TMDS SOR caps (600 MHz) are the real limit; a sane
			 * RM value also keeps non-TMDS validation working. */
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
			 * bIsDispDynamic} */
		if (sz >= 52) {
			v = 2;	/* NV0073_CTRL_SPECIFIC_OR_TYPE_SOR */
			memcpy(out_params + 12, &v, 4);
			v = 1;	/* SOR_SINGLE_TMDS_A (no DP aux) */
			memcpy(out_params + 16, &v, 4);
			/* location=0 (chip), remaining out-fields stay 0:
			 * not lit by vbios, not dynamic. */
		}
		break;
	case 0x730250:	/* SPECIFIC_GET_CONNECTOR_DATA: {subDev,
			 * displayId, flags, DDCPartners, count,
			 * data[4]{index,type,location}, platform} */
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
			 * to head 0 (headRoutingMap=0). */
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
			 * UHBRSupportedByDfp} - flags signal bits = TMDS(0) */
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

		/* The GR-synchronous CEs (GRCE) are the ones sharing the GR
		 * PBDMA. The client picks the last GRCE as its compute
		 * companion ("ceForCompute", rm_device.c) and every non-GRCE
		 * CE becomes an async CE. Measured on the same silicon: two
		 * GRCEs (host ASYNC_ENGINE_COUNT=3 of 5); with fewer the
		 * client's context-creation walk ends with an empty
		 * secondary-engine record and the engine RM alloc is issued
		 * with class 0. */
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
 * values instead; 128 KiB comprPageSize aligns such surfaces normally.
 * Param memsys_static_config=0 restores the legacy zero reply.
 */
static bool gsp_rm_memsys_static_config = true;
module_param_named(memsys_static_config, gsp_rm_memsys_static_config, bool, 0644);
MODULE_PARM_DESC(memsys_static_config,
	"Serve the TU104 MEMSYS_GET_STATIC_CONFIG (comprPageSize=128K) instead of the legacy zero reply (default 1)");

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
static void gsp_rm_handle_kgr_get_global_sm_order(struct gsp_emu_context *ctx,
						  u32 sequence,
						  u32 *out_status,
						  u8 *out_params,
						  u32 *out_params_size)
{
	struct tu104_gr_global_sm_order *order =
		(struct tu104_gr_global_sm_order *)out_params; /* engine 0 */
	u32 idx = 0;
	u32 gpc, tpc, sm;

	memset(out_params, 0, TU104_GR_MAX_ENGINES *
	       sizeof(struct tu104_gr_global_sm_order));

	for (gpc = 0; gpc < TU104_NUM_GPC; gpc++) {
		for (tpc = 0; tpc < TU104_TPC_PER_GPC; tpc++) {
			for (sm = 0; sm < TU104_SM_PER_TPC; sm++) {
				struct tu104_gr_sm_id *e = &order->globalSmId[idx++];

				e->gpcId = gpc;
				e->localTpcId = tpc;
				e->localSmId = sm;
				e->globalTpcId = gpc * TU104_TPC_PER_GPC + tpc;
				e->virtualGpcId = gpc;
				e->migratableTpcId = e->globalTpcId;
			}
		}
	}
	order->numSm = TU104_NUM_SM;
	order->numTpc = TU104_NUM_TPC;

	*out_params_size = TU104_GR_MAX_ENGINES *
			   sizeof(struct tu104_gr_global_sm_order);
	*out_status = 0;

	nv_vgpu_info(ctx->vgpu, "vgsp-rm: KGR_GET_GLOBAL_SM_ORDER -> %u SMs, %u TPCs on GR0",
		     TU104_NUM_SM, TU104_NUM_TPC);
}

/*
 * STATIC_KGR_GET_INFO (0x20800a2a)
 *
 * Returns the GR infoList the driver caches as pGrInfo and reads by index -
 * critically MAX_SUBCONTEXT_COUNT (0x2c): zero makes the channel group's
 * numMax==0 and channel allocation asserts (numMax == numFree && numMax != 0
 * -> NV_ERR_INVALID_STATE -> "No devices"). Fill TU104 litter topology +
 * subcontext counts (MAX_VEID_COUNT_INIT = 64). engineInfo[8] x infoList[58]
 * of {index,data} = 3712 bytes; engine 0 = GR0.
 */
static void gsp_rm_handle_kgr_get_info(struct gsp_emu_context *ctx,
				       u32 sequence,
				       u32 *out_status,
				       u8 *out_params,
				       u32 *out_params_size)
{
	struct tu104_gr_static_info *info =
		(struct tu104_gr_static_info *)out_params; /* engine 0 */
	u32 i;

	memset(out_params, 0, TU104_GR_INFO_MAX_ENGINES *
	       sizeof(struct tu104_gr_static_info));

	/* positional array: index field = position for every entry */
	for (i = 0; i < TU104_GR_INFO_MAX_SIZE; i++)
		info->infoList[i].index = i;

	/* TU104 litter topology: 6 GPC x 4 TPC x 2 SM = 48 SMs */
	info->infoList[TU104_GR_INFO_IDX_LITTER_NUM_GPCS].data = TU104_NUM_GPC;
	info->infoList[TU104_GR_INFO_IDX_LITTER_NUM_TPC_PER_GPC].data =
		TU104_GR_INFO_LITTER_NUM_TPC_PER_GPC;
	info->infoList[TU104_GR_INFO_IDX_GPU_CORE_COUNT].data = TU104_NUM_SM;
	info->infoList[TU104_GR_INFO_IDX_LITTER_NUM_SM_PER_TPC].data = TU104_SM_PER_TPC;
	info->infoList[TU104_GR_INFO_IDX_FAMILY_MAX_TPC_PER_GPC].data = TU104_TPC_PER_GPC;

	/* Indices libcuda fetches via NV2080_CTRL_CMD_GR_GET_INFO when it
	 * builds the ucode-image clock table (GR_GET_INFO copies
	 * pGrInfo->infoList[index].data). Observed on real TU104: index 9
	 * -> 24 (devstate+0xe94 TPC count; 0 makes FUN_003e35f0 return
	 * NV_ERR_INVALID_ARGUMENT and cuCtxCreate fail 999), index 7 -> 6,
	 * index 0x17 -> 6 (devstate+0xb0/+0xb4 SM/TPC), index 0x22 -> 48. */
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

	/* Complete TU104 GR static info fields queried by D3D11/D3D12 UMD
	 * (nvwgf2umx.dll divides by litter/register/SP counts during
	 * D3D11CreateDevice and faults with 0xc0000094 if left zero). */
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

	*out_params_size = TU104_GR_INFO_MAX_ENGINES *
			   sizeof(struct tu104_gr_static_info);
	*out_status = 0;

	nv_vgpu_info(ctx->vgpu, "vgsp-rm: KGR_GET_INFO -> GR0 litter %uGPC/%uTPC/%uSM, maxSubctx=%u",
		     TU104_NUM_GPC, TU104_TPC_PER_GPC, TU104_NUM_SM,
		     TU104_MAX_SUBCONTEXT_COUNT);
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
			/* r1781/CONT.435: use 0 (not NV_U32_MAX) for buffer
			 * kinds this chip does not support.  kgraphics treats
			 * size==0 as "not supported" and skips the buffer
			 * (kernel_graphics.c:1785); an NV_U32_MAX byte length
			 * would instead round up to exactly 4 GiB in the
			 * page-count computation.  The reserve-size sum also
			 * guards on NV_U32_MAX, so 0 is both safe and honest. */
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
module_param_named(wall2_fb_compr_mb, gsp_rm_fb_compr_mb, uint, 0644);
MODULE_PARM_DESC(wall2_fb_compr_mb, "FB_GET_INFO_V2 COMPRESSION_SIZE in MiB (default 128, 0 = none)");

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
					 u32 *out_params_size)
{
	struct tu104_fb_get_info_v2_params *reply =
		(struct tu104_fb_get_info_v2_params *)out_params;
	u32 count = 0;
	u32 i;

	if (req_params_size >= sizeof(count))
		memcpy(&count, req_params, sizeof(count));
	if (count > TU104_FB_INFO_MAX_LIST_SIZE)
		count = TU104_FB_INFO_MAX_LIST_SIZE;

	memset(out_params, 0, sizeof(*reply));
	reply->fbInfoListSize = count;

	for (i = 0; i < count; i++) {
		const u8 *in = req_params + sizeof(count) +
			       i * sizeof(struct tu104_fb_info_entry);
		u32 index = 0;

		if (sizeof(count) + (i + 1) * sizeof(struct tu104_fb_info_entry) <=
		    req_params_size)
			memcpy(&index, in, sizeof(index));

		reply->fbInfoList[i].index = index;
		reply->fbInfoList[i].data = tu104_fb_info_data(ctx, index);
	}

	*out_params_size = sizeof(*reply);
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
	"BUS_GET_INFO_V2 GPU_GART_SIZE in MiB (default 256; 0 = historical zero reply, A/B). "
	"4096 made the guest allocate a 4 GiB GART sysmem object at GL init (c15-c22 OOM/crash); "
	"256 keeps the GART well below guest RAM.");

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

		if (GSPRM_COPY_PDES_LEVELS_OFF +
		    (i + 1) * GSPRM_COPY_PDES_LEVEL_SIZE > params_size)
			break;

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
		} else if ((h_object == 0xcu || h_object == 0xff000870u ||
			    h_object == 0xff000850u ||
			    ctx->vgpu->is_wddm_guest) &&
			   rm->pt.levels[0].page_shift == 47 &&
			   rm->pt.levels[0].phys != 0) {
			/*
			 * Kernel CeUtils scrubber VAS (0xc) and Windows WDDM
			 * KMD/process VASes (0xff000870 / 0xff000850 / any
			 * subsequent WDDM client VAS): register the L0 page
			 * directory directly so svc_scrub_pass and GPFIFO/
			 * pushbuffer VA walks resolve immediately.
			 */
			struct sema_vaspace_desc vdesc;

			if (h_object == 0xff000870u || h_object == 0xff000850u)
				ctx->vgpu->is_wddm_guest = true;
			memset(&vdesc, 0, sizeof(vdesc));
			vdesc.vgpu = ctx->vgpu;
			vdesc.h_vaspace = (ctx->vgpu->is_wddm_guest &&
					   h_object != 0xff000870u) ?
				(h_client ^ h_object) : h_object;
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
			/* Partial non-root level copy (pageShift != 47): ignore
			 * so lower page tables never pollute root PDB state. */
		} else {
			gsp_sema_service_vaspace_candidate_add(
				ctx->vgpu, h_object, rm->pt.levels[0].phys,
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
#define GSPRM_TSG_VAS_MAX	32
struct gsp_rm_tsg_vas {
	struct nv_vgpu_device *vgpu;
	u32 h_client;
	u32 h_tsg;
	u32 h_vaspace;
	/* r33: NV2080_ENGINE_TYPE_* the channel group runs on (@12). */
	u32 engine_type;
};
static struct gsp_rm_tsg_vas gsp_rm_tsg_vas_tab[GSPRM_TSG_VAS_MAX];
static u32 gsp_rm_tsg_vas_next;

static void gsp_rm_tsg_vas_note(struct nv_vgpu_device *vgpu, u32 h_client,
				u32 h_tsg, u32 h_vaspace, u32 engine_type)
{
	u32 i;

	if (!h_tsg || (!h_vaspace && !engine_type))
		return;
	for (i = 0; i < GSPRM_TSG_VAS_MAX; i++) {
		if (gsp_rm_tsg_vas_tab[i].vgpu == vgpu &&
		    gsp_rm_tsg_vas_tab[i].h_client == h_client &&
		    gsp_rm_tsg_vas_tab[i].h_tsg == h_tsg) {
			if (h_vaspace)
				gsp_rm_tsg_vas_tab[i].h_vaspace = h_vaspace;
			if (engine_type)
				gsp_rm_tsg_vas_tab[i].engine_type =
					engine_type;
			return;
		}
	}
	i = gsp_rm_tsg_vas_next++ % GSPRM_TSG_VAS_MAX;
	gsp_rm_tsg_vas_tab[i].vgpu = vgpu;
	gsp_rm_tsg_vas_tab[i].h_client = h_client;
	gsp_rm_tsg_vas_tab[i].h_tsg = h_tsg;
	gsp_rm_tsg_vas_tab[i].h_vaspace = h_vaspace;
	gsp_rm_tsg_vas_tab[i].engine_type = engine_type;
}

static u32 gsp_rm_tsg_vas_lookup(struct nv_vgpu_device *vgpu, u32 h_client,
				 u32 h_tsg)
{
	u32 i;

	for (i = 0; i < GSPRM_TSG_VAS_MAX; i++) {
		if (gsp_rm_tsg_vas_tab[i].vgpu == vgpu &&
		    gsp_rm_tsg_vas_tab[i].h_client == h_client &&
		    gsp_rm_tsg_vas_tab[i].h_tsg == h_tsg)
			return gsp_rm_tsg_vas_tab[i].h_vaspace;
	}
	return 0;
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
	u32 i;

	for (i = 0; i < GSPRM_TSG_VAS_MAX; i++) {
		if (gsp_rm_tsg_vas_tab[i].vgpu == vgpu &&
		    gsp_rm_tsg_vas_tab[i].h_client == h_client &&
		    gsp_rm_tsg_vas_tab[i].h_tsg == h_tsg)
			return gsp_rm_tsg_vas_tab[i].engine_type;
	}
	return 0;
}

static void gsp_rm_tsg_vas_retire(struct nv_vgpu_device *vgpu, u32 h_client,
				  u32 h_object)
{
	u32 i;

	for (i = 0; i < GSPRM_TSG_VAS_MAX; i++) {
		if (gsp_rm_tsg_vas_tab[i].vgpu == vgpu &&
		    gsp_rm_tsg_vas_tab[i].h_client == h_client &&
		    gsp_rm_tsg_vas_tab[i].h_tsg == h_object)
			memset(&gsp_rm_tsg_vas_tab[i], 0,
			       sizeof(gsp_rm_tsg_vas_tab[i]));
	}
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
#define GSPRM_CTXSHARE_VAS_MAX	32
struct gsp_rm_ctxshare_vas {
	struct nv_vgpu_device *vgpu;
	u32 h_client;
	u32 h_ctxshare;
	u32 h_vaspace;
};
static struct gsp_rm_ctxshare_vas gsp_rm_ctxshare_vas_tab[GSPRM_CTXSHARE_VAS_MAX];
static u32 gsp_rm_ctxshare_vas_next;

static void gsp_rm_ctxshare_vas_note(struct nv_vgpu_device *vgpu, u32 h_client,
				     u32 h_ctxshare, u32 h_vaspace)
{
	u32 i;

	if (!h_ctxshare || !h_vaspace)
		return;
	for (i = 0; i < GSPRM_CTXSHARE_VAS_MAX; i++) {
		if (gsp_rm_ctxshare_vas_tab[i].vgpu == vgpu &&
		    gsp_rm_ctxshare_vas_tab[i].h_client == h_client &&
		    gsp_rm_ctxshare_vas_tab[i].h_ctxshare == h_ctxshare) {
			gsp_rm_ctxshare_vas_tab[i].h_vaspace = h_vaspace;
			return;
		}
	}
	i = gsp_rm_ctxshare_vas_next++ % GSPRM_CTXSHARE_VAS_MAX;
	gsp_rm_ctxshare_vas_tab[i].vgpu = vgpu;
	gsp_rm_ctxshare_vas_tab[i].h_client = h_client;
	gsp_rm_ctxshare_vas_tab[i].h_ctxshare = h_ctxshare;
	gsp_rm_ctxshare_vas_tab[i].h_vaspace = h_vaspace;
}

static u32 gsp_rm_ctxshare_vas_lookup(struct nv_vgpu_device *vgpu, u32 h_client,
				      u32 h_ctxshare)
{
	u32 i;

	for (i = 0; i < GSPRM_CTXSHARE_VAS_MAX; i++) {
		if (gsp_rm_ctxshare_vas_tab[i].vgpu == vgpu &&
		    gsp_rm_ctxshare_vas_tab[i].h_client == h_client &&
		    gsp_rm_ctxshare_vas_tab[i].h_ctxshare == h_ctxshare)
			return gsp_rm_ctxshare_vas_tab[i].h_vaspace;
	}
	return 0;
}

static void gsp_rm_ctxshare_vas_retire(struct nv_vgpu_device *vgpu,
				       u32 h_client, u32 h_object)
{
	u32 i;

	for (i = 0; i < GSPRM_CTXSHARE_VAS_MAX; i++) {
		if (gsp_rm_ctxshare_vas_tab[i].vgpu == vgpu &&
		    gsp_rm_ctxshare_vas_tab[i].h_client == h_client &&
		    gsp_rm_ctxshare_vas_tab[i].h_ctxshare == h_object)
			memset(&gsp_rm_ctxshare_vas_tab[i], 0,
			       sizeof(gsp_rm_ctxshare_vas_tab[i]));
	}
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

	if (params_size < GSPRM_CHAN_NOTIFIER_MEM + 8) {
		/*
		 * r828 diag: a channel-class alloc whose params are shorter
		 * than the notifier field is not registered, silently. The
		 * RC watchdog channel (hObject 0x31415900) never appeared in
		 * the sema table; name every such skip with its size so the
		 * shape question is answered by a log, not inference.
		 */
		pr_info("vgsp-rm: channel alloc hObject=0x%x params_size=%u too short (< %u); NOT registered\n",
			h_object, params_size, GSPRM_CHAN_NOTIFIER_MEM + 8);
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
	memcpy(&desc.engine_type, params + GSPRM_CHAN_ENGINE_TYPE, 4);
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
	if (params_size >= 248)
		memcpy(&desc.internal_flags, params + 244, 4);
	if (params_size >= 300)
		memcpy(&desc.process_id, params + 296, 4);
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
	}
	memcpy(&desc.cid, params + GSPRM_CHAN_CID, 4);
	memcpy(&desc.instance_pa, params + GSPRM_CHAN_INSTANCE_MEM, 8);
	memcpy(&desc.userd_pa, params + GSPRM_CHAN_USERD_MEM, 8);
	userd_wire_base = desc.userd_pa;
	/*
	 * SESSION 153-CONTINUED-38: the USERD control page sits at
	 * userdMem.address + userdOffset[subDeviceId] (NV_CHANNEL_ALLOC_PARAMS
	 * userdOffset[NV_MAX_SUBDEVICES], @64; subDeviceId @136, the
	 * one-hot bit index is normally 0 but the X client-share channel
	 * carries 1). The GL client's kernel channels declare userdMem fb
	 * 0x18fe00 with userdOffset[0]=0x7fe00, so the service was
	 * probing/monitoring 0x18fe00 while the real control page
	 * (GPGet/GPPut) lives at 0x20fc00 - both the registered candidate
	 * and every FB observation were at the wrong offset, which is why
	 * the direct client's channels never resolved a USERD (CONT-37
	 * alloc/free retry loop). Index by the subdevice.
	 */
	/*
	 * CONT.404: read the aperture before the flags log so the logged
	 * /u value is the real one (it used to print 0 because the memcpy
	 * sat after the block).
	 */
	memcpy(&desc.userd_as, params + GSPRM_CHAN_USERD_MEM +
	       GSPRM_CHAN_MEM_APERTURE, 4);
	{
		u32 sd = 0;
		u64 uo = 0;
		u32 h_userd = 0;
		u32 flags = 0;
		bool userd_already_slotted;

		if (params_size >= 140)
			memcpy(&sd, params + 136, 4);
		/*
		 * CONT.402: subDeviceId is a one-hot bitmask
		 * (alloc_channel.h), so the userdOffset[] slot is its first
		 * set bit, not the raw value.
		 */
		sd = sd ? (u32)__builtin_ctz(sd) : 0;
		if (sd >= 8)
			sd = 0;
		if (params_size >= 32 + (sd + 1) * 4)
			memcpy(&h_userd, params + 32 + (u64)sd * 4, 4);
		if (params_size >= 64 + (sd + 1) * 8)
			memcpy(&uo, params + 64 + (u64)sd * 8, 8);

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
			(ctx->vgpu->is_gb10b && userd_wire_base != 0) ||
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
				    GSPRM_CHAN_USERD_OFFSET + (sd + 1) * 8 &&
			    params_size >=
				    GSPRM_CHAN_HUSERD_MEMORY +
				    (sd + 1) * 4) {
				memcpy(&h_userd,
				       params + GSPRM_CHAN_HUSERD_MEMORY +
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
	memcpy(&desc.notifier_pa, params + GSPRM_CHAN_NOTIFIER_MEM, 8);
	memcpy(&desc.notifier_as, params + GSPRM_CHAN_NOTIFIER_MEM +
	       GSPRM_CHAN_MEM_APERTURE, 4);

	/*
	 * CONT.404 diag: the registered block is not always the block the
	 * client writes - X's live GP_PUT was adopted by the shape scan at
	 * fb 0x910000 while the wire declared 0x190000 (+0x600), and the
	 * direct-GL channel's declared page stayed zero. Name the whole
	 * wire memory-descriptor set and peek the registered block's
	 * GP_GET/GP_PUT, so the next cycle separates "wire base is not the
	 * client's block" from "client never writes FB". Bounded.
	 */
	{
		static u32 md_log;
		u64 inst_b = 0, ramfc_b = 0;
		u32 inst_sz = 0, ramfc_sz = 0;
		u32 inst_as = 0, ramfc_as = 0;
		u32 g0 = 0, p0 = 0;

		if (md_log < 32) {
			md_log++;
			memcpy(&inst_b, params + GSPRM_CHAN_INSTANCE_MEM, 8);
			memcpy(&inst_sz, params + GSPRM_CHAN_INSTANCE_MEM + 8, 4);
			memcpy(&inst_as, params + GSPRM_CHAN_INSTANCE_MEM +
			       GSPRM_CHAN_MEM_APERTURE, 4);
			memcpy(&ramfc_b, params + 192, 8);
			memcpy(&ramfc_sz, params + 200, 4);
			memcpy(&ramfc_as, params + 192 +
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

		if (uo_log < 8 && params_size >= 80) {
			u64 uo0 = 0;
			u32 sd = 0;

			memcpy(&uo0, params + 64, 8);
			if (params_size >= 140)
				memcpy(&sd, params + 136, 4);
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
	gsp_phys_verbatim_on_chan_alloc(&desc);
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
	const u8 *p = elem + GSPRM_ELEM_HDR_SIZE +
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

	/* Full param dump for memory/channel classes and any class we have not
	 * classified yet (rate-limited). %phN is capped at 64 bytes per print,
	 * so chunk it. */
	if (gsp_sema_dbg && gsp_rm_alloc_interesting(class_id) &&
	    rm->alloc_param_dumps < 500) {
		u32 shown = min(params_size, (u32)384);
		u32 off;

		rm->alloc_param_dumps++;
		for (off = 0; off < shown; off += 64) {
			u32 n = min(shown - off, (u32)64);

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

			if (!gsp_sema_service_vaspace_alias(ctx->vgpu, dst_k,
							    src_k))
				gsp_sema_service_vaspace_alias(ctx->vgpu, dst_k,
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

	/* Channels: hand the progress service everything it needs to run the
	 * work submitted on this channel (GPFIFO ring + USERD). */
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
		u32 h_vaspace = 0;

		memcpy(&h_vaspace, params, 4);
		if (h_vaspace)
			gsp_rm_ctxshare_vas_note(ctx->vgpu, hc, ho, h_vaspace);
	}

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

	/* Echo the fixed alloc header + as many param bytes as are contiguous
	 * in the first queue element. */
	echo_len = min(params_size,
		       (u32)GSPRM_MAX_SINGLE_ELEM_DATA - GSPRM_ALLOC_HDR_SIZE);
	reply_len = GSPRM_ALLOC_HDR_SIZE + echo_len;

	reply = kmalloc(reply_len, GFP_KERNEL);
	if (!reply) {
		nv_vgpu_err(ctx->vgpu, "vgsp-rm: GSP_RM_ALLOC reply alloc failed");
		return;
	}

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

		if (class_id == 0x902du || class_id == 0xc5b5u ||
		    class_id == 0xc9b5u || class_id == 0xcab5u ||
		    class_id == 0xa140u || class_id == 0xcd40u ||
		    class_id == 0xc597u || class_id == 0xce97u ||
		    class_id == 0xc5c0u || class_id == 0xcec0u)
			verbatim_promoted = gsp_phys_verbatim_on_child_alloc(
				ctx->vgpu, hc, hp, ho, class_id,
				params, params_size);

		if (class_id == 0xc597u || class_id == 0xce97u) {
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

	if (gsp_rm_send(ctx, GSPRM_RPC_FUNC_GSP_RM_ALLOC, sequence, rpc_res,
			reply, reply_len))
		nv_vgpu_err(ctx->vgpu, "vgsp-rm: GSP_RM_ALLOC reply send failed");

	kfree(reply);
}

/* ============================================================
 * Missing RM_CONTROL handlers for 570.144 guest driver
 * ============================================================ */

static void gsp_rm_handle_memsys_l2_invalidate_evict(struct gsp_emu_context *ctx,
						     const u8 *req_params, u32 params_size,
						     u32 *out_status,
						     u8 *out_params, u32 *out_params_size)
{
	/* NV2080_CTRL_INTERNAL_MEMSYS_L2_INVALIDATE_EVICT (0x20800a6c)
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

		if (!rm->bar2_test_armed) {
			u64 off;

			for (off = 0; off + 0x1000ULL <= bar3_sz; off += 0x1000ULL) {
				if (*(const u32 *)(bar3 + off) == 0xabcdabcdU &&
				    *(const u32 *)(bar3 + off + 4) == 0xabcdabcdU) {
					u64 fb_off = (fb_sz >= 0x40000ULL) ?
						     (fb_sz - 0x40000ULL + 0xe000ULL) : 0;
					if (bctx->bar0_win_valid &&
					    bctx->bar0_win_target == 0 &&
					    ((u64)bctx->bar0_win_base << 16) + 0xe000ULL + 0x1000ULL <= fb_sz &&
					    bctx->bar0_win_base >= 0x7f00u)
						fb_off = ((u64)bctx->bar0_win_base << 16) + 0xe000ULL;
					if (fb_off + 0x1000ULL <= fb_sz) {
						memcpy(fb + fb_off, bar3 + off, 0x1000);
						memcpy(pramin + 0xe000ULL, bar3 + off, 0x1000);
						rm->bar2_test_bar3_off = off;
						rm->bar2_test_fb_off = fb_off;
						rm->bar2_test_armed = true;
						nv_vgpu_info(vgpu, "vgsp-rm: kbusVerifyBar2 pass1 BAR3+0x%llx -> FB+0x%llx (0xabcdabcd)",
							     off, fb_off);
					}
					break;
				}
			}
		} else {
			u64 b3 = rm->bar2_test_bar3_off;
			u64 fbo = rm->bar2_test_fb_off;

			if (b3 + 0x1000ULL <= bar3_sz && fbo + 0x1000ULL <= fb_sz) {
				if (*(const u32 *)(fb + fbo) == 0xabcdabddU) {
					memcpy(bar3 + b3, fb + fbo, 0x1000);
					nv_vgpu_info(vgpu, "vgsp-rm: kbusVerifyBar2 pass2 FB+0x%llx -> BAR3+0x%llx (0xabcdabdd)",
						     fbo, b3);
					rm->bar2_test_armed = false;
				} else if (*(const u32 *)(pramin + 0xe000ULL) == 0xabcdabddU) {
					memcpy(bar3 + b3, pramin + 0xe000ULL, 0x1000);
					nv_vgpu_info(vgpu, "vgsp-rm: kbusVerifyBar2 pass2 PRAMIN -> BAR3+0x%llx (0xabcdabdd)",
						     b3);
					rm->bar2_test_armed = false;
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
	/* NV2080_CTRL_INTERNAL_GR_GET_FECS_TRACE_HW_ENABLE (0x20800a38)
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
	/* struct NV2080_CTRL_INTERNAL_GR_FECS_TRACE_HW_ENABLE_PARAMS {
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
	/* NV0073_CTRL_CMD_SYSTEM_MAP_SHARED_DATA (0x730151)
	 * Input:  memDescInfo (base, size, alignment, addressSpace, cpuCacheAttrib), subDeviceInstance, bMap
	 * Output: none (just status)
	 * The guest maps/unmaps shared system memory.
	 * For vGPU, we acknowledge success - no actual mapping needed.
	 */
	struct {
		u64 base;
		u64 size;
		u64 alignment;
		u32 addressSpace;
		u32 cpuCacheAttrib;
		u32 subDeviceInstance;
		u8  bMap;
	} __attribute__((packed)) *in = (void *)req_params;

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
module_param_named(gsp_rm_binapi07_fwd, gsp_rm_binapi07_fwd_param, bool, 0644);
MODULE_PARM_DESC(gsp_rm_binapi07_fwd,
	"Forward only the guest GL core's BINAPI 0x20810107 query to the live GSP session (default 0; diagnostic/experiment)");

/*
 * SESSION 153-CONTINUED-17: reply word (little-endian u16) for BINAPI
 * 0x20810107. The guest GL client reads reply byte[1] as a feature flag
 * (glcore+0xFC74E1: setne <ctx>+0x203 after cmpb $0x0,reply[1]) and the
 * flag gates method emission at glcore+0xB5B48B (see the control handler).
 * 0x0101 sets both bytes; 0x0100 sets byte[1] only. Default 0 = the
 * historical {0,0} reply.
 */
static uint gsp_rm_binapi07_rep = 0x0101;
module_param_named(binapi07_rep, gsp_rm_binapi07_rep, uint, 0644);
MODULE_PARM_DESC(binapi07_rep,
	"reply word (LE u16) for BINAPI cmd 0x20810107; the GL client reads byte[1] as a feature flag (default 0x0101; 0 = legacy disabled)");

/*
 * session 75: reply words for the client-pending control 0x2080a097 (the
 * libnvidia-eglcore engine-readiness poll). Runtime-tunable so one boot can
 * sweep reply variants: the client reads +0x204, +0x488 and +0x48c back
 * (file offsets 0xecd45f..0xecd475) before its engine loop re-issues the
 * control. Defaults: flag=1 (the request sets it to 0), the other words 0.
 */
static uint gsp_rm_a097_flag = 1;
module_param_named(wall2_a097_flag, gsp_rm_a097_flag, uint, 0644);
MODULE_PARM_DESC(wall2_a097_flag, "0x2080a097 reply word at params+0x204 (default 1)");
static uint gsp_rm_a097_v488;
module_param_named(wall2_a097_v488, gsp_rm_a097_v488, uint, 0644);
MODULE_PARM_DESC(wall2_a097_v488, "0x2080a097 reply word at params+0x488 (default 0)");
static uint gsp_rm_a097_v48c;
module_param_named(wall2_a097_v48c, gsp_rm_a097_v48c, uint, 0644);
MODULE_PARM_DESC(wall2_a097_v48c, "0x2080a097 reply word at params+0x48c (default 0)");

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
module_param_named(wall2_a097_count, gsp_rm_a097_count, uint, 0644);
MODULE_PARM_DESC(wall2_a097_count, "0x2080a097 reply count word at params+0 (0xffffffff = echo)");
static uint gsp_rm_a097_rec0 = ~0u, gsp_rm_a097_rec1 = ~0u;
static uint gsp_rm_a097_rec2 = ~0u, gsp_rm_a097_rec3 = ~0u;
static uint gsp_rm_a097_rec4 = ~0u, gsp_rm_a097_rec5 = ~0u;
static uint gsp_rm_a097_rec6 = ~0u, gsp_rm_a097_rec7 = ~0u;
module_param_named(wall2_a097_rec0, gsp_rm_a097_rec0, uint, 0644);
MODULE_PARM_DESC(wall2_a097_rec0, "0x2080a097 reply word at params+0x4 (0xffffffff = echo)");
module_param_named(wall2_a097_rec1, gsp_rm_a097_rec1, uint, 0644);
MODULE_PARM_DESC(wall2_a097_rec1, "0x2080a097 reply word at params+0x8 (0xffffffff = echo)");
module_param_named(wall2_a097_rec2, gsp_rm_a097_rec2, uint, 0644);
MODULE_PARM_DESC(wall2_a097_rec2, "0x2080a097 reply word at params+0xc (0xffffffff = echo)");
module_param_named(wall2_a097_rec3, gsp_rm_a097_rec3, uint, 0644);
MODULE_PARM_DESC(wall2_a097_rec3, "0x2080a097 reply word at params+0x10 (0xffffffff = echo)");
module_param_named(wall2_a097_rec4, gsp_rm_a097_rec4, uint, 0644);
MODULE_PARM_DESC(wall2_a097_rec4, "0x2080a097 reply word at params+0x14 (0xffffffff = echo)");
module_param_named(wall2_a097_rec5, gsp_rm_a097_rec5, uint, 0644);
MODULE_PARM_DESC(wall2_a097_rec5, "0x2080a097 reply word at params+0x18 (0xffffffff = echo)");
module_param_named(wall2_a097_rec6, gsp_rm_a097_rec6, uint, 0644);
MODULE_PARM_DESC(wall2_a097_rec6, "0x2080a097 reply word at params+0x1c (0xffffffff = echo)");
module_param_named(wall2_a097_rec7, gsp_rm_a097_rec7, uint, 0644);
MODULE_PARM_DESC(wall2_a097_rec7, "0x2080a097 reply word at params+0x20 (0xffffffff = echo)");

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
module_param_named(wall2_9096_lo, gsp_rm_9096_lo, uint, 0644);
MODULE_PARM_DESC(wall2_9096_lo, "0x90960106 reply firstIdx (default 0)");
module_param_named(wall2_9096_hi, gsp_rm_9096_hi, uint, 0644);
MODULE_PARM_DESC(wall2_9096_hi, "0x90960106 reply lastIdx (default 1)");
static uint gsp_rm_9096_ent_addr;	/* 0x90960107 entry +0x00 (u64) */
module_param_named(wall2_9096_ent_addr, gsp_rm_9096_ent_addr, uint, 0644);
MODULE_PARM_DESC(wall2_9096_ent_addr, "0x90960107 entry word at +0x00 (default 0)");
static uint gsp_rm_9096_ent_size = 0x80000000u;	/* entry +0x08 (u64) */
module_param_named(wall2_9096_ent_size, gsp_rm_9096_ent_size, uint, 0644);
MODULE_PARM_DESC(wall2_9096_ent_size, "0x90960107 entry word at +0x08 (default 0x80000000)");
static uint gsp_rm_9096_ent_type = 3;	/* entry +0x28 (u32) */
module_param_named(wall2_9096_ent_type, gsp_rm_9096_ent_type, uint, 0644);
MODULE_PARM_DESC(wall2_9096_ent_type, "0x90960107 entry word at +0x28 (default 3)");
static uint gsp_rm_9096_ent_flag = 1;	/* entry +0x30 (u8) */

module_param_named(wall2_9096_ent_flag, gsp_rm_9096_ent_flag, uint, 0644);
MODULE_PARM_DESC(wall2_9096_ent_flag, "0x90960107 entry flag byte at +0x30 (default 1)");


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
static bool gsp_rm_ctrl_forward(struct gsp_emu_context *ctx,
				const struct gsp_rm_control_req *req,
				const u8 *req_params, u8 *reply,
				u32 reply_data_len, u32 sequence)
{
	struct gsp_rm_emu *rm = ctx->rm_emu;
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
		/*
		 * EXPERIMENT (r519): the guest GL core allocates a BINAPI
		 * object (class 0x2081) and sends this 2-byte query during
		 * 3D-surface init; our {0,0} generic reply leaves the
		 * driver's feature flag clear and the EGL surface init tears
		 * down (EGL_BAD_ALLOC at eglMakeCurrent). The guest-side
		 * handles (hClient 0xc1d..., a 0xbeef object) have no backend
		 * counterpart: allocate a real BINAPI object (class 0x2081) on
		 * the live session once, then send the query to it. The first
		 * attempt (subdevice translation) came back NV_ERR_NOT_SUPPORTED
		 * (0x56) - the server dispatches the method by the OBJECT's
		 * class, so a subdevice cannot answer a BINAPI method. The
		 * reply is logged either way; an error falls back to the
		 * emulated generic success until the semantics are known.
		 * Gated by its own parameter so the P3 whitelist can stay off.
		 */
		if (!gsp_rm_binapi07_fwd_param)
			return false;
		guest_handles = true;
		break;
	default:
		return false;
	}

	/* The capture hands us only the first queue element, so a request that
	 * does not fit one element (paramsSize+24 <= GSPRM_MAX_SINGLE_ELEM_DATA)
	 * cannot be reassembled and stays emulated. */
	if (req->paramsSize > GSPRM_MAX_SINGLE_ELEM_DATA - GSP_RM_CTRL_HDR_SIZE)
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

	/* Translate the guest's emulated internal handles; any other handle
	 * domain stays emulated. */
	if (!guest_handles &&
	    (req->hClient != TU104_H_INTERNAL_CLIENT ||
	     (req->hObject != TU104_H_INTERNAL_DEVICE &&
	      req->hObject != TU104_H_INTERNAL_SUBDEVICE)))
		goto fallback;

	fwd_req = kmalloc(GSP_RM_CTRL_HDR_SIZE + req->paramsSize, GFP_KERNEL);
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
	memcpy(fwd_req, &fwd_hdr, GSP_RM_CTRL_HDR_SIZE);
	if (req->paramsSize)
		memcpy(fwd_req + GSP_RM_CTRL_HDR_SIZE, req_params,
		       req->paramsSize);

	ret = gsp_phys_backend_rpc(GSPRM_RPC_FUNC_GSP_RM_CONTROL, fwd_req,
				   GSP_RM_CTRL_HDR_SIZE + req->paramsSize,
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

		if (rsp && rsp_len >= GSP_RM_CTRL_HDR_SIZE) {
			memcpy(&st, (u8 *)rsp + 12, 4);
			memcpy(&ps, (u8 *)rsp + 16, 4);
			if (ps <= 8 && ps <= rsp_len - GSP_RM_CTRL_HDR_SIZE)
				memcpy(b, (u8 *)rsp + GSP_RM_CTRL_HDR_SIZE,
				       ps);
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
	if (!rsp || rsp_len < GSP_RM_CTRL_HDR_SIZE)
		goto fallback;
	memcpy(&out_status, (u8 *)rsp + 12, 4);
	memcpy(&out_params_size, (u8 *)rsp + 16, 4);
	if (out_status != 0 ||
	    out_params_size > rsp_len - GSP_RM_CTRL_HDR_SIZE ||
	    out_params_size > reply_data_len - GSP_RM_CTRL_HDR_SIZE)
		goto fallback;

	/* Build the guest reply exactly as the emulated handler does: the
	 * guest's own handles/cmd and the server's status/params. */
	memcpy(reply + 0, &req->hClient, 4);
	memcpy(reply + 4, &req->hObject, 4);
	memcpy(reply + 8, &req->cmd, 4);
	memcpy(reply + 12, &out_status, 4);
	memcpy(reply + 16, &out_params_size, 4);
	memcpy(reply + 20, &req->flags, 4);
	if (out_params_size)
		memcpy(reply + GSP_RM_CTRL_HDR_SIZE,
		       (u8 *)rsp + GSP_RM_CTRL_HDR_SIZE, out_params_size);
	kfree(rsp);
	kfree(snap);

	if (gsp_rm_send(ctx, GSPRM_RPC_FUNC_GSP_RM_CONTROL, sequence, 0,
			reply, GSP_RM_CTRL_HDR_SIZE + out_params_size)) {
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
		if (ctx->vgpu && ctx->vgpu->is_gb10b)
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
module_param_named(kgr_snap_ctxbuf_sanitize,
		   gsp_rm_kgr_snap_ctxbuf_sanitize, bool, 0644);
MODULE_PARM_DESC(kgr_snap_ctxbuf_sanitize,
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

	/* Never answer with more bytes than the guest asked for. */
	if (n > req_params_size)
		return false;

	/* r1784: never hand the guest the physical table's NV_U32_MAX
	 * "not supported" entries (4 GiB rounding at V_Init). */
	if (!gsp_rm_kgr_snap_sanitize_ctxbuf(ctx, cmd, out_params, n))
		return false;

	*out_params_size = n;
	nv_vgpu_info(ctx->vgpu,
		     "vgsp-rm: KGR cmd=0x%x served from the real-GSP snapshot (%u bytes)",
		     cmd, n);
	return true;
}


/* ============================================================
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
 * ============================================================ */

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

/* One virtual DVI-D head, 1920x1080@60 detailed timing + 1280x720 standard
 * timing.  Used only when the guest has no CustomEDID override; the X config
 * in this campaign sets CustomEDID because the A083 EDID reply carries a
 * client pointer this emulation cannot dereference. */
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

static u32 gsp_rm_vgpu_classlist_reply(u8 *rp, u32 params_size)
{
	u32 maxn = params_size >= 4 ? (params_size - 4) / 4 : 0;
	u32 n = min_t(u32, (u32)ARRAY_SIZE(gsp_rm_vgpu_classlist), maxn);

	if (params_size < 4)
		return 0;
	memcpy(rp, &n, 4);
	if (n)
		memcpy(rp + 4, gsp_rm_vgpu_classlist, n * 4);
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
module_param_named(gsp_rm_log_ffff, gsp_rm_log_ffff_param, bool, 0644);
MODULE_PARM_DESC(gsp_rm_log_ffff,
	"Log every RM_CONTROL reply carrying a 0xFFFFFFFF word in its params (default 0, read-only)");

static bool gsp_rm_vgpu_ctrl_log = 1;
module_param_named(vgpu_ctrl_log, gsp_rm_vgpu_ctrl_log, bool, 0644);
MODULE_PARM_DESC(vgpu_ctrl_log,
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
	case 0x20800afeu: /* INTERNAL_INIT_USER_SHARED_DATA (guest DMA addr) */
	case 0x20800affu: /* INTERNAL_USER_SHARED_DATA_SET_DATA */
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

static void gsp_rm_gb10b_handle_rm_control(struct gsp_emu_context *ctx,
					   const u8 *elem, u32 sequence)
{
	/* 580.178.04 (GB10B) uses a 40-byte control header; 570.144 (GA102/GB202) uses 24 bytes. */
	const u32 hdr_sz = (ctx->vgpu && ctx->vgpu->is_gb10b) ? 40u : 24u;
	struct gsp_rm_emu *rm = ctx->rm_emu;
	const struct gsprm_rpc_header *rpc_hdr =
		(const struct gsprm_rpc_header *)(elem + GSPRM_ELEM_HDR_SIZE);
	const u8 *req_data = elem + GSPRM_ELEM_HDR_SIZE +
			     sizeof(struct gsprm_rpc_header);
	struct gsp_rm_control_req req;
	struct gsp_phys_backend_static_config *snap = NULL;
	u32 avail_params = 0;
	u32 copy_in;
	u8 *reply = NULL;
	u32 out_status = 0;
	u32 out_params_size = 0;
	bool forwarded = false;
	static u32 gb10b_ctrl_log;

	memcpy(&req, req_data, sizeof(req));
	if (rpc_hdr->length > sizeof(*rpc_hdr) + hdr_sz)
		avail_params = rpc_hdr->length - sizeof(*rpc_hdr) - hdr_sz;
	copy_in = min(req.paramsSize, avail_params);

	if (gb10b_ctrl_log < 128) {
		gb10b_ctrl_log++;
		nv_vgpu_info(ctx->vgpu,
			     "vgsp-gb10b-rm: CTRL #%u cmd=0x%08x hc=0x%x ho=0x%x ps=%u avail=%u flags=0x%x",
			     gb10b_ctrl_log, req.cmd, req.hClient, req.hObject,
			     req.paramsSize, avail_params, req.flags);
	}

	if (gsp_rm_gb10b_ctrl_should_forward(req.cmd,
					     ctx->vgpu && ctx->vgpu->is_gb10b) &&
	    req.paramsSize <= 65000u)
		snap = kmalloc(sizeof(*snap), GFP_KERNEL);

	if (snap &&
	    !gsp_phys_backend_static_get(snap) &&
	    snap->h_internal_client && snap->h_internal_device &&
	    snap->h_internal_subdevice) {
		u32 fwd_len = hdr_sz + req.paramsSize;
		u8 *fwd_req = kvzalloc(fwd_len, GFP_KERNEL);
		void *rsp = NULL;
		u32 rsp_len = 0;
		u32 cls = (req.cmd >> 16) & 0xffffu;
		u32 host_client = snap->h_internal_client;
		u32 host_obj = (cls == 0x2080u) ? snap->h_internal_subdevice :
			       (cls == 0x0080u) ? snap->h_internal_device :
						  snap->h_internal_client;
		int ret;

		if (fwd_req) {
			memcpy(fwd_req + 0, &host_client, 4);
			memcpy(fwd_req + 4, &host_obj, 4);
			memcpy(fwd_req + 8, &req.cmd, 4);
			memcpy(fwd_req + 16, &req.paramsSize, 4);
			memcpy(fwd_req + 20, &req.flags, 4);
			if (copy_in)
				memcpy(fwd_req + hdr_sz, req_data + hdr_sz, copy_in);
			ret = gsp_phys_backend_rpc(GSPRM_RPC_FUNC_GSP_RM_CONTROL,
						   fwd_req, fwd_len,
						   &rsp, &rsp_len, 2000);
			kvfree(fwd_req);
			if (!ret && rsp && rsp_len >= hdr_sz) {
				u32 rcmd = 0, st = 0, ps = 0;

				memcpy(&rcmd, (u8 *)rsp + 8, 4);
				memcpy(&st, (u8 *)rsp + 12, 4);
				memcpy(&ps, (u8 *)rsp + 16, 4);
				if (rcmd != req.cmd) {
					nv_vgpu_warn(ctx->vgpu,
						     "vgsp-gb10b-rm: CTRL FWD cmd mismatch req=0x%08x rsp=0x%08x; ignoring stale reply",
						     req.cmd, rcmd);
					st = 0x33u; /* trigger safe local fallback */
				}
				if (ps > rsp_len - hdr_sz)
					ps = rsp_len - hdr_sz;
				/*
				 * If a guest-client control failed with INVALID_OBJECT_HANDLE (0x33)
				 * or INVALID_CLIENT (0x23), its payload carries a guest-private handle
				 * unknown to host GSP-RM; fall back to local emulation (status=0).
				 */
				if ((st == 0x33u || st == 0x23u) &&
				    req.hClient != snap->h_internal_client) {
					nv_vgpu_info(ctx->vgpu,
						     "vgsp-gb10b-rm: CTRL FWD cmd=0x%08x guest hc=0x%x -> 0x%x; falling back to local OK",
						     req.cmd, req.hClient, st);
				} else {
					reply = kvzalloc(hdr_sz + ps, GFP_KERNEL);
					if (reply) {
						memcpy(reply + 0, &req.hClient, 4);
						memcpy(reply + 4, &req.hObject, 4);
						memcpy(reply + 8, &req.cmd, 4);
						memcpy(reply + 12, &st, 4);
						memcpy(reply + 16, &ps, 4);
						memcpy(reply + 20, &req.flags, 4);
						if (ps)
							memcpy(reply + hdr_sz,
							       (u8 *)rsp + hdr_sz, ps);
						/*
						 * Clamp PCI BAR1 info (0x20801803) to the guest's
						 * virtual BAR1 size (256 MiB) on discrete GA102/GB202
						 * hosts where ReBAR expands physical BAR1 to 24/32 GiB.
						 */
						if (req.cmd == 0x20801803u && st == 0 &&
						    ctx->vgpu && !ctx->vgpu->is_gb10b &&
						    ps >= 48u && ctx->vgpu->bars[1].size) {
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
								reply + hdr_sz, ps);
						out_status = st;
						out_params_size = ps;
						forwarded = true;
						/*
						 * Snoop engine non-stall interrupt vectors from
						 * INTERNAL_INTR_GET_KERNEL_TABLE (0x20800a5c) so
						 * verbatim completions can raise direct hardware
						 * non-stall IRQs (cudaEventBlockingSync wakeup).
						 */
						if (req.cmd == TU104_CTRL_INTERNAL_INTR_GET_KERNEL_TABLE &&
						    st == 0 && ps >= 4u) {
							u32 tlen = 0, ti;
							const u8 *tp = (const u8 *)rsp + hdr_sz;

							memcpy(&tlen, tp, 4);
							if (tlen > TU104_INTR_TABLE_MAX_SIZE)
								tlen = TU104_INTR_TABLE_MAX_SIZE;
							if (4u + tlen * sizeof(struct tu104_intr_table_entry) > ps)
								tlen = (ps - 4u) / sizeof(struct tu104_intr_table_entry);
							ctx->vgpu->nonstall_vec_gr0 = U32_MAX;
							ctx->vgpu->nonstall_vec_ce_any = U32_MAX;
							for (ti = 0; ti < ARRAY_SIZE(ctx->vgpu->nonstall_vec_ce); ti++)
								ctx->vgpu->nonstall_vec_ce[ti] = U32_MAX;
							for (ti = 0; ti < tlen; ti++) {
								struct tu104_intr_table_entry ent;

								memcpy(&ent, tp + 4u + ti * sizeof(ent), sizeof(ent));
								if (ent.vectorNonStall == 0xffffffffu ||
								    ent.vectorNonStall >= 512u)
									continue;
								if (ent.engineIdx == 84u) { /* MC_ENGINE_IDX_GR0 */
									ctx->vgpu->nonstall_vec_gr0 = ent.vectorNonStall;
								} else if (ent.engineIdx >= 15u && ent.engineIdx <= 34u) {
									/* MC_ENGINE_IDX_CE0..CE19 */
									u32 ci = ent.engineIdx - 15u;

									ctx->vgpu->nonstall_vec_ce[ci] = ent.vectorNonStall;
									if (ctx->vgpu->nonstall_vec_ce_any == U32_MAX)
										ctx->vgpu->nonstall_vec_ce_any = ent.vectorNonStall;
								}
							}
							nv_vgpu_info(ctx->vgpu,
								     "vgsp-gb10b-rm: INTR_GET_KERNEL_TABLE len=%u nonstall GR0=%u CE0=%u CE1=%u CE2=%u CE3=%u anyCE=%u",
								     tlen,
								     ctx->vgpu->nonstall_vec_gr0,
								     ctx->vgpu->nonstall_vec_ce[0],
								     ctx->vgpu->nonstall_vec_ce[1],
								     ctx->vgpu->nonstall_vec_ce[2],
								     ctx->vgpu->nonstall_vec_ce[3],
								     ctx->vgpu->nonstall_vec_ce_any);
						}
						if (gb10b_ctrl_log < 128)
							nv_vgpu_info(ctx->vgpu,
								     "vgsp-gb10b-rm: CTRL FWD cmd=0x%08x -> status=0x%x out=%u",
								     req.cmd, st, ps);
					}
				}
			}
			kfree(rsp);
		}
	}
	kfree(snap);

	if (!forwarded) {
		out_params_size = req.paramsSize;
		reply = kvzalloc(hdr_sz + out_params_size, GFP_KERNEL);
		if (!reply)
			return;
		memcpy(reply + 0, &req.hClient, 4);
		memcpy(reply + 4, &req.hObject, 4);
		memcpy(reply + 8, &req.cmd, 4);
		memcpy(reply + 12, &out_status, 4);
		memcpy(reply + 16, &out_params_size, 4);
		memcpy(reply + 20, &req.flags, 4);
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
			u32 fb_out_sz = out_params_size;

			gsp_rm_handle_fb_get_info_v2(ctx, req_data + hdr_sz, copy_in,
						     &out_status, reply + hdr_sz,
						     &fb_out_sz);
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
			reply[hdr_sz + 0] = gsp_rm_binapi07_rep & 0xffu;
			reply[hdr_sz + 1] = (gsp_rm_binapi07_rep >> 8) & 0xffu;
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

static void gsp_rm_handle_rm_control(struct gsp_emu_context *ctx,
				     const u8 *elem, u32 sequence)
{
	struct gsp_rm_emu *rm = ctx->rm_emu;
	const u8 *req_data = elem + GSPRM_ELEM_HDR_SIZE +
			     sizeof(struct gsprm_rpc_header);
	struct gsp_rm_control_req req;
	u32 reply_data_len;
	u8 *reply;
	u32 out_status = 0;
	u32 out_params_size = 0;
	u64 t0 = ktime_get_ns();
	bool beef;

	if (ctx->vgpu &&
	    (ctx->vgpu->is_gb10b ||
	     ctx->vgpu->arch == VGSP_ARCH_GA102 ||
	     ctx->vgpu->arch == VGSP_ARCH_GB202)) {
		gsp_rm_gb10b_handle_rm_control(ctx, elem, sequence);
		return;
	}

	memcpy(&req, req_data, GSP_RM_CTRL_HDR_SIZE);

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

	/* Allocate reply: control header + max possible params */
	reply_data_len = GSP_RM_CTRL_HDR_SIZE + max(req.paramsSize, (u32)4096);
	reply = kzalloc(reply_data_len, GFP_KERNEL);
	if (!reply) {
		nv_vgpu_err(ctx->vgpu, "vgsp-rm: RM_CONTROL reply alloc failed");
		return;
	}

	/*
	 * P3: when enabled, forward a whitelist of read-only queries to the
	 * live backend. The helper builds and sends the reply itself; a false
	 * return means nothing was sent and the emulated switch below runs
	 * byte-identically to the parameter-off path.
	 */
	if ((gsp_phys_ctrl_forward_enabled() || gsp_rm_binapi07_fwd_param) &&
	    gsp_rm_ctrl_forward(ctx, &req, req_data + GSP_RM_CTRL_HDR_SIZE,
				reply, reply_data_len, sequence)) {
		kfree(reply);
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
				  reply + GSP_RM_CTRL_HDR_SIZE,
				  reply_data_len - GSP_RM_CTRL_HDR_SIZE,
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
		if (gsp_disp_engine_vgpu_enabled()) {
			u8 *rp = reply + GSP_RM_CTRL_HDR_SIZE;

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
		u8 *rp = reply + GSP_RM_CTRL_HDR_SIZE;

		memset(&p, 0, sizeof(p));
		if (gsp_disp_engine_vgpu_enabled()) {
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
		u8 *rp = reply + GSP_RM_CTRL_HDR_SIZE;

		if (gsp_disp_engine_vgpu_enabled() && req.paramsSize >= 1) {
			/*
			 * reply[0] = nvIsVgpu().  The X driver reads the
			 * first byte of this reply (nvInitDispHalVirtual ->
			 * SetGridLicenseSupportInfo); the license feature
			 * count it parses at reply[0x84] stays zero, so no
			 * signed license blob is required.
			 */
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
		u8 *rp = reply + GSP_RM_CTRL_HDR_SIZE;

		if (gsp_disp_engine_vgpu_enabled() && req.paramsSize >= 4) {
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
		u8 *rp = reply + GSP_RM_CTRL_HDR_SIZE;
		u32 n = 0;

		if (gsp_disp_engine_vgpu_enabled())
			n = gsp_rm_vgpu_classlist_reply(rp, req.paramsSize);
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
		u8 *rp = reply + GSP_RM_CTRL_HDR_SIZE;
		u32 mode = 0;

		if (gsp_disp_engine_vgpu_enabled()) {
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
		u8 *rp = reply + GSP_RM_CTRL_HDR_SIZE;
		u32 heads[2] = { 1, 1 };

		if (gsp_disp_engine_vgpu_enabled())
			memcpy(rp, heads, min_t(u32, req.paramsSize,
						sizeof(heads)));
		out_status = 0;
		out_params_size = req.paramsSize;
		break;
	}

	case GSPRM_VGPU_CTRL_GET_MAX_RESOLUTION: {
		u8 *rp = reply + GSP_RM_CTRL_HDR_SIZE;
		const u8 *pp = req_data + GSP_RM_CTRL_HDR_SIZE;
		u32 r[3] = { 0, GSPRM_VGPU_MAX_H_RES, GSPRM_VGPU_MAX_V_RES };

		if (gsp_disp_engine_vgpu_enabled()) {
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
		u8 *rp = reply + GSP_RM_CTRL_HDR_SIZE;
		const u8 *pp = req_data + GSP_RM_CTRL_HDR_SIZE;
		u64 p_edid = 0;
		u32 edid_size = 0;

		if (req.paramsSize)
			memcpy(rp, pp, req.paramsSize);
		if (req.paramsSize >= 12) {
			memcpy(&p_edid, pp, 8);
			memcpy(&edid_size, pp + 8, 4);
		}
		if (gsp_disp_engine_vgpu_enabled()) {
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
		u8 *rp = reply + GSP_RM_CTRL_HDR_SIZE;
		u32 v = 1;

		if (gsp_disp_engine_vgpu_enabled() && req.paramsSize >= 4)
			memcpy(rp, &v, 4);
		out_status = 0;
		out_params_size = req.paramsSize;
		break;
	}

	case GSPRM_VGPU_CTRL_GET_MAX_PIXELS: {
		u8 *rp = reply + GSP_RM_CTRL_HDR_SIZE;
		u64 mp = GSPRM_VGPU_MAX_PIXELS;

		if (gsp_disp_engine_vgpu_enabled() && req.paramsSize >= 8)
			memcpy(rp, &mp, 8);
		out_status = 0;
		out_params_size = req.paramsSize;
		break;
	}

	case GSPRM_VGPU_CTRL_VGPU_GET_CONFIG: {
		u8 *rp = reply + GSP_RM_CTRL_HDR_SIZE;

		/* All caps off: no PCIe blit, no SRIOV, no UVM features. */
		if (gsp_disp_engine_vgpu_enabled() && req.paramsSize)
			memset(rp, 0, req.paramsSize);
		nv_vgpu_info(ctx->vgpu,
			     "vgsp-rm: VGPU_GET_CONFIG -> zero caps (params=%u)",
			     req.paramsSize);
		out_status = 0;
		out_params_size = req.paramsSize;
		break;
	}

	case GSPRM_VGPU_CTRL_SET_SURFACE: {
		gsp_rm_handle_vgpu_surface(ctx, &req,
					   req_data + GSP_RM_CTRL_HDR_SIZE,
					   reply + GSP_RM_CTRL_HDR_SIZE,
					   &out_status, &out_params_size);
		break;
	}

	case GSPRM_VGPU_CTRL_CLEANUP_SURFACE: {
		const u8 *pp = req_data + GSP_RM_CTRL_HDR_SIZE;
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
			req_data + GSP_RM_CTRL_HDR_SIZE,
			&out_status,
			reply + GSP_RM_CTRL_HDR_SIZE, &out_params_size);
		break;

	case 0x90f10106: /* NV90F1_CTRL_CMD_VASPACE_COPY_SERVER_RESERVED_PDES */
		gsp_rm_handle_copy_server_pdes(ctx, req.hClient, req.hObject,
					       req_data + GSP_RM_CTRL_HDR_SIZE,
					       req.paramsSize);
		out_status = 0;
		out_params_size = 0;
		break;

	case 0x00801813u: /* NV0080_CTRL_CMD_DMA_SET_PAGE_DIRECTORY */
		if (req.paramsSize >= 20) {
			const u8 *pp = req_data + GSP_RM_CTRL_HDR_SIZE;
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
			vas_key = (ctx->vgpu && ctx->vgpu->is_wddm_guest &&
				   req.hClient && hvas && hvas != 0xff000870u) ?
				(req.hClient ^ hvas) : hvas;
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
		out_status = 0;
		out_params_size = req.paramsSize;
		break;

	case 0x00801814u: /* NV0080_CTRL_CMD_DMA_UNSET_PAGE_DIRECTORY */
		if (req.paramsSize >= 4) {
			const u8 *pp = req_data + GSP_RM_CTRL_HDR_SIZE;
			u32 hvas = 0, vas_key;

			memcpy(&hvas, pp + 0, 4);
			if (!hvas && ctx->vgpu && ctx->vgpu->is_wddm_guest)
				hvas = 0xff000850u;
			vas_key = (ctx->vgpu && ctx->vgpu->is_wddm_guest &&
				   req.hClient && hvas && hvas != 0xff000870u) ?
				(req.hClient ^ hvas) : hvas;
			nv_vgpu_info(ctx->vgpu,
				     "vgsp-rm: DMA_UNSET_PAGE_DIRECTORY hc=0x%x hVas=0x%x key=0x%x",
				     req.hClient, hvas, vas_key);
			if (vas_key && vas_key != 0xcu &&
			    vas_key != 0xff000870u &&
			    !(ctx->vgpu && ctx->vgpu->is_wddm_guest)) {
				gsp_sema_service_vaspace_del(ctx->vgpu, vas_key);
				gsp_phys_verbatim_vas_unset(ctx->vgpu,
							    req.hClient,
							    vas_key);
			}
		}
		out_status = 0;
		out_params_size = req.paramsSize;
		break;

	case GSPRM_CTRL_PROMOTE_FAULT_METHOD_BUFFERS:
		gsp_rm_handle_promote_fault_method_buffers(
			ctx, &req, req_data + GSP_RM_CTRL_HDR_SIZE,
			req.paramsSize);
		out_status = 0;
		out_params_size = req.paramsSize;
		break;

	case TU104_CTRL_INTERNAL_INTR_GET_KERNEL_TABLE:
		gsp_rm_handle_intr_kernel_table(ctx, sequence,
			&out_status,
			reply + GSP_RM_CTRL_HDR_SIZE, &out_params_size);
		break;

	case TU104_CTRL_GPU_GET_CONSTRUCTED_FALCON_INFO:
		gsp_rm_handle_constructed_falcon_info(ctx, sequence,
			&out_status,
			reply + GSP_RM_CTRL_HDR_SIZE, &out_params_size);
		break;

	case TU104_CTRL_INTERNAL_GET_DEVICE_INFO_TABLE:
		gsp_rm_handle_internal_device_table(ctx, sequence,
			&out_status,
			reply + GSP_RM_CTRL_HDR_SIZE, &out_params_size);
		break;

	case 0x20800a41: /* INTERNAL_GPU_GET_USER_REGISTER_ACCESS_MAP */
		gsp_rm_handle_user_register_access_map(ctx, sequence,
			&out_status,
			reply + GSP_RM_CTRL_HDR_SIZE, &out_params_size);
		break;

	case TU104_CTRL_INTERNAL_FIFO_GET_NUM_CHANNELS:
		gsp_rm_handle_fifo_get_num_channels(ctx, sequence,
			&out_status,
			reply + GSP_RM_CTRL_HDR_SIZE, &out_params_size);
		break;

	case TU104_CTRL_BUS_GET_PCI_BAR_INFO:
		gsp_rm_handle_bus_get_pci_bar_info(ctx, sequence,
			&out_status,
			reply + GSP_RM_CTRL_HDR_SIZE, &out_params_size);
		break;

	case TU104_CTRL_CLK_DOMAIN_MASK:
	case TU104_CTRL_CLK_DOMAIN_DATA:
	case TU104_CTRL_CLK_DOMAIN_SEL:
		gsp_rm_handle_clk_domain_info(ctx, req.cmd, req.paramsSize,
			&out_status,
			reply + GSP_RM_CTRL_HDR_SIZE, &out_params_size);
		break;

	case TU104_CTRL_INTERNAL_DISPLAY_GET_STATIC_INFO:
		gsp_rm_handle_display_get_static_info(ctx, sequence,
			&out_status,
			reply + GSP_RM_CTRL_HDR_SIZE, &out_params_size);
		break;

	case TU104_CTRL_INTERNAL_DISPLAY_GET_IP_VERSION:
		gsp_rm_handle_display_get_ip_version(ctx, sequence,
			&out_status,
			reply + GSP_RM_CTRL_HDR_SIZE, &out_params_size);
		break;

	case 0xc3700104: /* NVC370_CTRL_CMD_GET_CHANNEL_INFO */
		gsp_rm_handle_display_channel_info(ctx,
			req_data + GSP_RM_CTRL_HDR_SIZE, req.paramsSize,
			&out_status,
			reply + GSP_RM_CTRL_HDR_SIZE, &out_params_size);
		break;

	case 0x20800a5d: /* NV2080_CTRL_CMD_INTERNAL_DISPLAY_GET_ACTIVE_DISPLAY_DEVICES */
		gsp_rm_handle_display_active_devices(ctx,
			&out_status,
			reply + GSP_RM_CTRL_HDR_SIZE, &out_params_size);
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
		const u8 *pp = req_data + GSP_RM_CTRL_HDR_SIZE;
		u8 *rp = reply + GSP_RM_CTRL_HDR_SIZE;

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
		    req.paramsSize + GSP_RM_CTRL_HDR_SIZE <=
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
		const u8 *pp = req_data + GSP_RM_CTRL_HDR_SIZE;
		u8 *rp = reply + GSP_RM_CTRL_HDR_SIZE;

		pr_info("rm-ctl: display write inst mem size=%u pa=0x%llx space=%u\n",
			req.paramsSize,
			req.paramsSize >= 16 ? *(const u64 *)(pp + 0) : 0,
			req.paramsSize >= 24 ? *(const u32 *)(pp + 16) : 0);
		if (req.paramsSize >= 24 &&
		    req.paramsSize + GSP_RM_CTRL_HDR_SIZE <=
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
			req_data + GSP_RM_CTRL_HDR_SIZE, req.paramsSize,
			&out_status,
			reply + GSP_RM_CTRL_HDR_SIZE, &out_params_size);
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
			req_data + GSP_RM_CTRL_HDR_SIZE,
			&out_status,
			reply + GSP_RM_CTRL_HDR_SIZE, &out_params_size);
		break;

	case 0x730245:	/* NV0073_CTRL_CMD_SPECIFIC_GET_EDID_V2 */
		gsp_rm_handle_display_get_edid(ctx, req.paramsSize,
			req_data + GSP_RM_CTRL_HDR_SIZE,
			&out_status,
			reply + GSP_RM_CTRL_HDR_SIZE, &out_params_size);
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
		u8 *rp = reply + GSP_RM_CTRL_HDR_SIZE;
		const u8 *pp = req_data + GSP_RM_CTRL_HDR_SIZE;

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
		u8 *pp = reply + GSP_RM_CTRL_HDR_SIZE;
		u32 max_slots = 2u;
		u32 slot_stride = 0x200000u; /* 2 MiB per GfxP slot */
		u64 ctrl_sz = 0x1000ULL, ctrl_align = 0x1000ULL;
		u64 pool_sz, pool_align = 0x10000ULL;

		if (req.paramsSize >= 4)
			memcpy(&max_slots, req_data + GSP_RM_CTRL_HDR_SIZE, 4);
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
		u8 *pp = reply + GSP_RM_CTRL_HDR_SIZE;
		u32 copy_len = min_t(u32, req.paramsSize, 1928u);
		u16 nq = 0, qi;

		if (copy_len > 0)
			memcpy(pp, req_data + GSP_RM_CTRL_HDR_SIZE, copy_len);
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
		u8 *pp = reply + GSP_RM_CTRL_HDR_SIZE;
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
		u8 *pp = reply + GSP_RM_CTRL_HDR_SIZE;
		u32 copy_len = min_t(u32, req.paramsSize, 12u);
		u32 gp_ent = 64u, pb_ent = 64u;

		if (copy_len > 0)
			memcpy(pp, req_data + GSP_RM_CTRL_HDR_SIZE, copy_len);
		if (copy_len >= 12u) {
			memcpy(pp + 4, &gp_ent, 4);
			memcpy(pp + 8, &pb_ent, 4);
		}
		out_params_size = copy_len;
		out_status = 0;
		break;
	}

	case 0x20802a0fu: { /* NV2080_CTRL_CMD_INTERNAL_CE_GET_PCE_CONFIG_FOR_LCE_TYPE */
		u8 *pp = reply + GSP_RM_CTRL_HDR_SIZE;
		u32 copy_len = min_t(u32, req.paramsSize, 32u);
		u32 num_pces = 5u, num_lces = 5u, pce_mask = 0x1fu, lce_mask = 0x1fu;

		if (copy_len > 0)
			memcpy(pp, req_data + GSP_RM_CTRL_HDR_SIZE, copy_len);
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
			reply + GSP_RM_CTRL_HDR_SIZE, &out_params_size);
		break;

	case TU104_CTRL_CE_GET_PHYSICAL_CAPS:
		gsp_rm_handle_ce_physical_caps(ctx,
			req_data + GSP_RM_CTRL_HDR_SIZE, req.paramsSize,
			&out_status,
			reply + GSP_RM_CTRL_HDR_SIZE, &out_params_size);
		break;

	case TU104_CTRL_CE_GET_CE_PCE_MASK:
		gsp_rm_handle_ce_pce_mask(ctx,
			req_data + GSP_RM_CTRL_HDR_SIZE, req.paramsSize,
			&out_status,
			reply + GSP_RM_CTRL_HDR_SIZE, &out_params_size);
		break;

	case TU104_CTRL_CE_GET_ALL_CAPS:
	case TU104_CTRL_CE_GET_ALL_PHYSICAL_CAPS:
		gsp_rm_handle_ce_all_caps(ctx,
			&out_status,
			reply + GSP_RM_CTRL_HDR_SIZE, &out_params_size);
		break;

	case TU104_CTRL_INTERNAL_GMMU_GET_STATIC_INFO:
		gsp_rm_handle_gmmu_get_static_info(ctx, sequence,
			&out_status,
			reply + GSP_RM_CTRL_HDR_SIZE, &out_params_size);
		break;

	case TU104_CTRL_INTERNAL_MEMSYS_GET_STATIC_CONFIG:
		if (gsp_rm_memsys_static_config)
			gsp_rm_handle_memsys_get_static_config(ctx,
				reply + GSP_RM_CTRL_HDR_SIZE,
				reply_data_len - GSP_RM_CTRL_HDR_SIZE,
				&out_status, &out_params_size);
		else {
			/* legacy path: generic zero reply */
			out_params_size = req.paramsSize;
			out_status = 0;
		}
		break;

	case TU104_CTRL_STATIC_KGR_GET_GLOBAL_SM_ORDER:
		gsp_rm_handle_kgr_get_global_sm_order(ctx, sequence,
			&out_status,
			reply + GSP_RM_CTRL_HDR_SIZE, &out_params_size);
		break;

	case TU104_CTRL_STATIC_KGR_GET_INFO:
		gsp_rm_handle_kgr_get_info(ctx, sequence,
			&out_status,
			reply + GSP_RM_CTRL_HDR_SIZE, &out_params_size);
		break;

	case TU104_CTRL_STATIC_KGR_GET_CONTEXT_BUFFERS_INFO:
		gsp_rm_handle_kgr_get_context_buffers_info(ctx, sequence,
			&out_status,
			reply + GSP_RM_CTRL_HDR_SIZE, &out_params_size);
		break;

	case TU104_CTRL_FB_GET_INFO_V2:
		gsp_rm_handle_fb_get_info_v2(ctx,
			req_data + GSP_RM_CTRL_HDR_SIZE, req.paramsSize,
			&out_status,
			reply + GSP_RM_CTRL_HDR_SIZE, &out_params_size);
		break;

	case TU104_CTRL_BUS_GET_INFO_V2:
		gsp_rm_handle_bus_get_info_v2(ctx,
			req_data + GSP_RM_CTRL_HDR_SIZE, req.paramsSize,
			&out_status,
			reply + GSP_RM_CTRL_HDR_SIZE, &out_params_size);
		break;

	case TU104_CTRL_STATIC_KGR_GET_FLOORSWEEPING_MASKS:
		gsp_rm_handle_kgr_get_floorsweeping_masks(ctx, sequence,
			&out_status,
			reply + GSP_RM_CTRL_HDR_SIZE, &out_params_size);
		break;

	case TU104_CTRL_INTERNAL_MEMSYS_L2_INVALIDATE_EVICT:
		gsp_rm_handle_memsys_l2_invalidate_evict(ctx,
			req_data + GSP_RM_CTRL_HDR_SIZE, req.paramsSize,
			&out_status, reply + GSP_RM_CTRL_HDR_SIZE, &out_params_size);
		break;

	case TU104_CTRL_INTERNAL_GR_GET_FECS_TRACE_HW_ENABLE:
		gsp_rm_handle_gr_get_fecs_trace_hw_enable(ctx, sequence,
			req_data + GSP_RM_CTRL_HDR_SIZE, req.paramsSize,
			&out_status, reply + GSP_RM_CTRL_HDR_SIZE, &out_params_size);
		break;

	case TU104_CTRL_SYSTEM_MAP_SHARED_DATA:
		gsp_rm_handle_system_map_shared_data(ctx, sequence,
			req_data + GSP_RM_CTRL_HDR_SIZE, req.paramsSize,
			&out_status, reply + GSP_RM_CTRL_HDR_SIZE, &out_params_size);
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
		const u8 *pp = req_data + GSP_RM_CTRL_HDR_SIZE;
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
		    req.paramsSize + GSP_RM_CTRL_HDR_SIZE <=
				GSPRM_MAX_SINGLE_ELEM_DATA) {
			u8 *rp = reply + GSP_RM_CTRL_HDR_SIZE;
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
			   * guest RAM during diagnosis. */
		u8 *rp = reply + GSP_RM_CTRL_HDR_SIZE;
		const u8 *pp = req_data + GSP_RM_CTRL_HDR_SIZE;

		if (req.paramsSize >= 8) {
			u64 phys_addr;

			memcpy(&phys_addr, pp, 8);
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
			   * applied. Defaults keep the completion-style flag. */
		u8 *rp = reply + GSP_RM_CTRL_HDR_SIZE;
		const u8 *pp = req_data + GSP_RM_CTRL_HDR_SIZE;

		if (req.paramsSize >= 0x490 &&
		    req.paramsSize + GSP_RM_CTRL_HDR_SIZE <=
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
		u8 *rp = reply + GSP_RM_CTRL_HDR_SIZE;
		const u8 *pp = req_data + GSP_RM_CTRL_HDR_SIZE;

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
		u8 *rp = reply + GSP_RM_CTRL_HDR_SIZE;
		const u8 *pp = req_data + GSP_RM_CTRL_HDR_SIZE;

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
		/* Unknown control command - return success with zeroed params.
		 * Do NOT echo the request: pure queries pass uninitialized
		 * stack structs as input (e.g. DISPLAY_GET_IP_VERSION), so an
		 * echo hands the driver its own stack garbage as the answer. */
		if (gsp_sema_dbg)
			nv_vgpu_info(ctx->vgpu, "vgsp-rm: RM_CONTROL unknown cmd=0x%x -> generic SUCCESS",
				     req.cmd);
		/* Dump small request params so mapping/alloc controls that
		 * carry PAs can be identified (rate-limited). */
		if (gsp_sema_dbg && req.paramsSize && req.paramsSize <= 96 &&
		    rm->ctrl_param_dumps < 400) {
			rm->ctrl_param_dumps++;
			nv_vgpu_info(ctx->vgpu,
				     "vgsp-rm:   ctrl 0x%x params[0..%u]=%*phN",
				     req.cmd, req.paramsSize, req.paramsSize,
				     req_data + GSP_RM_CTRL_HDR_SIZE);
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
		 * 0x0100 = byte[1] only. Default 0 reproduces {0,0}.
		 */
		u8 *rp = reply + GSP_RM_CTRL_HDR_SIZE;
		const u8 *pp = req_data + GSP_RM_CTRL_HDR_SIZE;

		if (req.paramsSize >= 2 && req.paramsSize <= 16) {
			memcpy(rp, pp, req.paramsSize);
			rp[0] = gsp_rm_binapi07_rep & 0xff;
			rp[1] = (gsp_rm_binapi07_rep >> 8) & 0xff;
			out_params_size = req.paramsSize;
		} else {
			out_params_size = 0;
		}
		if (gsp_sema_dbg)
			nv_vgpu_info(ctx->vgpu,
				     "vgsp-rm: BINAPI 0x20810107 reply in=%u rep=0x%04x bytes=%02x %02x",
				     req.paramsSize, gsp_rm_binapi07_rep,
				     rp[0], rp[1]);
		out_status = 0;
		break;
	}

	case TU104_CTRL_I2C_TRANSACTION:
		/* I2C transactions have variable-length FINN-serialized
		 * params: an all-zero reply fails the driver's DeserializeUp
		 * and the calling ioctl never completes (nvidia-smi hang).
		 * Echo the request's serialized params (valid stream) and
		 * report NOT_SUPPORTED - headless vGPU has no DDC/I2C bus. */
		nv_vgpu_info(ctx->vgpu, "vgsp-rm: I2C_TRANSACTION -> NOT_SUPPORTED (echo)");
		out_status = 0x56; /* NV_ERR_NOT_SUPPORTED */
		out_params_size = req.paramsSize;
		if (req.paramsSize &&
		    req.paramsSize + GSP_RM_CTRL_HDR_SIZE <= GSPRM_MAX_SINGLE_ELEM_DATA)
			memcpy(reply + GSP_RM_CTRL_HDR_SIZE,
			       req_data + GSP_RM_CTRL_HDR_SIZE, req.paramsSize);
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
		u8 *rp = reply + GSP_RM_CTRL_HDR_SIZE;
		u32 off;

		for (off = 0; off + 4 <= out_params_size; off += 4) {
			u32 val;

			memcpy(&val, rp + off, sizeof(val));
			if (val != 0xffffffffu)
				continue;
			/* A second 0xffffffff word right after means an
			 * all-ones 64-bit value; report it as such. */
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
	/* Build the reply header */
	memcpy(reply + 0, &req.hClient, 4);
	memcpy(reply + 4, &req.hObject, 4);
	memcpy(reply + 8, &req.cmd, 4);
	memcpy(reply + 12, &out_status, 4);
	memcpy(reply + 16, &out_params_size, 4);
	memcpy(reply + 20, &req.flags, 4);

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
				   GSP_RM_CTRL_HDR_SIZE + out_params_size))
		nv_vgpu_err(ctx->vgpu, "vgsp-rm: RM_CONTROL reply send failed cmd=0x%x",
			    req.cmd);
	else
		rm->rpcs_replied++;

	kfree(reply);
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
		(const struct gsprm_rpc_header *)(elem + GSPRM_ELEM_HDR_SIZE);
	const u8 *req = elem + GSPRM_ELEM_HDR_SIZE + sizeof(*hdr);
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
		u32 dst_vas_key = (ctx->vgpu && ctx->vgpu->is_wddm_guest &&
				   hDstClient && hDstObject != 0xff000870u) ?
			(hDstClient ^ hDstObject) : hDstObject;
		u32 src_vas_key = (ctx->vgpu && ctx->vgpu->is_wddm_guest &&
				   hSrcClient && hSrcObject != 0xff000870u) ?
			(hSrcClient ^ hSrcObject) : hSrcObject;

		if (gsp_sema_service_vaspace_alias(ctx->vgpu, dst_vas_key,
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

	/* Small delay before the reply: same reply-matching race mitigation as
	 * FREE/UNLOADING. */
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
		(const struct gsprm_rpc_header *)(elem + GSPRM_ELEM_HDR_SIZE);
	const u8 *req = elem + GSPRM_ELEM_HDR_SIZE + sizeof(*hdr);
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
	/*
	 * Remove the dying channel from svc.chan[] BEFORE tearing down its
	 * verbatim host lane/VAS (which may sleep on host GSP-RM RPCs), so
	 * the software pump can never sweep or rebuild a dying verbatim channel.
	 */
	gsp_sema_service_channel_del_client(ctx->vgpu, hRoot, hObjOld);
	/*
	 * On GB10B (580 0FB), kernel CeUtils scrubber (hClient=0xc1e00008,
	 * hVas=0xc) and RC watchdog (hVas=0xcaf00000) free their temporary
	 * SHARED_MANAGEMENT handle right after COPY_SERVER_PDES while their
	 * channels continue using the underlying kernel PDB; keep those
	 * kernel PDBs in svc.vas[] until UNSET_PAGE_DIRECTORY / guest reset
	 * so svc_scrub_pass() resolves hsem_va/fin_va cleanly.
	 */
	if (hObjOld == hRoot && ctx->vgpu && ctx->vgpu->is_wddm_guest && hRoot)
		gsp_sema_service_vaspace_del(ctx->vgpu, hRoot ^ 0xff000850u);
	if (hObjOld != hRoot &&
	    !(hObjOld == 0xcu || hObjOld == 0xff000870u ||
	      (ctx->vgpu && ctx->vgpu->is_gb10b && hObjOld == 0xcaf00000u)))
		gsp_sema_service_vaspace_del(ctx->vgpu,
					     (hObjOld == 0xff000850u) ?
					     (hRoot ^ hObjOld) : hObjOld);
	gsp_phys_verbatim_on_free(ctx->vgpu, hRoot,
				  (ctx->vgpu && ctx->vgpu->is_wddm_guest &&
				   hObjOld == 0xff000850u && hRoot) ?
				  (hRoot ^ hObjOld) : hObjOld);
	gsp_rm_tsg_vas_retire(ctx->vgpu, hRoot, hObjOld);
	gsp_rm_ctxshare_vas_retire(ctx->vgpu, hRoot, hObjOld);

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

	/* CONT.406: if this is a GR object we noted at alloc time, name the
	 * class and the keep time. A ~0 ms keep means the alloc reply (or the
	 * client's params copy-out) was rejected; a longer keep means the
	 * client proceeded and cleaned up after a later step failed. */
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

	/* Small delay before FREE/UNLOADING replies: mitigates an intermittent
	 * driver-side reply-matching race in the cleanup path. */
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
	const u8 *p = elem + GSPRM_ELEM_HDR_SIZE +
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
		u32 vas_key = (ctx->vgpu && ctx->vgpu->is_wddm_guest &&
			       h_client && h_vas != 0xff000870u) ?
			(h_client ^ h_vas) : h_vas;

		memset(&desc, 0, sizeof(desc));
		desc.vgpu = ctx->vgpu;
		desc.h_vaspace = vas_key;
		desc.pdb = phys;
		desc.num_entries = num_entries;
		desc.b_vidmem = (flags & 0x3) == 0;
		/* CONT.400: RM's own SET_PAGE_DIRECTORY is authoritative. */
		desc.verified = true;
		gsp_sema_service_vaspace_add(&desc);
		gsp_phys_verbatim_vas_note(ctx->vgpu, h_client, vas_key, phys,
					   num_entries, desc.b_vidmem);

		/* Show the first entries of the directory: they are the ground
		 * truth for the walk. */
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
	const u8 *p = elem + GSPRM_ELEM_HDR_SIZE +
		      sizeof(struct gsprm_rpc_header);
	u32 h_client = 0, h_vas = 0, vas_key = 0;

	if (length >= 12) {
		memcpy(&h_client, p + 0, 4);
		memcpy(&h_vas, p + 8, 4);
	} else if (length >= 4) {
		memcpy(&h_vas, p, 4);
	}

	vas_key = (ctx->vgpu && ctx->vgpu->is_wddm_guest &&
		   h_client && h_vas && h_vas != 0xff000870u) ?
		(h_client ^ h_vas) : h_vas;

	nv_vgpu_info(ctx->vgpu,
		     "vgsp-rm: UNSET_PAGE_DIRECTORY hClient=0x%x hVASpace=0x%x key=0x%x len=%u",
		     h_client, h_vas, vas_key, length);
	if (vas_key && vas_key != 0xcu && vas_key != 0xff000870u) {
		gsp_sema_service_vaspace_del(ctx->vgpu, vas_key);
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
		if (gsp_disp_engine_vgpu_enabled())
			gsp_disp_engine_surface_set(ctx->vgpu, &s);
	} else {
		u32 head = 0;

		if (plen >= 4)
			memcpy(&head, p, 4);
		nv_vgpu_info(ctx->vgpu,
			     "vgsp-rm: VGPU CLEANUP_SURFACE head=%u plen=%u",
			     head, plen);
		if (gsp_disp_engine_vgpu_enabled())
			gsp_disp_engine_surface_cleanup(ctx->vgpu, head);
	}

	if (gsp_rm_send(ctx, hdr->function, sequence, 0, NULL, 0))
		nv_vgpu_err(ctx->vgpu, "vgsp-rm: %s reply send failed",
			    gsp_rm_rpc_name(hdr->function));
	else
		ctx->rm_emu->rpcs_replied++;
}

static void gsp_rm_handle_element(struct gsp_emu_context *ctx, const u8 *elem)
{
	struct gsp_rm_emu *rm = ctx->rm_emu;
	const struct gsprm_rpc_header *hdr =
		(const struct gsprm_rpc_header *)(elem + GSPRM_ELEM_HDR_SIZE);
	u32 function = hdr->function;
	u32 sequence = hdr->sequence;

	rm->rpcs_seen++;

	if (ctx->vgpu && ctx->vgpu->is_gb10b && rm->rpcs_seen <= 140) {
		u32 extra0 = 0, extra1 = 0, extra2 = 0;
		const u8 *pl = elem + GSPRM_ELEM_HDR_SIZE +
			       sizeof(struct gsprm_rpc_header);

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

	switch (function) {
	case GSPRM_RPC_FUNC_GSP_SET_SYSTEM_INFO:
	case GSPRM_RPC_FUNC_SET_REGISTRY:
		/* Async init RPCs - fire and forget, no reply expected.
		 * Guest was treating SUCCESS replies as "unexpected events". */
		nv_vgpu_info(ctx->vgpu, "vgsp-rm: async RPC %s(%u) seq=%u len=%u -> NO REPLY (fire-and-forget)",
			     gsp_rm_rpc_name(function), function, sequence,
			     hdr->length);
		/* Detect Windows WDDM early from GspSystemInfo.bTdrEventSupported
		 * (offset 909 in the 928-byte GspSystemInfo ABI) before
		 * FIFO_GET_DEVICE_INFO_TABLE is queried. */
		if (ctx->vgpu && !ctx->vgpu->is_gb10b &&
		    function == GSPRM_RPC_FUNC_GSP_SET_SYSTEM_INFO) {
			const u8 *pl = elem + GSPRM_ELEM_HDR_SIZE +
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
			const u8 *pl = elem + GSPRM_ELEM_HDR_SIZE +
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
					u32 noff = 0, val = 0;
					u8 typ = pl[8u + k * 16u + 4u];
					const char *nm;

					memcpy(&noff, pl + 8u + k * 16u, 4);
					memcpy(&val, pl + 8u + k * 16u + 8u, 4);
					nm = (noff < plen) ? (const char *)(pl + noff) : "?";
					nv_vgpu_info(ctx->vgpu,
						     "vgsp-gb10b-bootdump:   reg[%2u] typ=%u %.*s = 0x%x (%u)",
						     k, typ,
						     (int)strnlen(nm, plen - min_t(u32, noff, plen)),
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
		gsp_rm_handle_get_static_info(ctx, sequence);
		return;

	case GSPRM_RPC_FUNC_GSP_RM_ALLOC:
		gsp_rm_handle_rm_alloc(ctx, elem, sequence);
		gsp_phys_verbatim_note_pte_dirty();
		return;

	case GSPRM_RPC_FUNC_GSP_RM_CONTROL:
		gsp_rm_handle_rm_control(ctx, elem, sequence);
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
		/* UPDATE_BAR_PDE: guest updates BAR page directory entries.
		 * For vGPU, we just acknowledge success. */		nv_vgpu_info(ctx->vgpu, "vgsp-rm: RPC UPDATE_BAR_PDE(%u) seq=%u len=%u -> SUCCESS",
			     function, sequence, hdr->length);
		{
			const u8 *pl = (const u8 *)hdr + sizeof(*hdr);
			u32 n = min_t(u32, hdr->length, 64);
			char dump[256];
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
		/* Small delay before UNLOADING replies: mitigates an intermittent
		 * driver-side reply-matching race in the cleanup path. */
		udelay(2000);
		if (gsp_rm_send(ctx, function, sequence, 0, NULL, 0))
			nv_vgpu_err(ctx->vgpu, "vgsp-rm: UNLOADING reply send failed");
		else
			rm->rpcs_replied++;
		if (ctx->vgpu && ctx->vgpu->arch == VGSP_ARCH_GB202)
			gsp_emu_clear_boot_state(ctx, "GB202 UNLOADING_GUEST_DRIVER");
		return;

	default:
		/* Synchronous RPC: echo function+sequence with success so the
		 * driver's rpcRecvPoll completes. */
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
			u32 n = min_t(u32, hdr->length, 64);
			char dump[256];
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

	if (vgpu && vgpu->is_gb10b && rm->ptes &&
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
	bool handled = false;
	int ret;

	ret = gsp_rm_read_cmd_hdr(ctx, &tx);
	if (ret) {
		/* VM may be gone or device closed; stay quiet, retry later */
		return false;
	}

	/* A healthy driver ALWAYS has writePtr < msgCount. Anything else
	 * means the queue header is garbage (buffer freed on unload/crash
	 * without an observable GSP shutdown) - declare the emulated GSP
	 * dead so the next probe's WPR2-up check passes and it re-boots. */
	if (tx.writePtr >= rm->cmd_msgcount) {
		nv_vgpu_warn(ctx->vgpu, "vgsp-rm: insane cmd writePtr %u (msgCount=%u), GSP boot declared dead",
			     tx.writePtr, rm->cmd_msgcount);
		gsp_emu_clear_boot_state(ctx, "stale GSP-RM queue header");
		gsp_rm_emu_reset(ctx);
		return false;
	}

	if (rm->cmd_read == tx.writePtr)
		return false;

	/* Consume records until we catch up with the (wrapped) writePtr */
	while (rm->cmd_read != tx.writePtr) {
		u8 *elem;
		u64 elem_off = rm->cmd_off + rm->entry_off +
			       (u64)(rm->cmd_read % rm->cmd_msgcount) * GSPRM_QUEUE_ELEMENT_SIZE;
		u32 signature, elem_count;
		const struct gsprm_rpc_header *hdr;

		elem = kmalloc(GSPRM_QUEUE_ELEMENT_SIZE, GFP_KERNEL);
		if (!elem)
			return handled;
		ret = gsp_rm_read_buf(ctx, elem_off, elem, GSPRM_QUEUE_ELEMENT_SIZE);
		if (ret) {
			kfree(elem);
			return handled;
		}

		hdr = (const struct gsprm_rpc_header *)(elem + GSPRM_ELEM_HDR_SIZE);
		signature = hdr->signature;
		memcpy(&elem_count, elem + 0x28, 4);

		if (signature != GSPRM_RPC_SIGNATURE || elem_count == 0 ||
		    elem_count > rm->cmd_msgcount) {
			/* Garbage element: could be teardown (driver stopped
			 * writing valid elements after UNLOADING_GUEST_DRIVER/
			 * FREE sequence) or genuine queue death. Don't declare
			 * death here - stop polling quietly and let the
			 * Booter-unload kick (SEC2 CPUCTL) trigger the reset
			 * via gsp_emu_clear_boot_state. This allows the
			 * driver's cleanup frees to complete. */
			if (gsp_sema_dbg)
				pr_info_ratelimited("vgsp-rm: garbage element idx=%u sig=0x%x elemCount=%u fn=%u, stopping poll (teardown?)\n",
						    rm->cmd_read, signature, elem_count,
						    hdr->function);
			kfree(elem);
			return handled;
		}

		gsp_rm_handle_element(ctx, elem);
		kfree(elem);
		handled = true;

		/* consume the whole record (all its elements), wrapping
		 * at msgCount like the driver's own writePtr */
		rm->cmd_read = (rm->cmd_read + elem_count) % rm->cmd_msgcount;
	}

	/* Publish our command-queue read position into the status queue RX
	 * header (MSGQ_FLAGS_SWAP_RX: read pointers live in the peer's queue). */
	gsp_rm_write_buf(ctx, rm->stat_off + 0x20,
			 &rm->cmd_read, sizeof(rm->cmd_read));
	return handled;
}

/* ============================================================
 * Public interface
 * ============================================================ */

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
	gsp_sema_service_guest_reset();

	if (!rm->parsed)
		return;

	if (ctx->vgpu)
		gsp_sema_service_vgpu_cleanup(ctx->vgpu);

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
	rm->init_done_sent = false;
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

	ret = gsp_rm_link_status_queue(ctx);
	if (ret)
		return;

	rm->parsed = true;
	rm->active = true;
	rm->gb10b_carveout_queries = 0;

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

	/* Retry chain parsing if the first attempt at BOOTER_DONE failed
	 * (e.g. mailbox not yet visible). Boot stage 2 == BOOTER_DONE.
	 * Cadence matters: the guest's GspStatusQueueInit gives the link only
	 * 4 s, so retries are throttled just enough to keep a persistent
	 * failure from spamming dmesg (the failure log is ratelimited), not
	 * at 250 ms which burns a fifth of the guest's budget per attempt. */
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
