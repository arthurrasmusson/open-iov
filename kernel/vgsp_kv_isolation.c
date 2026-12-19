// SPDX-License-Identifier: GPL-2.0
/* Open KV Cache control-plane transports. No GPU driver ioctl interception. */
#include <linux/compat.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/sched/mm.h>
#include <linux/slab.h>
#include <linux/uaccess.h>

#include "nvidia-vgpu-vfio.h"
#include "vgsp_host_video.h"
#include "vgsp_open_kv_core.h"

bool vgsp_exp_kv_isolation;
module_param(vgsp_exp_kv_isolation, bool, 0444);
MODULE_PARM_DESC(vgsp_exp_kv_isolation, "Experimental Open KV Cache GPU control interface (default off)");

static atomic64_t host_commands, guest_commands, rejections;

static void submit(struct nv_vgpu_device *vgpu, u64 *lease,
		   const struct vgsp_okv_request *q, struct vgsp_okv_receipt *r,
		   u16 transport)
{
	u32 pages, pid = q->domain.pid;
	int rc;

	memset(r, 0, sizeof(*r));
	atomic64_inc(transport == VGSP_OKV_HOST ? &host_commands : &guest_commands);
	rc = vgsp_okv_validate(q, &pages);
	if (rc)
		goto done;
	if (!vgpu || atomic_read(&vgpu->vfio_closing) ||
	    vgsp_is_host_client(vgpu) != (transport == VGSP_OKV_HOST)) {
		rc = -ENODEV;
		goto done;
	}
	if (q->op == VGSP_OKV_PROBE)
		goto done;
	if (transport == VGSP_OKV_HOST) {
		if (pid != task_tgid_vnr(current)) {
			rc = -EACCES;
			goto done;
		}
		pid = task_tgid_nr(current);
	}
	rc = vgsp_kv_execute(vgpu, lease, pid, q, pages, r);
done:
	if (rc) {
		atomic64_inc(&rejections);
		if (*lease && vgpu) {
			vgsp_kv_abandon(vgpu, *lease);
			*lease = 0;
		}
	} else if (q->op == VGSP_OKV_STOP || q->op == VGSP_OKV_ABORT) {
		*lease = 0;
	}
	vgsp_okv_reply(q, r, rc, transport);
}

struct kv_file {
	struct mutex lock;
	struct mm_struct *mm;
	struct pid *owner;
	u64 lease;
	bool pending;
	struct vgsp_okv_receipt reply;
};

static int kv_open(struct inode *inode, struct file *file)
{
	struct kv_file *k;

	if (!current->mm || !vgsp_exp_host_video_enabled())
		return -ENODEV;
	k = kzalloc(sizeof(*k), GFP_KERNEL);
	if (!k)
		return -ENOMEM;
	mutex_init(&k->lock);
	k->owner = get_task_pid(current, PIDTYPE_TGID);
	k->mm = current->mm;
	mmgrab(k->mm);
	file->private_data = k;
	return nonseekable_open(inode, file);
}

static bool kv_owner(const struct kv_file *k)
{
	return k->mm == current->mm && k->owner == task_tgid(current);
}

static long kv_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct kv_file *k = file->private_data;
	struct vgsp_okv_request q;
	struct nv_vgpu_device *vgpu;

	if (cmd != VGSP_OKV_SUBMIT)
		return -ENOTTY;
	if (!kv_owner(k))
		return -EACCES;
	if (copy_from_user(&q, (void __user *)arg, sizeof(q)))
		return -EFAULT;
	mutex_lock(&k->lock);
	if (k->pending) {
		mutex_unlock(&k->lock);
		return -EBUSY;
	}
	vgpu = vgsp_host_vgpu_try_get();
	submit(vgpu, &k->lease, &q, &k->reply, VGSP_OKV_HOST);
	vgsp_host_vgpu_put(vgpu);
	k->pending = true;
	mutex_unlock(&k->lock);
	return 0; /* transport completion only; read the scoped status */
}

static ssize_t kv_read(struct file *file, char __user *buf, size_t size, loff_t *off)
{
	struct kv_file *k = file->private_data;
	ssize_t ret = -EAGAIN;

	if (!kv_owner(k))
		return -EACCES;
	if (size < sizeof(k->reply))
		return -EMSGSIZE;
	mutex_lock(&k->lock);
	if (k->pending) {
		if (copy_to_user(buf, &k->reply, sizeof(k->reply))) {
			ret = -EFAULT;
		} else {
			k->pending = false;
			ret = sizeof(k->reply);
		}
	}
	mutex_unlock(&k->lock);
	return ret;
}

