/* SPDX-License-Identifier: BSD-3-Clause OR GPL-2.0 */
/* Open KV Cache GPU isolation profile, provisional v1. Little endian. */
#ifndef VGSP_OPEN_KV_H
#define VGSP_OPEN_KV_H

#include <linux/ioctl.h>
#include <linux/types.h>

#define VGSP_OKV_MAGIC          0x31564b4fu /* OKV1 */
#define VGSP_OKV_REPLY          0x52564b4fu /* OKVR */
#define VGSP_OKV_DOMAIN         0xf601u     /* experimental, not a registry allocation */
#define VGSP_OKV_MAX_SPANS      26u
#define VGSP_OKV_MAX_PAGES      (1u << 22) /* 16 GiB of 4 KiB pages per rank */

enum vgsp_okv_op {
	VGSP_OKV_PROBE, VGSP_OKV_PREPARE, VGSP_OKV_COMMIT,
	VGSP_OKV_AUDIT, VGSP_OKV_STOP, VGSP_OKV_ABORT,
};

enum vgsp_okv_state {
	VGSP_OKV_IDLE, VGSP_OKV_PREPARED, VGSP_OKV_ACTIVE,
	VGSP_OKV_DRAINING, VGSP_OKV_QUARANTINED,
};

/* Only effective session handles and GPU VAs cross this boundary. Never a
 * PDB, channel handle, guest physical address, host pointer or permission.
 */
struct vgsp_okv_domain {
	__u16 type;
	__u16 length; /* value bytes, including spans, excluding type + length */
	__u32 pid;
	__u64 tenant_id;
	__u64 agent_session_id;
	__u64 logical_namespace;
	__u64 epoch;
	__u64 generation;
	__u16 rank;
	__u16 ranks;
	__u32 flags; /* must be zero: private, fixed, no sharing */
};

struct vgsp_okv_span {
	__u64 base;
	__u64 bytes;
};

struct vgsp_okv_request {
	__u32 magic;
	__u32 crc32; /* IEEE CRC32 with this word zeroed; framing only */
	__u64 nonce;
	__u64 lease;
	__u32 seq;
	__u16 op;
	__u16 used; /* TLV bytes, excluding zero tail */
	__u64 rank_mask; /* trusted collective at COMMIT and STOP only */
	struct vgsp_okv_domain domain;
	/* Unused span space can carry opaque metadata TLVs after the domain. */
	struct vgsp_okv_span span[VGSP_OKV_MAX_SPANS];
};

#define VGSP_OKV_SUBMIT _IOW(0xb7, 0x56, struct vgsp_okv_request)

#define VGSP_OKV_HOST  1u
#define VGSP_OKV_GUEST 2u

struct vgsp_okv_receipt {
	__u32 magic;
	__s32 status; /* negative errno on refusal */
	__u64 nonce;
	__u64 lease;
	__u32 request_crc;
	__u32 pages;
	__u16 compute;
	__u16 copy;
	__u16 state;
	__u16 transport;
	__u32 submissions;
	__u32 crc32; /* IEEE CRC32 of preceding 44 bytes */
};

/* Emulated PCI vendor capability. Config cycles always go through VFIO;
 * a store into the ordinary mmap'd BAR shadow would not force a VM exit.
 */
#define VGSP_OKV_CAP         0xc0u
#define VGSP_OKV_CAP_HEADER  0x01400009u /* version 1, size 64, last, vendor */
#define VGSP_OKV_DOORBELL    0xc8u
#define VGSP_OKV_DATA        0xccu
#define VGSP_OKV_RESULT      0xd0u

struct vgsp_okv_fifo {
	struct vgsp_okv_request request;
	unsigned int received;
	unsigned int armed;
};

#endif
