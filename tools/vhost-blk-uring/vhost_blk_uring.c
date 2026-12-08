/*
 * vhost_blk_uring.c - Zero-coroutine multi-queue io_uring vhost-user-blk daemon
 *
 * Eliminates QEMU's single-iothread coroutine block layer overhead for
 * high-IOPS random 4 KiB NVMe workloads (e.g. disk-resident Engram tables
 * inside KVM guests running with Open-IOV vgsp.ko).
 *
 * Zero external library dependencies: talks raw Linux io_uring syscalls via
 * <linux/io_uring.h> and standard vhost-user-blk over a UNIX domain socket.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <inttypes.h>
#include <linux/fs.h>
#include <linux/io_uring.h>
#include <linux/vhost.h>
#include <linux/virtio_blk.h>
#include <linux/virtio_config.h>
#include <linux/virtio_ring.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

/* ---- vhost-user protocol definitions ---- */
#define VHOST_USER_VERSION 0x1
#define VHOST_USER_VERSION_MASK 0x3
#define VHOST_USER_REPLY_MASK (1u << 2)
#define VHOST_USER_NEED_REPLY_MASK (1u << 3)
#define VHOST_USER_VRING_IDX_MASK 0xffu
#define VHOST_USER_VRING_NOFD_MASK (1ULL << 8)
#define VHOST_USER_F_PROTOCOL_FEATURES 30

#define VHOST_USER_PROTOCOL_F_MQ 0
#define VHOST_USER_PROTOCOL_F_REPLY_ACK 3
#define VHOST_USER_PROTOCOL_F_CONFIG 9

enum vhost_user_req {
	VHOST_USER_NONE = 0,
	VHOST_USER_GET_FEATURES = 1,
	VHOST_USER_SET_FEATURES = 2,
	VHOST_USER_SET_OWNER = 3,
	VHOST_USER_RESET_OWNER = 4,
	VHOST_USER_SET_MEM_TABLE = 5,
	VHOST_USER_SET_LOG_BASE = 6,
	VHOST_USER_SET_LOG_FD = 7,
	VHOST_USER_SET_VRING_NUM = 8,
	VHOST_USER_SET_VRING_ADDR = 9,
	VHOST_USER_SET_VRING_BASE = 10,
	VHOST_USER_GET_VRING_BASE = 11,
	VHOST_USER_SET_VRING_KICK = 12,
	VHOST_USER_SET_VRING_CALL = 13,
	VHOST_USER_SET_VRING_ERR = 14,
	VHOST_USER_GET_PROTOCOL_FEATURES = 15,
	VHOST_USER_SET_PROTOCOL_FEATURES = 16,
	VHOST_USER_GET_QUEUE_NUM = 17,
	VHOST_USER_SET_VRING_ENABLE = 18,
	VHOST_USER_GET_CONFIG = 24,
	VHOST_USER_SET_CONFIG = 25,
};

#define VHOST_MAX_MEM_REGIONS 32
#define VHOST_MAX_QUEUES 16
#define VHOST_MAX_IOVS 128
#define URING_ENTRIES 1024
#define MAX_INFLIGHT 512

struct __attribute__((packed)) vhost_user_hdr {
	uint32_t request;
	uint32_t flags;
	uint32_t size;
};

struct __attribute__((packed)) vhost_user_mem_region {
	uint64_t guest_phys_addr;
	uint64_t memory_size;
	uint64_t userspace_addr;
	uint64_t mmap_offset;
};

struct __attribute__((packed)) vhost_user_mem {
	uint32_t nregions;
	uint32_t padding;
	struct vhost_user_mem_region regions[VHOST_MAX_MEM_REGIONS];
};

struct __attribute__((packed)) vhost_user_config {
	uint32_t offset;
	uint32_t size;
	uint32_t flags;
	uint8_t region[256];
};

struct vhost_user_msg {
	struct vhost_user_hdr hdr;
	union {
		uint64_t u64;
		struct vhost_vring_state state;
		struct vhost_vring_addr addr;
		struct vhost_user_mem mem;
		struct vhost_user_config cfg;
		uint8_t raw[1024];
	} payload;
} __attribute__((packed));

struct mapped_region {
	uint64_t gpa;
	uint64_t size;
	uint64_t qva;
	uint64_t mmap_offset;
	void *mmap_base;
	size_t mmap_len;
	uint8_t *host_va; /* mmap_base + mmap_offset */
};

struct io_req {
	uint16_t head;
	uint16_t niov;
	uint32_t write_len; /* bytes written to guest (data + 1 status byte) */
	uint8_t *status_ptr;
	uint32_t expected_len;
	uint32_t req_type;
	struct iovec iov[VHOST_MAX_IOVS];
};

struct uring_ctx {
	int fd;
	void *sq_ptr;
	size_t sq_sz;
	void *cq_ptr;
	size_t cq_sz;
	struct io_uring_sqe *sqes;
	size_t sqes_sz;
	uint32_t *sq_head;
	uint32_t *sq_tail;
	uint32_t *sq_mask;
	uint32_t *sq_flags;
	uint32_t *sq_array;
	uint32_t *cq_head;
	uint32_t *cq_tail;
	uint32_t *cq_mask;
	struct io_uring_cqe *cqes;
	bool single_mmap;
};

struct blk_dev;

struct vq_state {
	struct blk_dev *dev;
	uint32_t idx;
	uint32_t size;
	uint16_t last_avail_idx;
	uint16_t last_used_idx;
	struct vring_desc *desc;
	struct vring_avail *avail;
	struct vring_used *used;
	int kick_fd;
	int call_fd;
	bool enabled;
	bool running;
	volatile bool stop;
	pthread_t thread;
	struct uring_ctx ur;
	struct io_req reqs[MAX_INFLIGHT];
	uint32_t free_stack[MAX_INFLIGHT];
	uint32_t free_top;
	uint32_t inflight;
	uint64_t ops_done;
};