static int kv_release(struct inode *inode, struct file *file)
{
	struct kv_file *k = file->private_data;
	struct nv_vgpu_device *vgpu;

	if (k->lease) {
		vgpu = vgsp_host_vgpu_try_get();
		if (vgpu)
			vgsp_kv_abandon(vgpu, k->lease);
		vgsp_host_vgpu_put(vgpu);
	}
	vgsp_kv_reap_deferred();
	mmdrop(k->mm);
	put_pid(k->owner);
	kfree(k);
	return 0;
}

static const struct file_operations kv_fops = {
	.owner = THIS_MODULE,
	.open = kv_open,
	.unlocked_ioctl = kv_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
	.read = kv_read,
	.release = kv_release,
};

void vgsp_kv_pci_init(struct nv_vgpu_device *vgpu)
{
	u8 *cfg = vgpu->pci_config;
	u32 header = VGSP_OKV_CAP_HEADER, magic = VGSP_OKV_MAGIC;

	if (!vgsp_exp_kv_isolation || !vgpu->is_gb10b)
		return;
	mutex_init(&vgpu->kv_port.lock);
	cfg[0xb1] = VGSP_OKV_CAP; /* append to GB10's MSI-X capability */
	memcpy(cfg + VGSP_OKV_CAP, &header, 4);
	memcpy(cfg + VGSP_OKV_CAP + 4, &magic, 4);
}

void vgsp_kv_pci_reset(struct nv_vgpu_device *vgpu)
{
	struct vgsp_kv_port *port = &vgpu->kv_port;

	if (!vgsp_exp_kv_isolation || !vgpu->is_gb10b)
		return;
	mutex_lock(&port->lock);
	if (port->lease)
		vgsp_kv_abandon(vgpu, port->lease);
	port->lease = 0;
	memset(&port->fifo, 0, sizeof(port->fifo));
	memset(vgpu->pci_config + VGSP_OKV_RESULT, 0, sizeof(struct vgsp_okv_receipt));
	mutex_unlock(&port->lock);
}

ssize_t vgsp_kv_pci_write(struct nv_vgpu_device *vgpu, unsigned int reg,
			  const char __user *buf, size_t size)
{
	struct vgsp_kv_port *port = &vgpu->kv_port;
	struct vgsp_okv_receipt r;
	u8 *result = vgpu->pci_config + VGSP_OKV_RESULT;
	u32 word;
	int rc;

	if (reg != VGSP_OKV_DOORBELL && reg != VGSP_OKV_DATA)
		return size; /* read-only capability words */
	if (size != sizeof(word))
		return -EINVAL;
	if (copy_from_user(&word, buf, sizeof(word)))
		return -EFAULT;
	mutex_lock(&port->lock);
	memset(result, 0, sizeof(r));
	rc = vgsp_okv_feed(&port->fifo, reg, word);
	if (rc == 1) {
		submit(vgpu, &port->lease, &port->fifo.request, &r, VGSP_OKV_GUEST);
		memcpy(result, &r, sizeof(r));
	} else if (rc < 0) {
		atomic64_inc(&rejections);
		if (port->lease)
			vgsp_kv_abandon(vgpu, port->lease);
	}
	mutex_unlock(&port->lock);
	return size;
}

static ssize_t stats_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "host_commands=%lld\nguest_commands=%lld\nrejections=%lld\n",
			  atomic64_read(&host_commands), atomic64_read(&guest_commands),
			  atomic64_read(&rejections));
}
static struct device_attribute dev_attr_stats = __ATTR(stats, 0400, stats_show, NULL);

static ssize_t evidence_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return vgsp_kv_evidence(buf);
}
static struct device_attribute dev_attr_evidence = __ATTR(evidence, 0400, evidence_show, NULL);

static ssize_t retired_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return vgsp_kv_retired(buf);
}
static struct device_attribute dev_attr_retired = __ATTR(retired, 0400, retired_show, NULL);
static struct attribute *kv_attrs[] = {
	&dev_attr_stats.attr, &dev_attr_evidence.attr, &dev_attr_retired.attr, NULL
};
ATTRIBUTE_GROUPS(kv);

static struct miscdevice kv_device = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "vgsp-kv",
	.fops = &kv_fops,
	.groups = kv_groups,
	.mode = 0600,
};

int vgsp_kv_iso_init(void)
{
	if (!vgsp_exp_kv_isolation)
		return 0;
	if (PAGE_SIZE != 4096 || IS_ENABLED(CONFIG_CPU_BIG_ENDIAN))
		return -EOPNOTSUPP;
	return misc_register(&kv_device);
}

void vgsp_kv_iso_exit(void)
{
	if (vgsp_exp_kv_isolation) {
		misc_deregister(&kv_device);
		vgsp_kv_shutdown();
	}
}
