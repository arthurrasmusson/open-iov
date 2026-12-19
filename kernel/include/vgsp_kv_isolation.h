/* SPDX-License-Identifier: GPL-2.0 */
#ifndef VGSP_KV_ISOLATION_H
#define VGSP_KV_ISOLATION_H

#ifdef CONFIG_VFIO_VGSP_EXP_KV_ISOLATION
#include <linux/mutex.h>
#include "vgsp_open_kv.h"

struct nv_vgpu_device;

/* The VM has one trusted issuer per dedicated device. Host opens are private. */
struct vgsp_kv_port {
	struct mutex lock;
	struct vgsp_okv_fifo fifo;
	u64 lease;
};

extern bool vgsp_exp_kv_isolation;
int vgsp_kv_iso_init(void);
void vgsp_kv_iso_exit(void);
void vgsp_kv_pci_init(struct nv_vgpu_device *vgpu);
void vgsp_kv_pci_reset(struct nv_vgpu_device *vgpu);
ssize_t vgsp_kv_pci_write(struct nv_vgpu_device *vgpu, unsigned int reg,
			  const char __user *buf, size_t size);

/* These functions take the execution-plane lock after the port lock. */
int vgsp_kv_execute(struct nv_vgpu_device *vgpu, u64 *lease, u32 pid,
		    const struct vgsp_okv_request *q, u32 pages,
		    struct vgsp_okv_receipt *r);
void vgsp_kv_abandon(struct nv_vgpu_device *vgpu, u64 lease);
void vgsp_kv_reap_deferred(void);
ssize_t vgsp_kv_evidence(char *buf);
ssize_t vgsp_kv_retired(char *buf);
void vgsp_kv_shutdown(void);
#endif

#endif