struct blk_dev {
	const char *img_path;
	const char *sock_path;
	int fd_direct;
	int fd_buffered;
	uint64_t img_size;
	uint32_t num_queues;
	uint32_t poll_us;
	bool readonly;
	bool verbose;
	uint64_t features;
	uint64_t proto_features;
	uint32_t nregions;
	struct mapped_region regions[VHOST_MAX_MEM_REGIONS];
	struct vq_state vqs[VHOST_MAX_QUEUES];
};

static volatile sig_atomic_t g_quit = 0;

static void on_signal(int sig)
{
	(void)sig;
	g_quit = 1;
}

static inline uint64_t now_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

/* ---- Raw Linux io_uring helpers ---- */
static int sys_io_uring_setup(unsigned entries, struct io_uring_params *p)
{
	return (int)syscall(__NR_io_uring_setup, entries, p);
}

static int sys_io_uring_enter(int fd, unsigned to_submit, unsigned min_complete,
			      unsigned flags)
{
	return (int)syscall(__NR_io_uring_enter, fd, to_submit, min_complete,
			    flags, NULL, 0);
}

static int uring_init(struct uring_ctx *u, unsigned entries)
{
	struct io_uring_params p;
	memset(u, 0, sizeof(*u));
	u->fd = -1;

	memset(&p, 0, sizeof(p));
#ifdef IORING_SETUP_SINGLE_ISSUER
	/*
	 * Intentionally omit IORING_SETUP_COOP_TASKRUN so NVMe IRQ task_work
	 * posts CQEs directly into the shared CQ ring and the adaptive
	 * userspace busy-poll observes completions with zero syscalls.
	 */
	p.flags |= IORING_SETUP_SINGLE_ISSUER;
#endif
	u->fd = sys_io_uring_setup(entries, &p);
	if (u->fd < 0 && errno == EINVAL) {
		memset(&p, 0, sizeof(p));
		u->fd = sys_io_uring_setup(entries, &p);
	}
	if (u->fd < 0) {
		perror("io_uring_setup");
		return -1;
	}

	u->sq_sz = p.sq_off.array + p.sq_entries * sizeof(uint32_t);
	u->cq_sz = p.cq_off.cqes + p.cq_entries * sizeof(struct io_uring_cqe);
	if (p.features & IORING_FEAT_SINGLE_MMAP) {
		if (u->cq_sz > u->sq_sz)
			u->sq_sz = u->cq_sz;
		u->cq_sz = u->sq_sz;
		u->single_mmap = true;
	}

	u->sq_ptr = mmap(NULL, u->sq_sz, PROT_READ | PROT_WRITE,
			 MAP_SHARED | MAP_POPULATE, u->fd, IORING_OFF_SQ_RING);
	if (u->sq_ptr == MAP_FAILED) {
		perror("mmap sq_ring");
		close(u->fd);
		u->fd = -1;
		return -1;
	}
	if (u->single_mmap) {
		u->cq_ptr = u->sq_ptr;
	} else {
		u->cq_ptr = mmap(NULL, u->cq_sz, PROT_READ | PROT_WRITE,
				 MAP_SHARED | MAP_POPULATE, u->fd,
				 IORING_OFF_CQ_RING);
		if (u->cq_ptr == MAP_FAILED) {
			perror("mmap cq_ring");
			munmap(u->sq_ptr, u->sq_sz);
			close(u->fd);
			u->fd = -1;
			return -1;
		}
	}

	u->sqes_sz = p.sq_entries * sizeof(struct io_uring_sqe);
	u->sqes = mmap(NULL, u->sqes_sz, PROT_READ | PROT_WRITE,
		       MAP_SHARED | MAP_POPULATE, u->fd, IORING_OFF_SQES);
	if (u->sqes == MAP_FAILED) {
		perror("mmap sqes");
		if (!u->single_mmap)
			munmap(u->cq_ptr, u->cq_sz);
		munmap(u->sq_ptr, u->sq_sz);
		close(u->fd);
		u->fd = -1;
		return -1;
	}

	u->sq_head = (uint32_t *)((uint8_t *)u->sq_ptr + p.sq_off.head);
	u->sq_tail = (uint32_t *)((uint8_t *)u->sq_ptr + p.sq_off.tail);
	u->sq_mask = (uint32_t *)((uint8_t *)u->sq_ptr + p.sq_off.ring_mask);
	u->sq_flags = (uint32_t *)((uint8_t *)u->sq_ptr + p.sq_off.flags);
	u->sq_array = (uint32_t *)((uint8_t *)u->sq_ptr + p.sq_off.array);

	u->cq_head = (uint32_t *)((uint8_t *)u->cq_ptr + p.cq_off.head);
	u->cq_tail = (uint32_t *)((uint8_t *)u->cq_ptr + p.cq_off.tail);
	u->cq_mask = (uint32_t *)((uint8_t *)u->cq_ptr + p.cq_off.ring_mask);
	u->cqes = (struct io_uring_cqe *)((uint8_t *)u->cq_ptr + p.cq_off.cqes);

	for (uint32_t i = 0; i < p.sq_entries; i++)
		u->sq_array[i] = i;
	return 0;
}

static void uring_exit(struct uring_ctx *u)
{
	if (u->sqes && u->sqes != MAP_FAILED)
		munmap(u->sqes, u->sqes_sz);
	if (!u->single_mmap && u->cq_ptr && u->cq_ptr != MAP_FAILED)
		munmap(u->cq_ptr, u->cq_sz);
	if (u->sq_ptr && u->sq_ptr != MAP_FAILED)
		munmap(u->sq_ptr, u->sq_sz);
	if (u->fd >= 0)
		close(u->fd);
	memset(u, 0, sizeof(*u));
	u->fd = -1;
}

/* ---- Guest address translation ---- */
static inline void *gpa_to_va(const struct blk_dev *dev, uint64_t gpa,
			      uint64_t len)
{
	for (uint32_t i = 0; i < dev->nregions; i++) {
		const struct mapped_region *r = &dev->regions[i];
		if (gpa >= r->gpa && len <= r->size &&
		    (gpa - r->gpa) <= (r->size - len))
			return r->host_va + (gpa - r->gpa);
	}
	return NULL;
}

