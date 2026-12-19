// SPDX-License-Identifier: BSD-3-Clause
/* No device required. Exercise the production parser, not a second codec. */
#include <assert.h>
#include <stdio.h>
#include "../../kernel/vgsp_open_kv_core.h"

static struct vgsp_okv_request example(void)
{
	struct vgsp_okv_request q = {
		.magic = VGSP_OKV_MAGIC, .nonce = 0xaabbccdd00112233ULL,
		.op = VGSP_OKV_PREPARE, .seq = 1, .used = 72,
		.domain = { .type = VGSP_OKV_DOMAIN, .length = 68, .pid = 101,
			.tenant_id = 11, .agent_session_id = 22, .logical_namespace = 33,
			.epoch = 44, .generation = 55, .rank = 1, .ranks = 2 },
		.span = {{ 0x200000000ULL, 4160749568ULL }},
	};

	q.crc32 = vgsp_okv_crc(&q);
	return q;
}

static int decode(struct vgsp_okv_request *q)
{
	__u32 pages;

	q->crc32 = vgsp_okv_crc(q);
	return vgsp_okv_validate(q, &pages);
}

static void test_parse(void)
{
	struct vgsp_okv_request q = example();
	__u32 pages;
	unsigned int i;

	assert(VGSP_OKV_SUBMIT == 0x4200b756 && _IOC_DIR(VGSP_OKV_SUBMIT) == _IOC_WRITE);
	assert(vgsp_okv_validate(&q, &pages) == 0 && pages == 1015808);
	for (i = 0; i < sizeof(q); i++) {
		((unsigned char *)&q)[i] ^= 1;
		assert(vgsp_okv_validate(&q, &pages) < 0);
		((unsigned char *)&q)[i] ^= 1;
	}
#define REFUSE(field, value) do { q = example(); q.field = (value); assert(decode(&q) < 0); } while (0)
	REFUSE(magic, 0); REFUSE(op, 6); REFUSE(used, 512); REFUSE(seq, 0);
	REFUSE(nonce, 0); REFUSE(lease, 3); REFUSE(rank_mask, 1);
	REFUSE(domain.pid, 0); REFUSE(domain.ranks, 65); REFUSE(domain.rank, 2);
	REFUSE(domain.tenant_id, 0); REFUSE(domain.agent_session_id, 0);
	REFUSE(domain.logical_namespace, 0); REFUSE(domain.epoch, 0);
	REFUSE(domain.generation, 0); REFUSE(domain.flags, 1);
	REFUSE(domain.type, 1); REFUSE(domain.length, 52); REFUSE(domain.length, 67);
	REFUSE(span[0].base, 0); REFUSE(span[0].bytes, 0); REFUSE(span[1].bytes, 1);
	REFUSE(span[0].bytes, 4095); REFUSE(span[0].base, 0x1111);
	REFUSE(span[0].base, ~4095ULL); REFUSE(span[0].bytes, 1ULL << 35);
#undef REFUSE
	q = example();
	q.used += 16;
	q.domain.length += 16;
	q.span[1] = q.span[0];
	assert(decode(&q) == -EINVAL);
	q.span[1].base += q.span[0].bytes;
	assert(decode(&q) == 0);
	q = example();
	q.used += 7;
	memcpy(&q.span[1], "\xe1\x05\x03\x00\x00\x77\xff", 7);
	assert(decode(&q) == 0);
	assert(!memcmp(&q.span[1], "\xe1\x05\x03\x00\x00\x77\xff", 7));
	q.used--;
	assert(decode(&q) == -EINVAL);
	q.used++;
	memcpy(&q.span[1], &q.domain.type, 2);
	assert(decode(&q) == -EINVAL);
	puts("OKV: framing, CRC, private scope, extents, opaque TLVs");
}

