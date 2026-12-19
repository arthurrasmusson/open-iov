/* SPDX-License-Identifier: BSD-3-Clause OR GPL-2.0 */
/* The host ioctl and the virtual PCI doorbell use the same decoder. */
#ifndef VGSP_OPEN_KV_CORE_H
#define VGSP_OPEN_KV_CORE_H

#include <linux/errno.h>
#include "include/vgsp_open_kv.h"
#include "vgsp_kv_isolation_core.h"

_Static_assert(sizeof(struct vgsp_okv_domain) == 56, "domain layout");
_Static_assert(sizeof(struct vgsp_okv_request) == 512, "ioctl size");
_Static_assert(sizeof(struct vgsp_okv_receipt) == 48, "receipt layout");

static inline __u32 vgsp_okv_crc(const struct vgsp_okv_request *q)
{
	struct vgsp_okv_request tmp = *q;

	tmp.crc32 = 0;
	return vgsp_kv_crc32_ieee(&tmp, sizeof(tmp));
}

static inline unsigned int vgsp_okv_spans(const struct vgsp_okv_request *q)
{
	return (q->domain.length + 4u - sizeof(q->domain)) / sizeof(q->span[0]);
}

/* Validate the entire vector before allocating or publishing anything. */
static inline int vgsp_okv_validate(const struct vgsp_okv_request *q, __u32 *pages)
{
	const struct vgsp_okv_domain *d = &q->domain;
	const unsigned char *tlv = (const unsigned char *)q + 40;
	unsigned int i, pos, end = sizeof(*q) - 40;
	__u64 limit = 0, mask = 0;

	*pages = 0;
	if (q->magic != VGSP_OKV_MAGIC || !q->nonce || q->used > end)
		return -EINVAL;
	if (q->crc32 != vgsp_okv_crc(q))
		return -EBADMSG;
	for (i = q->used; i < end; i++)
		if (tlv[i])
			return -EINVAL;
	if (q->op == VGSP_OKV_PROBE)
		return (q->used || q->lease || q->seq || q->rank_mask) ? -EINVAL : 0;
	if (q->op > VGSP_OKV_ABORT || d->type != VGSP_OKV_DOMAIN || d->flags)
		return -EOPNOTSUPP;
	if (!d->pid || !d->tenant_id || !d->agent_session_id || !d->logical_namespace ||
	    !d->epoch || !d->generation || !d->ranks || d->ranks > 64 || d->rank >= d->ranks)
		return -EINVAL;
	if (q->op == VGSP_OKV_COMMIT || q->op == VGSP_OKV_STOP)
		mask = ~0ULL >> (64 - d->ranks);
	if (q->rank_mask != mask)
		return -EPROTO;
	if (q->op == VGSP_OKV_PREPARE ? (q->lease || q->seq != 1) :
	    (!q->lease || q->seq < 2))
		return -EPROTO;
	pos = d->length + 4u;
	if (pos <= sizeof(*d) || pos > q->used || (pos - sizeof(*d)) % sizeof(q->span[0]))
		return -EINVAL;
	for (i = 0; i < vgsp_okv_spans(q); i++) {
		__u64 va = q->span[i].base, size = q->span[i].bytes;

		/* The live mirror indexes 2 MiB windows by a u32. */
		if (!va || !size || (va | size) & 4095 || va < limit ||
		    va >= (1ULL << 53) || size > (1ULL << 53) - va)
			return -EINVAL;
		if ((size >> 12) > VGSP_OKV_MAX_PAGES - *pages)
			return -E2BIG;
		*pages += size >> 12;
		limit = va + size;
	}
	/* Preserve opaque TLVs in place, without treating any as authority. */
	while (pos < q->used) {
		__u16 tag, len;

		if (q->used - pos < 4)
			return -EINVAL;
		memcpy(&tag, tlv + pos, 2);
		memcpy(&len, tlv + pos + 2, 2);
		pos += 4;
		if (!tag || tag == VGSP_OKV_DOMAIN || len > q->used - pos)
			return -EINVAL;
		pos += len;
	}
	return 0;
}

struct vgsp_okv_session {
	struct vgsp_okv_request first;
	__u64 lease;
	__u64 nonce;
	__u32 seq;
	__u16 state;
};

static inline int vgsp_okv_generation(const struct vgsp_okv_domain *old,
				      const struct vgsp_okv_domain *d, bool attached)
{
	if (old->tenant_id != d->tenant_id || old->logical_namespace != d->logical_namespace)
		return 0;
	/* Epoch belongs to the namespace, not to an individual session. */
	if (d->epoch < old->epoch)
		return -ESTALE;
	if (attached && d->epoch != old->epoch)
		return -EBUSY;
	if (old->agent_session_id != d->agent_session_id || old->rank != d->rank)
		return 0;
	if (d->generation <= old->generation)
		return -ESTALE;
	return attached ? -EBUSY : 0;
}

/* A STOP receipt is not finalization: the model runner still owns its views. */
static inline int vgsp_okv_next(const struct vgsp_okv_session *s,
				const struct vgsp_okv_request *q)
{
	if (!s->lease || s->lease != q->lease || s->first.used != q->used ||
	    memcmp(&s->first.domain, &q->domain, sizeof(q->domain)) ||
	    memcmp(s->first.span, q->span, sizeof(q->span)))
		return -ESTALE;
	if (s->seq == ~0u || q->seq != s->seq + 1 || q->nonce == s->nonce)
		return -EPROTO;
	if (s->state == VGSP_OKV_QUARANTINED || s->state == VGSP_OKV_DRAINING)
		return -EBUSY;
	if (q->op == VGSP_OKV_ABORT)
		return VGSP_OKV_QUARANTINED;
	if (s->state == VGSP_OKV_PREPARED && q->op == VGSP_OKV_COMMIT)
		return VGSP_OKV_ACTIVE;
	if (s->state == VGSP_OKV_ACTIVE && q->op == VGSP_OKV_AUDIT)
		return VGSP_OKV_ACTIVE;
	if (s->state == VGSP_OKV_ACTIVE && q->op == VGSP_OKV_STOP)
		return VGSP_OKV_DRAINING;
	return -EPROTO;
}

static inline void vgsp_okv_reply(const struct vgsp_okv_request *q,
				 struct vgsp_okv_receipt *r, int status, __u16 transport)
{
	if (status)
		memset(r, 0, sizeof(*r));
	r->magic = VGSP_OKV_REPLY;
	r->status = status;
	r->nonce = q->nonce;
	r->request_crc = q->crc32;
	r->transport = transport;
	r->crc32 = vgsp_kv_crc32_ieee(r, sizeof(*r) - 4);
}

/* One FIFO per mdev. A commit consumes the staged data once, even on failure. */
static inline int vgsp_okv_feed(struct vgsp_okv_fifo *f, unsigned int reg, __u32 word)
{
	if (reg == VGSP_OKV_DOORBELL && word == VGSP_OKV_MAGIC) {
		f->received = 0;
		f->armed = true;
		return 0;
	}
	if (f->armed && reg == VGSP_OKV_DATA && f->received < sizeof(f->request)) {
		memcpy((unsigned char *)&f->request + f->received, &word, sizeof(word));
		f->received += sizeof(word);
		return 0;
	}
	if (f->armed && reg == VGSP_OKV_DOORBELL && word == VGSP_OKV_SUBMIT &&
	    f->received == sizeof(f->request)) {
		f->armed = false;
		return 1;
	}
	f->armed = false;
	return -EPROTO;
}

#endif