static void *qva_to_va(const struct blk_dev *dev, uint64_t qva)
{
	for (uint32_t i = 0; i < dev->nregions; i++) {
		const struct mapped_region *r = &dev->regions[i];
		if (qva >= r->qva && qva < r->qva + r->size)
			return r->host_va + (qva - r->qva);
	}
	return NULL;
}

/* ---- Virtqueue helpers ---- */
static inline uint16_t *vq_used_event_ptr(struct vq_state *q)
{
	return &q->avail->ring[q->size];
}

static inline uint16_t *vq_avail_event_ptr(struct vq_state *q)
{
	return (uint16_t *)&q->used->ring[q->size];
}

static inline void vq_push_used(struct vq_state *q, uint16_t head, uint32_t len)
{
	uint16_t slot = q->last_used_idx & (uint16_t)(q->size - 1u);
	q->used->ring[slot].id = head;
	q->used->ring[slot].len = len;
	q->last_used_idx++;
}

static inline void vq_commit_and_signal(struct vq_state *q, uint16_t old_used)
{
	uint16_t new_used = q->last_used_idx;
	bool notify = true;

	if (new_used == old_used)
		return;

	__atomic_store_n(&q->used->idx, new_used, __ATOMIC_RELEASE);
	__atomic_thread_fence(__ATOMIC_SEQ_CST);

	if (q->dev->features & (1ULL << VIRTIO_RING_F_EVENT_IDX)) {
		uint16_t event = __atomic_load_n(vq_used_event_ptr(q),
						 __ATOMIC_RELAXED);
		notify = (uint16_t)(new_used - event - 1u) <
			 (uint16_t)(new_used - old_used);
	} else {
		uint16_t flags = __atomic_load_n(&q->avail->flags,
						 __ATOMIC_RELAXED);
		notify = !(flags & VRING_AVAIL_F_NO_INTERRUPT);
	}

	if (notify && q->call_fd >= 0) {
		uint64_t val = 1;
		ssize_t r = write(q->call_fd, &val, sizeof(val));
		(void)r;
	}
}

static int vq_submit_one(struct vq_state *q, uint16_t head,
			 uint32_t *sq_tail_local, uint32_t *sq_queued,
			 bool *immediate_used)
{
	struct blk_dev *dev = q->dev;
	struct vring_desc *table = q->desc;
	uint32_t table_len = q->size;
	uint16_t idx = head;
	struct vring_desc *d;

	if (idx >= table_len)
		return -1;
	d = &table[idx];

	/* Support VIRTIO_RING_F_INDIRECT_DESC */
	if (d->flags & VRING_DESC_F_INDIRECT) {
		if (d->len < sizeof(struct vring_desc) ||
		    (d->len % sizeof(struct vring_desc)) != 0)
			return -1;
		table = (struct vring_desc *)gpa_to_va(dev, d->addr, d->len);
		if (!table)
			return -1;
		table_len = d->len / (uint32_t)sizeof(struct vring_desc);
		idx = 0;
		d = &table[0];
	}

	/* First descriptor must be the 16-byte virtio_blk_outhdr */
	if (d->len < sizeof(struct virtio_blk_outhdr) ||
	    !(d->flags & VRING_DESC_F_NEXT))
		return -1;
	struct virtio_blk_outhdr *hdr =
		(struct virtio_blk_outhdr *)gpa_to_va(dev, d->addr, d->len);
	if (!hdr)
		return -1;

	uint32_t type = hdr->type & ~VIRTIO_BLK_T_BARRIER;
	uint64_t sector = hdr->sector;

	/* Collect middle data descriptors and final 1-byte status descriptor */
	uint32_t slot = q->free_stack[--q->free_top];
	struct io_req *req = &q->reqs[slot];
	req->head = head;
	req->niov = 0;
	req->expected_len = 0;
	req->req_type = type;
	req->status_ptr = NULL;

	uint32_t steps = 0;
	while (d->flags & VRING_DESC_F_NEXT) {
		if (++steps > table_len) {
			q->free_stack[q->free_top++] = slot;
			return -1;
		}
		idx = d->next;
		if (idx >= table_len) {
			q->free_stack[q->free_top++] = slot;
			return -1;
		}
		d = &table[idx];
		void *va = gpa_to_va(dev, d->addr, d->len);
		if (!va) {
			q->free_stack[q->free_top++] = slot;
			return -1;
		}
		if (!(d->flags & VRING_DESC_F_NEXT)) {
			/* Final descriptor = 1-byte status */
			req->status_ptr = (uint8_t *)va;
			break;
		}
		if (req->niov >= VHOST_MAX_IOVS) {
			q->free_stack[q->free_top++] = slot;
			return -1;
		}
		req->iov[req->niov].iov_base = va;
		req->iov[req->niov].iov_len = d->len;
		req->expected_len += d->len;
		req->niov++;
	}

	if (!req->status_ptr) {
		q->free_stack[q->free_top++] = slot;
		return -1;
	}

	/* Handle trivial/non-data requests synchronously */
	if (type == VIRTIO_BLK_T_GET_ID) {
		static const char id_str[VIRTIO_BLK_ID_BYTES] =
			"vhost-blk-uring";
		uint32_t copied = 0;
		if (req->niov > 0) {
			size_t n = req->iov[0].iov_len < sizeof(id_str) ?
				   req->iov[0].iov_len : sizeof(id_str);
			memcpy(req->iov[0].iov_base, id_str, n);
			copied = (uint32_t)n;
		}
		*req->status_ptr = VIRTIO_BLK_S_OK;
		vq_push_used(q, head, copied + 1u);
		q->free_stack[q->free_top++] = slot;
		*immediate_used = true;
		return 0;
	}

	if (type == VIRTIO_BLK_T_FLUSH) {
		if (!dev->readonly)
			fdatasync(dev->fd_buffered);
		*req->status_ptr = VIRTIO_BLK_S_OK;
		vq_push_used(q, head, 1u);
		q->free_stack[q->free_top++] = slot;
		*immediate_used = true;
		return 0;
	}

	if ((type != VIRTIO_BLK_T_IN && type != VIRTIO_BLK_T_OUT) ||
	    (type == VIRTIO_BLK_T_OUT && dev->readonly) ||
	    req->niov == 0) {
		*req->status_ptr = (type == VIRTIO_BLK_T_OUT && dev->readonly) ?
				   VIRTIO_BLK_S_IOERR : VIRTIO_BLK_S_UNSUPP;
		vq_push_used(q, head, 1u);
		q->free_stack[q->free_top++] = slot;
		*immediate_used = true;
		return 0;
	}

	uint64_t off = sector * 512ULL;
	if (off > dev->img_size || req->expected_len > dev->img_size - off) {
		*req->status_ptr = VIRTIO_BLK_S_IOERR;
		vq_push_used(q, head, 1u);
		q->free_stack[q->free_top++] = slot;
		*immediate_used = true;
		return 0;
	}

	/*
	 * Choose O_DIRECT fd whenever offset, total length, and every iov
	 * base/length are 4096-byte aligned (99.99% of Engram & ext4 I/O).
	 * Fall back to buffered fd for rare unaligned UEFI/superblock probes.
	 */
	bool aligned = ((off & 4095ULL) == 0) &&
		       ((req->expected_len & 4095u) == 0);
	if (aligned) {
		for (uint16_t k = 0; k < req->niov; k++) {
			if ((((uintptr_t)req->iov[k].iov_base) & 4095u) != 0 ||
			    (req->iov[k].iov_len & 4095u) != 0) {
				aligned = false;
				break;
			}
		}
	}
	int use_fd = (aligned && dev->fd_direct >= 0) ?
		     dev->fd_direct : dev->fd_buffered;

	req->write_len = (type == VIRTIO_BLK_T_IN) ?
			 (req->expected_len + 1u) : 1u;

	struct uring_ctx *u = &q->ur;
	uint32_t sq_idx = (*sq_tail_local) & (*u->sq_mask);
	struct io_uring_sqe *sqe = &u->sqes[sq_idx];
	memset(sqe, 0, sizeof(*sqe));
	sqe->fd = use_fd;
	sqe->off = off;
	sqe->user_data = slot;
	if (req->niov == 1) {
		sqe->opcode = (type == VIRTIO_BLK_T_IN) ?
			      IORING_OP_READ : IORING_OP_WRITE;
		sqe->addr = (uint64_t)(uintptr_t)req->iov[0].iov_base;
		sqe->len = (uint32_t)req->iov[0].iov_len;
	} else {
		sqe->opcode = (type == VIRTIO_BLK_T_IN) ?
			      IORING_OP_READV : IORING_OP_WRITEV;
		sqe->addr = (uint64_t)(uintptr_t)req->iov;
		sqe->len = req->niov;
	}

	(*sq_tail_local)++;
	(*sq_queued)++;
	q->inflight++;
	return 0;
}