static void test_lifetime(void)
{
	struct vgsp_okv_request q = example();
	struct vgsp_okv_session s = { .first = q, .lease = 9, .seq = 1,
		.nonce = q.nonce, .state = VGSP_OKV_PREPARED };
	struct vgsp_okv_domain d = q.domain;

	assert(vgsp_okv_generation(&q.domain, &d, false) == -ESTALE);
	d.generation++;
	assert(vgsp_okv_generation(&q.domain, &d, true) == -EBUSY);
	assert(!vgsp_okv_generation(&q.domain, &d, false));
	d.epoch--;
	assert(vgsp_okv_generation(&q.domain, &d, false) == -ESTALE);
	d.agent_session_id++;
	assert(vgsp_okv_generation(&q.domain, &d, false) == -ESTALE);
	d.epoch += 2;
	assert(vgsp_okv_generation(&q.domain, &d, true) == -EBUSY);
	assert(!vgsp_okv_generation(&q.domain, &d, false));
	q.op = VGSP_OKV_COMMIT;
	q.lease = 9;
	q.seq++;
	q.rank_mask = 1;
	assert(decode(&q) == -EPROTO);
	q.rank_mask = 3;
	assert(!decode(&q));
	assert(vgsp_okv_next(&s, &q) == -EPROTO); /* repeated nonce */
	q.nonce++;
	assert(vgsp_okv_next(&s, &q) == VGSP_OKV_ACTIVE);
	s.seq = q.seq;
	s.nonce = q.nonce;
	s.state = VGSP_OKV_ACTIVE;
	assert(vgsp_okv_next(&s, &q) == -EPROTO);
	q.op = VGSP_OKV_STOP;
	q.nonce++;
	q.seq++;
	q.rank_mask = 2;
	assert(decode(&q) == -EPROTO);
	q.rank_mask = 3;
	assert(!decode(&q) && vgsp_okv_next(&s, &q) == VGSP_OKV_DRAINING);
	q.domain.agent_session_id++;
	assert(vgsp_okv_next(&s, &q) == -ESTALE);
	q.domain.agent_session_id--;
	q.span[0].base += 4096;
	assert(vgsp_okv_next(&s, &q) == -ESTALE);
	q.span[0].base -= 4096;
	q.lease++;
	assert(vgsp_okv_next(&s, &q) == -ESTALE);
	q.lease--;
	q.op = VGSP_OKV_ABORT;
	q.rank_mask = 0;
	assert(!decode(&q) && vgsp_okv_next(&s, &q) == VGSP_OKV_QUARANTINED);
	s.state = VGSP_OKV_QUARANTINED;
	assert(vgsp_okv_next(&s, &q) == -EBUSY);
	q.domain.ranks = 64;
	q.op = VGSP_OKV_STOP;
	q.rank_mask = ~0ULL;
	assert(!decode(&q));
	puts("OKV: stale owners, exact sequencing, 2/64-rank agreement and stop != release");
}

static void test_fifo(void)
{
	struct vgsp_okv_fifo a = {0}, b = {0};
	struct vgsp_okv_request q = example();
	struct vgsp_okv_receipt r = {0};
	unsigned int i;

	assert(vgsp_okv_feed(&a, VGSP_OKV_DATA, 1) < 0);
	assert(!vgsp_okv_feed(&a, VGSP_OKV_DOORBELL, VGSP_OKV_MAGIC));
	assert(!vgsp_okv_feed(&b, VGSP_OKV_DOORBELL, VGSP_OKV_MAGIC));
	for (i = 0; i < sizeof(q); i += 4) {
		__u32 word;

		memcpy(&word, (unsigned char *)&q + i, 4);
		assert(!vgsp_okv_feed(&a, VGSP_OKV_DATA, word));
		assert(!vgsp_okv_feed(&b, VGSP_OKV_DATA, ~word));
	}
	assert(vgsp_okv_feed(&b, VGSP_OKV_DATA, 0) < 0);
	assert(vgsp_okv_feed(&b, VGSP_OKV_DOORBELL, VGSP_OKV_SUBMIT) < 0);
	assert(vgsp_okv_feed(&a, VGSP_OKV_DOORBELL, VGSP_OKV_SUBMIT) == 1);
	assert(!memcmp(&q, &a.request, sizeof(q)));
	assert(vgsp_okv_feed(&a, VGSP_OKV_DOORBELL, VGSP_OKV_SUBMIT) < 0);
	assert(!vgsp_okv_feed(&a, VGSP_OKV_DOORBELL, VGSP_OKV_MAGIC));
	assert(vgsp_okv_feed(&a, VGSP_OKV_DOORBELL, VGSP_OKV_SUBMIT) < 0);
	r.lease = 17;
	vgsp_okv_reply(&q, &r, -EACCES, VGSP_OKV_GUEST);
	assert(r.status == -EACCES && !r.lease && r.nonce == q.nonce);
	assert(r.crc32 == vgsp_kv_crc32_ieee(&r, 44));
	puts("OKV: interleaved device FIFOs, truncated/duplicate commits, scoped refusal");
}

int main(int argc, char **argv)
{
	if (argc == 2 && !strcmp(argv[1], "--vector")) {
		struct vgsp_okv_request q = example();
		struct vgsp_okv_receipt r = { .lease = 9, .pages = 1015808,
			.compute = 2, .copy = 1, .state = VGSP_OKV_PREPARED };

		vgsp_okv_reply(&q, &r, 0, VGSP_OKV_GUEST);
		return fwrite(&q, sizeof(q), 1, stdout) != 1 || fwrite(&r, sizeof(r), 1, stdout) != 1;
	}
	if (argc != 1)
		return 2;
	test_parse();
	test_lifetime();
	test_fifo();
	puts("PASS: provider protocol only; no live GPU or VM exit exercised");
	return 0;
}