static void *vq_worker(void *arg)
{
	struct vq_state *q = (struct vq_state *)arg;
	struct blk_dev *dev = q->dev;
	struct uring_ctx *u = &q->ur;
	uint64_t poll_ns = (uint64_t)dev->poll_us * 1000ULL;
	uint64_t idle_poll_ns = poll_ns > 50000ULL ? 50000ULL : poll_ns;
	uint64_t last_active = 0;
	bool kicks_armed = true;

	if (uring_init(u, URING_ENTRIES) < 0)
		return NULL;

	q->free_top = MAX_INFLIGHT;
	for (uint32_t i = 0; i < MAX_INFLIGHT; i++)
		q->free_stack[i] = MAX_INFLIGHT - 1u - i;
	q->inflight = 0;
	q->last_used_idx = __atomic_load_n(&q->used->idx, __ATOMIC_ACQUIRE);

	uint32_t sq_tail_local = *u->sq_tail;

	while (!q->stop && !g_quit) {
		uint16_t old_used = q->last_used_idx;
		uint32_t sq_queued = 0;
		bool imm_used = false;
		bool did_work = false;

		/* 1. Drain newly available guest descriptors into io_uring SQEs */
		uint16_t avail_idx = __atomic_load_n(&q->avail->idx,
						     __ATOMIC_ACQUIRE);
		while (q->last_avail_idx != avail_idx && q->free_top > 0) {
			uint16_t head = q->avail->ring[q->last_avail_idx &
						       (uint16_t)(q->size - 1u)];
			q->last_avail_idx++;
			vq_submit_one(q, head, &sq_tail_local, &sq_queued,
				      &imm_used);
			did_work = true;
		}

		/* Submit immediately so NVMe starts work without waiting */
		if (sq_queued > 0) {
			__atomic_store_n(u->sq_tail, sq_tail_local,
					 __ATOMIC_RELEASE);
			int rc;
			do {
				rc = sys_io_uring_enter(u->fd, sq_queued, 0, 0);
			} while (rc < 0 && errno == EINTR);
		}

		/* 2. Reap all ready io_uring CQEs */
		uint32_t cq_head = *u->cq_head;
		uint32_t cq_tail = __atomic_load_n(u->cq_tail, __ATOMIC_ACQUIRE);
		uint32_t reaped = 0;
		while (cq_head != cq_tail) {
			struct io_uring_cqe *cqe =
				&u->cqes[cq_head & (*u->cq_mask)];
			uint32_t slot = (uint32_t)cqe->user_data;
			int32_t res = cqe->res;
			cq_head++;
			reaped++;

			struct io_req *req = &q->reqs[slot];
			if (res == (int32_t)req->expected_len) {
				*req->status_ptr = VIRTIO_BLK_S_OK;
				vq_push_used(q, req->head, req->write_len);
			} else {
				*req->status_ptr = VIRTIO_BLK_S_IOERR;
				vq_push_used(q, req->head, 1u);
			}
			q->free_stack[q->free_top++] = slot;
			q->inflight--;
			q->ops_done++;
		}
		if (reaped > 0) {
			__atomic_store_n(u->cq_head, cq_head, __ATOMIC_RELEASE);
			did_work = true;
		}

		/* 3. Publish used ring & notify guest if needed */
		if (reaped > 0 || imm_used)
			vq_commit_and_signal(q, old_used);

		if (did_work) {
			/* Suppress guest kick VMEXITS while actively polling */
			if (kicks_armed && poll_ns > 0) {
				if (dev->features &
				    (1ULL << VIRTIO_RING_F_EVENT_IDX)) {
					__atomic_store_n(vq_avail_event_ptr(q),
							 (uint16_t)(q->last_avail_idx - 1u),
							 __ATOMIC_RELEASE);
				} else {
					uint16_t fl = q->used->flags |
						      VRING_USED_F_NO_NOTIFY;
					__atomic_store_n(&q->used->flags, fl,
							 __ATOMIC_RELEASE);
				}
				kicks_armed = false;
			}
			last_active = now_ns();
			continue;
		}

		/*
		 * 4. Short adaptive busy-poll while requests are in flight or
		 *    within idle_poll_ns of the last I/O. Keeps NVMe pipelined
		 *    at full QD with zero eventfd/poll syscall overhead during
		 *    bursts, then drops to 0.0% CPU when idle.
		 */
		if (q->inflight > 0) {
			if (poll_ns && (now_ns() - last_active) < poll_ns) {
#if defined(__aarch64__)
				__asm__ __volatile__("yield" ::: "memory");
#elif defined(__x86_64__)
				__asm__ __volatile__("pause" ::: "memory");
#endif
				continue;
			}
			/* Arm kicks before blocking in poll() */
			if (!kicks_armed) {
				if (dev->features &
				    (1ULL << VIRTIO_RING_F_EVENT_IDX)) {
					__atomic_store_n(vq_avail_event_ptr(q),
							 q->last_avail_idx,
							 __ATOMIC_RELEASE);
				} else {
					uint16_t fl = q->used->flags &
						      ~VRING_USED_F_NO_NOTIFY;
					__atomic_store_n(&q->used->flags, fl,
							 __ATOMIC_RELEASE);
				}
				__atomic_thread_fence(__ATOMIC_SEQ_CST);
				kicks_armed = true;
				if (__atomic_load_n(&q->avail->idx,
						    __ATOMIC_ACQUIRE) !=
				    q->last_avail_idx)
					continue;
			}
			if (__atomic_load_n(u->cq_tail, __ATOMIC_ACQUIRE) !=
			    *u->cq_head)
				continue;
			struct pollfd pfds[2] = {
				{ .fd = u->fd, .events = POLLIN },
				{ .fd = q->kick_fd, .events = POLLIN },
			};
			poll(pfds, 2, 10);
			if (pfds[1].revents & POLLIN) {
				uint64_t v;
				ssize_t r = read(q->kick_fd, &v, sizeof(v));
				(void)r;
			}
			last_active = now_ns();
			continue;
		}

		if (idle_poll_ns && last_active &&
		    (now_ns() - last_active) < idle_poll_ns) {
#if defined(__aarch64__)
			__asm__ __volatile__("yield" ::: "memory");
#elif defined(__x86_64__)
			__asm__ __volatile__("pause" ::: "memory");
#endif
			continue;
		}

		/* 5. Fully idle: arm guest notifications and sleep in poll() */
		if (dev->features & (1ULL << VIRTIO_RING_F_EVENT_IDX)) {
			__atomic_store_n(vq_avail_event_ptr(q),
					 q->last_avail_idx, __ATOMIC_RELEASE);
		} else {
			uint16_t fl = q->used->flags & ~VRING_USED_F_NO_NOTIFY;
			__atomic_store_n(&q->used->flags, fl, __ATOMIC_RELEASE);
		}
		__atomic_thread_fence(__ATOMIC_SEQ_CST);
		kicks_armed = true;
		if (__atomic_load_n(&q->avail->idx, __ATOMIC_ACQUIRE) !=
		    q->last_avail_idx) {
			last_active = now_ns();
			continue;
		}

		struct pollfd pfd = { .fd = q->kick_fd, .events = POLLIN };
		int pr = poll(&pfd, 1, 50);
		if (pr > 0 && (pfd.revents & POLLIN)) {
			uint64_t v;
			ssize_t r = read(q->kick_fd, &v, sizeof(v));
			(void)r;
			last_active = now_ns();
		}
	}

	/* Drain any remaining inflight I/O before tearing down */
	while (q->inflight > 0) {
		sys_io_uring_enter(u->fd, 0, 1, IORING_ENTER_GETEVENTS);
		uint32_t cq_head = *u->cq_head;
		uint32_t cq_tail = __atomic_load_n(u->cq_tail, __ATOMIC_ACQUIRE);
		while (cq_head != cq_tail) {
			cq_head++;
			q->inflight--;
		}
		__atomic_store_n(u->cq_head, cq_head, __ATOMIC_RELEASE);
	}

	uring_exit(u);
	return NULL;
}

static void vq_stop(struct vq_state *q)
{
	if (!q->running)
		return;
	q->stop = true;
	if (q->kick_fd >= 0) {
		uint64_t one = 1;
		ssize_t r = write(q->kick_fd, &one, sizeof(one));
		(void)r;
	}
	pthread_join(q->thread, NULL);
	q->running = false;
	q->stop = false;
}

static void vq_maybe_start(struct vq_state *q)
{
	if (q->running || !q->enabled || !q->desc || !q->avail || !q->used ||
	    q->kick_fd < 0 || q->size == 0)
		return;
	q->stop = false;
	if (pthread_create(&q->thread, NULL, vq_worker, q) == 0) {
		q->running = true;
		if (q->dev->verbose)
			fprintf(stderr, "vhost-blk-uring: started vq %u (size=%u)\n",
				q->idx, q->size);
	}
}

static void stop_all_vqs(struct blk_dev *dev)
{
	for (uint32_t i = 0; i < dev->num_queues; i++)
		vq_stop(&dev->vqs[i]);
}

static void unmap_mem_regions(struct blk_dev *dev)
{
	stop_all_vqs(dev);
	for (uint32_t i = 0; i < dev->nregions; i++) {
		if (dev->regions[i].mmap_base &&
		    dev->regions[i].mmap_base != MAP_FAILED)
			munmap(dev->regions[i].mmap_base,
			       dev->regions[i].mmap_len);
	}
	dev->nregions = 0;
}

/* ---- Socket I/O with SCM_RIGHTS ---- */
static int recv_msg(int fd, struct vhost_user_msg *msg, int *fds, int *nfds)
{
	struct iovec iov = { .iov_base = &msg->hdr, .iov_len = sizeof(msg->hdr) };
	char cbuf[CMSG_SPACE(sizeof(int) * VHOST_MAX_MEM_REGIONS)];
	struct msghdr msgh;
	memset(&msgh, 0, sizeof(msgh));
	msgh.msg_iov = &iov;
	msgh.msg_iovlen = 1;
	msgh.msg_control = cbuf;
	msgh.msg_controllen = sizeof(cbuf);

	*nfds = 0;
	ssize_t n;
	do {
		n = recvmsg(fd, &msgh, 0);
	} while (n < 0 && errno == EINTR);
	if (n <= 0)
		return -1;
	if ((size_t)n != sizeof(msg->hdr))
		return -1;

	for (struct cmsghdr *cm = CMSG_FIRSTHDR(&msgh); cm;
	     cm = CMSG_NXTHDR(&msgh, cm)) {
		if (cm->cmsg_level == SOL_SOCKET &&
		    cm->cmsg_type == SCM_RIGHTS) {
			size_t len = cm->cmsg_len - CMSG_LEN(0);
			int cnt = (int)(len / sizeof(int));
			if (cnt > VHOST_MAX_MEM_REGIONS)
				cnt = VHOST_MAX_MEM_REGIONS;
			memcpy(fds, CMSG_DATA(cm), (size_t)cnt * sizeof(int));
			*nfds = cnt;
		}
	}

	if (msg->hdr.size > sizeof(msg->payload))
		return -1;
	size_t rem = msg->hdr.size;
	uint8_t *dst = (uint8_t *)&msg->payload;
	while (rem > 0) {
		ssize_t r = read(fd, dst, rem);
		if (r < 0 && errno == EINTR)
			continue;
		if (r <= 0)
			return -1;
		dst += r;
		rem -= (size_t)r;
	}
	return 0;
}

static int send_reply(int fd, const struct vhost_user_msg *reply)
{
	size_t total = sizeof(reply->hdr) + reply->hdr.size;
	const uint8_t *src = (const uint8_t *)reply;
	while (total > 0) {
		ssize_t w = write(fd, src, total);
		if (w < 0 && errno == EINTR)
			continue;
		if (w <= 0)
			return -1;
		src += w;
		total -= (size_t)w;
	}
	return 0;
}

static void handle_client(struct blk_dev *dev, int cfd)
{
	struct vhost_user_msg msg, rep;
	int fds[VHOST_MAX_MEM_REGIONS];
	int nfds = 0;

	/* Queue 0 is enabled by default unless MQ protocol feature resets it */
	for (uint32_t i = 0; i < dev->num_queues; i++) {
		dev->vqs[i].dev = dev;
		dev->vqs[i].idx = i;
		dev->vqs[i].kick_fd = -1;
		dev->vqs[i].call_fd = -1;
		dev->vqs[i].enabled = (i == 0);
	}

	while (!g_quit) {
		if (recv_msg(cfd, &msg, fds, &nfds) < 0)
			break;

		bool need_reply = !!(msg.hdr.flags & VHOST_USER_NEED_REPLY_MASK);
		bool replied = false;
		memset(&rep, 0, sizeof(rep));
		rep.hdr.request = msg.hdr.request;
		rep.hdr.flags = VHOST_USER_VERSION | VHOST_USER_REPLY_MASK;

		switch (msg.hdr.request) {
		case VHOST_USER_GET_FEATURES: {
			uint64_t f = (1ULL << VIRTIO_BLK_F_SIZE_MAX) |
				     (1ULL << VIRTIO_BLK_F_SEG_MAX) |
				     (1ULL << VIRTIO_BLK_F_BLK_SIZE) |
				     (1ULL << VIRTIO_BLK_F_MQ) |
				     (1ULL << VIRTIO_RING_F_INDIRECT_DESC) |
				     (1ULL << VIRTIO_RING_F_EVENT_IDX) |
				     (1ULL << VIRTIO_F_VERSION_1) |
				     (1ULL << VHOST_USER_F_PROTOCOL_FEATURES);
			if (dev->readonly)
				f |= (1ULL << VIRTIO_BLK_F_RO);
			rep.hdr.size = sizeof(rep.payload.u64);
			rep.payload.u64 = f;
			send_reply(cfd, &rep);
			replied = true;
			break;
		}
		case VHOST_USER_SET_FEATURES:
			dev->features = msg.payload.u64;
			break;
		case VHOST_USER_GET_PROTOCOL_FEATURES:
			rep.hdr.size = sizeof(rep.payload.u64);
			rep.payload.u64 = (1ULL << VHOST_USER_PROTOCOL_F_MQ) |
					  (1ULL << VHOST_USER_PROTOCOL_F_REPLY_ACK) |
					  (1ULL << VHOST_USER_PROTOCOL_F_CONFIG);
			send_reply(cfd, &rep);
			replied = true;
			break;
		case VHOST_USER_SET_PROTOCOL_FEATURES:
			dev->proto_features = msg.payload.u64;
			break;
		case VHOST_USER_GET_QUEUE_NUM:
			rep.hdr.size = sizeof(rep.payload.u64);
			rep.payload.u64 = dev->num_queues;
			send_reply(cfd, &rep);
			replied = true;
			break;
		case VHOST_USER_SET_OWNER:
			break;
		case VHOST_USER_RESET_OWNER:
			unmap_mem_regions(dev);
			break;
		case VHOST_USER_SET_MEM_TABLE: {
			unmap_mem_regions(dev);
			uint32_t nr = msg.payload.mem.nregions;
			if (nr > VHOST_MAX_MEM_REGIONS)
				nr = VHOST_MAX_MEM_REGIONS;
			for (uint32_t i = 0; i < nr && (int)i < nfds; i++) {
				struct vhost_user_mem_region *mr =
					&msg.payload.mem.regions[i];
				size_t len = (size_t)(mr->mmap_offset +
						      mr->memory_size);
				void *p = mmap(NULL, len,
					       PROT_READ | PROT_WRITE,
					       MAP_SHARED, fds[i], 0);
				close(fds[i]);
				if (p == MAP_FAILED) {
					perror("mmap guest mem region");
					continue;
				}
				struct mapped_region *r =
					&dev->regions[dev->nregions++];
				r->gpa = mr->guest_phys_addr;
				r->size = mr->memory_size;
				r->qva = mr->userspace_addr;
				r->mmap_offset = mr->mmap_offset;
				r->mmap_base = p;
				r->mmap_len = len;
				r->host_va = (uint8_t *)p + mr->mmap_offset;
			}
			for (int i = (int)nr; i < nfds; i++)
				close(fds[i]);
			nfds = 0;
			if (dev->verbose)
				fprintf(stderr, "vhost-blk-uring: mapped %u guest memory regions\n",
					dev->nregions);
			break;
		}
		case VHOST_USER_GET_CONFIG: {
			struct virtio_blk_config cfg;
			memset(&cfg, 0, sizeof(cfg));
			cfg.capacity = dev->img_size / 512ULL;
			cfg.size_max = 1048576u;
			cfg.seg_max = VHOST_MAX_IOVS - 2u;
			cfg.blk_size = 512u;
			cfg.num_queues = (uint16_t)dev->num_queues;

			uint32_t off = msg.payload.cfg.offset;
			uint32_t sz = msg.payload.cfg.size;
			rep.payload.cfg.offset = off;
			rep.payload.cfg.size = sz;
			rep.payload.cfg.flags = 0;
			memset(rep.payload.cfg.region, 0, sizeof(rep.payload.cfg.region));
			if (off < sizeof(cfg) && sz <= sizeof(rep.payload.cfg.region)) {
				uint32_t cp = sizeof(cfg) - off;
				if (cp > sz)
					cp = sz;
				memcpy(rep.payload.cfg.region,
				       ((const uint8_t *)&cfg) + off, cp);
			}
			rep.hdr.size = 12u + sz;
			send_reply(cfd, &rep);
			replied = true;
			break;
		}
		case VHOST_USER_SET_CONFIG:
			break;
		case VHOST_USER_SET_VRING_NUM: {
			uint32_t i = msg.payload.state.index;
			if (i < dev->num_queues)
				dev->vqs[i].size = msg.payload.state.num;
			break;
		}
		case VHOST_USER_SET_VRING_ADDR: {
			uint32_t i = msg.payload.addr.index;
			if (i < dev->num_queues) {
				struct vq_state *q = &dev->vqs[i];
				vq_stop(q);
				q->desc = (struct vring_desc *)qva_to_va(
					dev, msg.payload.addr.desc_user_addr);
				q->avail = (struct vring_avail *)qva_to_va(
					dev, msg.payload.addr.avail_user_addr);
				q->used = (struct vring_used *)qva_to_va(
					dev, msg.payload.addr.used_user_addr);
				vq_maybe_start(q);
			}
			break;
		}
		case VHOST_USER_SET_VRING_BASE: {
			uint32_t i = msg.payload.state.index;
			if (i < dev->num_queues) {
				struct vq_state *q = &dev->vqs[i];
				bool was_running = q->running;
				vq_stop(q);
				q->last_avail_idx =
					(uint16_t)msg.payload.state.num;
				if (was_running)
					vq_maybe_start(q);
			}
			break;
		}
		case VHOST_USER_GET_VRING_BASE: {
			uint32_t i = msg.payload.state.index;
			rep.hdr.size = sizeof(rep.payload.state);
			rep.payload.state.index = i;
			if (i < dev->num_queues) {
				vq_stop(&dev->vqs[i]);
				rep.payload.state.num =
					dev->vqs[i].last_avail_idx;
			}
			send_reply(cfd, &rep);
			replied = true;
			break;
		}
		case VHOST_USER_SET_VRING_KICK: {
			uint32_t i = (uint32_t)(msg.payload.u64 &
						VHOST_USER_VRING_IDX_MASK);
			bool nofd = !!(msg.payload.u64 &
				       VHOST_USER_VRING_NOFD_MASK);
			if (i < dev->num_queues) {
				struct vq_state *q = &dev->vqs[i];
				vq_stop(q);
				if (q->kick_fd >= 0) {
					close(q->kick_fd);
					q->kick_fd = -1;
				}
				if (!nofd && nfds > 0) {
					q->kick_fd = fds[0];
					nfds = 0;
				}
				vq_maybe_start(q);
			}
			break;
		}
		case VHOST_USER_SET_VRING_CALL: {
			uint32_t i = (uint32_t)(msg.payload.u64 &
						VHOST_USER_VRING_IDX_MASK);
			bool nofd = !!(msg.payload.u64 &
				       VHOST_USER_VRING_NOFD_MASK);
			if (i < dev->num_queues) {
				struct vq_state *q = &dev->vqs[i];
				bool was_running = q->running;
				vq_stop(q);
				if (q->call_fd >= 0) {
					close(q->call_fd);
					q->call_fd = -1;
				}
				if (!nofd && nfds > 0) {
					q->call_fd = fds[0];
					nfds = 0;
				}
				if (was_running)
					vq_maybe_start(q);
			}
			break;
		}
		case VHOST_USER_SET_VRING_ENABLE: {
			uint32_t i = msg.payload.state.index;
			if (i < dev->num_queues) {
				struct vq_state *q = &dev->vqs[i];
				q->enabled = (msg.payload.state.num != 0);
				if (q->enabled)
					vq_maybe_start(q);
				else
					vq_stop(q);
			}
			break;
		}
		default:
			break;
		}

		for (int i = 0; i < nfds; i++)
			close(fds[i]);
		nfds = 0;

		if (need_reply && !replied) {
			rep.hdr.size = sizeof(rep.payload.u64);
			rep.payload.u64 = 0;
			send_reply(cfd, &rep);
		}
	}

	unmap_mem_regions(dev);
	for (uint32_t i = 0; i < dev->num_queues; i++) {
		if (dev->vqs[i].kick_fd >= 0) {
			close(dev->vqs[i].kick_fd);
			dev->vqs[i].kick_fd = -1;
		}
		if (dev->vqs[i].call_fd >= 0) {
			close(dev->vqs[i].call_fd);
			dev->vqs[i].call_fd = -1;
		}
	}
}

static void usage(const char *prog)
{
	fprintf(stderr,
		"Usage: %s --socket PATH --image PATH [--queues N] [--poll-us US] [--rw] [--verbose]\n",
		prog);
}

int main(int argc, char **argv)
{
	struct blk_dev *dev = calloc(1, sizeof(*dev));
	if (!dev) {
		perror("calloc");
		return 1;
	}
	dev->fd_direct = -1;
	dev->fd_buffered = -1;
	dev->num_queues = 8;
	dev->poll_us = 500;
	dev->readonly = true;

	static const struct option opts[] = {
		{ "socket", required_argument, NULL, 's' },
		{ "image", required_argument, NULL, 'i' },
		{ "queues", required_argument, NULL, 'q' },
		{ "poll-us", required_argument, NULL, 'p' },
		{ "rw", no_argument, NULL, 'w' },
		{ "verbose", no_argument, NULL, 'v' },
		{ NULL, 0, NULL, 0 },
	};

	int opt;
	while ((opt = getopt_long(argc, argv, "s:i:q:p:wv", opts, NULL)) != -1) {
		switch (opt) {
		case 's': dev->sock_path = optarg; break;
		case 'i': dev->img_path = optarg; break;
		case 'q': dev->num_queues = (uint32_t)atoi(optarg); break;
		case 'p': dev->poll_us = (uint32_t)atoi(optarg); break;
		case 'w': dev->readonly = false; break;
		case 'v': dev->verbose = true; break;
		default: usage(argv[0]); free(dev); return 1;
		}
	}
	if (!dev->sock_path || !dev->img_path || dev->num_queues == 0 ||
	    dev->num_queues > VHOST_MAX_QUEUES) {
		usage(argv[0]);
		free(dev);
		return 1;
	}

	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);
	signal(SIGPIPE, SIG_IGN);

	int oflags = dev->readonly ? O_RDONLY : O_RDWR;
	dev->fd_buffered = open(dev->img_path, oflags);
	if (dev->fd_buffered < 0) {
		perror("open image");
		free(dev);
		return 1;
	}
	dev->fd_direct = open(dev->img_path, oflags | O_DIRECT);
	if (dev->fd_direct < 0)
		fprintf(stderr, "vhost-blk-uring: O_DIRECT unavailable (%s), using buffered I/O\n",
			strerror(errno));

	struct stat st;
	if (fstat(dev->fd_buffered, &st) < 0) {
		perror("fstat");
		free(dev);
		return 1;
	}
	if (S_ISBLK(st.st_mode)) {
		uint64_t sz = 0;
		if (ioctl(dev->fd_buffered, BLKGETSIZE64, &sz) < 0) {
			perror("BLKGETSIZE64");
			free(dev);
			return 1;
		}
		dev->img_size = sz;
	} else {
		dev->img_size = (uint64_t)st.st_size;
	}

	int sfd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (sfd < 0) {
		perror("socket");
		free(dev);
		return 1;
	}
	unlink(dev->sock_path);
	struct sockaddr_un sa;
	memset(&sa, 0, sizeof(sa));
	sa.sun_family = AF_UNIX;
	strncpy(sa.sun_path, dev->sock_path, sizeof(sa.sun_path) - 1);
	if (bind(sfd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
		perror("bind");
		free(dev);
		return 1;
	}
	if (listen(sfd, 1) < 0) {
		perror("listen");
		free(dev);
		return 1;
	}
	fprintf(stderr,
		"vhost-blk-uring: serving %s (%" PRIu64 " GiB, %s, queues=%u, poll=%uus) on %s\n",
		dev->img_path, dev->img_size >> 30,
		dev->readonly ? "ro" : "rw", dev->num_queues, dev->poll_us,
		dev->sock_path);

	while (!g_quit) {
		struct pollfd pfd = { .fd = sfd, .events = POLLIN };
		int pr = poll(&pfd, 1, 200);
		if (pr <= 0)
			continue;
		int cfd = accept(sfd, NULL, NULL);
		if (cfd < 0)
			continue;
		if (dev->verbose)
			fprintf(stderr, "vhost-blk-uring: QEMU connected\n");
		handle_client(dev, cfd);
		close(cfd);
		if (dev->verbose)
			fprintf(stderr, "vhost-blk-uring: QEMU disconnected\n");
	}

	close(sfd);
	unlink(dev->sock_path);
	if (dev->fd_direct >= 0)
		close(dev->fd_direct);
	close(dev->fd_buffered);
	free(dev);
	return 0;
}
