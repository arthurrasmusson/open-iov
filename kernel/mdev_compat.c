// SPDX-License-Identifier: GPL-2.0
/*
 * Minimal in-module Linux mdev bus compatibility layer for host kernels
 * built with CONFIG_VFIO=m + CONFIG_IOMMUFD=m but without CONFIG_VFIO_MDEV
 * (e.g., Ubuntu 7.0.0-1019-nvidia on aarch64 DGX Spark / GB10).
 *
 * Compiles to an empty translation unit when CONFIG_VFIO_MDEV is enabled so
 * standard x86_64/6.8 hosts use the kernel's native mdev.ko unchanged.
 */

#include <linux/kconfig.h>

#if !IS_ENABLED(CONFIG_VFIO_MDEV)

#include <linux/device.h>
#include <linux/errno.h>
#include <linux/init.h>
#include <linux/kobject.h>
#include <linux/list.h>
#include <linux/mdev.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/rwsem.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/sysfs.h>
#include <linux/uuid.h>
#include <linux/version.h>

#include "include/mdev_compat.h"
#include "include/nvidia-vgpu-vfio.h"

struct vgsp_mdev_type_attr {
	struct attribute attr;
	ssize_t (*show)(struct mdev_type *mtype, char *buf);
	ssize_t (*store)(struct mdev_type *mtype, const char *buf, size_t count);
};

#define MDEV_TYPE_ATTR_RO(_name) \
	static struct vgsp_mdev_type_attr mdev_type_attr_##_name = { \
		.attr = { .name = __stringify(_name), .mode = 0444 }, \
		.show = _name##_show, \
	}

#define MDEV_TYPE_ATTR_WO(_name) \
	static struct vgsp_mdev_type_attr mdev_type_attr_##_name = { \
		.attr = { .name = __stringify(_name), .mode = 0200 }, \
		.store = _name##_store, \
	}

static DEFINE_MUTEX(vgsp_mdev_list_lock);
static LIST_HEAD(vgsp_mdev_list);
static bool vgsp_mdev_bus_registered;

static int vgsp_mdev_match(struct device *dev,
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 11, 0)
			   const struct device_driver *drv)
#else
			   struct device_driver *drv)
#endif
{
	struct mdev_device *mdev = to_mdev_device(dev);
	struct mdev_driver *mdrv =
		container_of(drv, struct mdev_driver, driver);

	return mdev->type && mdev->type->parent &&
	       mdev->type->parent->mdev_driver == mdrv;
}

static int vgsp_mdev_probe(struct device *dev)
{
	struct mdev_device *mdev = to_mdev_device(dev);
	struct mdev_driver *drv = mdev->type->parent->mdev_driver;

	if (!drv || !drv->probe)
		return 0;
	return drv->probe(mdev);
}

static void vgsp_mdev_remove(struct device *dev)
{
	struct mdev_device *mdev = to_mdev_device(dev);
	struct mdev_driver *drv = mdev->type->parent->mdev_driver;

	if (drv && drv->remove)
		drv->remove(mdev);
}

static void vgsp_mdev_device_remove_common(struct mdev_device *mdev)
{
	struct mdev_type *type = mdev->type;

	sysfs_remove_link(&mdev->dev.kobj, "mdev_type");
	if (type && type->devices_kobj)
		sysfs_remove_link(type->devices_kobj, dev_name(&mdev->dev));
	device_unregister(&mdev->dev);
}

static ssize_t remove_store(struct device *dev, struct device_attribute *attr,
			    const char *buf, size_t count)
{
	struct mdev_device *mdev = to_mdev_device(dev);
	struct nv_vgpu_device *vgpu = dev_get_drvdata(dev);
	unsigned long val;

	if (kstrtoul(buf, 0, &val) < 0)
		return -EINVAL;
	if (!val)
		return count;

	if (vgpu && atomic_read(&vgpu->vfio_dev_open_count) > 0) {
		pr_warn("vgsp-mdev: refusing remove of %s while VFIO device is open (open_count=%d); stop QEMU first\n",
			dev_name(dev), atomic_read(&vgpu->vfio_dev_open_count));
		return -EBUSY;
	}

	if (device_remove_file_self(dev, attr)) {
		mutex_lock(&vgsp_mdev_list_lock);
		if (!mdev->active) {
			mutex_unlock(&vgsp_mdev_list_lock);
			return -EAGAIN;
		}
		mdev->active = false;
		list_del(&mdev->next);
		mutex_unlock(&vgsp_mdev_list_lock);

		vgsp_mdev_device_remove_common(mdev);
	}

	return count;
}
static DEVICE_ATTR_WO(remove);

static struct attribute *vgsp_mdev_dev_attrs[] = {
	&dev_attr_remove.attr,
	NULL,
};

static const struct attribute_group vgsp_mdev_dev_group = {
	.attrs = vgsp_mdev_dev_attrs,
};

static const struct attribute_group *vgsp_mdev_dev_groups[] = {
	&vgsp_mdev_dev_group,
	NULL,
};

static struct bus_type vgsp_mdev_bus_type = {
	.name = "mdev",
	.match = vgsp_mdev_match,
	.probe = vgsp_mdev_probe,
	.remove = vgsp_mdev_remove,
	.dev_groups = vgsp_mdev_dev_groups,
};

static void vgsp_mdev_device_release(struct device *dev)
{
	struct mdev_device *mdev = to_mdev_device(dev);

	kfree(mdev);
}

static ssize_t name_show(struct mdev_type *mtype, char *buf)
{
	return sysfs_emit(buf, "%s\n",
			  mtype->pretty_name ? mtype->pretty_name :
			  (mtype->sysfs_name ? mtype->sysfs_name : ""));
}
MDEV_TYPE_ATTR_RO(name);

static ssize_t description_show(struct mdev_type *mtype, char *buf)
{
	struct mdev_driver *drv = mtype->parent ? mtype->parent->mdev_driver : NULL;

	if (drv && drv->show_description)
		return drv->show_description(mtype, buf);
	return sysfs_emit(buf, "%s\n",
			  mtype->pretty_name ? mtype->pretty_name : "");
}
MDEV_TYPE_ATTR_RO(description);

static ssize_t device_api_show(struct mdev_type *mtype, char *buf)
{
	struct mdev_driver *drv = mtype->parent ? mtype->parent->mdev_driver : NULL;

	return sysfs_emit(buf, "%s\n",
			  (drv && drv->device_api) ? drv->device_api : "vfio-pci");
}
MDEV_TYPE_ATTR_RO(device_api);

static ssize_t available_instances_show(struct mdev_type *mtype, char *buf)
{
	struct mdev_driver *drv = mtype->parent ? mtype->parent->mdev_driver : NULL;
	unsigned int avail = 1;

	if (drv && drv->get_available)
		avail = drv->get_available(mtype);
	else if (mtype->parent)
		avail = atomic_read(&mtype->parent->available_instances);
	return sysfs_emit(buf, "%u\n", avail);
}
MDEV_TYPE_ATTR_RO(available_instances);

static ssize_t create_store(struct mdev_type *mtype, const char *buf,
			    size_t count)
{
	struct mdev_parent *parent = mtype->parent;
	struct mdev_device *mdev, *pos;
	guid_t uuid;
	char uuid_str[UUID_STRING_LEN + 1];
	int ret;

	if (!parent || !parent->dev)
		return -ENODEV;

	if (count < UUID_STRING_LEN)
		return -EINVAL;
	memcpy(uuid_str, buf, UUID_STRING_LEN);
	uuid_str[UUID_STRING_LEN] = '\0';
	if (guid_parse(uuid_str, &uuid))
		return -EINVAL;

	down_read(&parent->unreg_sem);

	mutex_lock(&vgsp_mdev_list_lock);
	if (parent->mdev_driver && parent->mdev_driver->get_available &&
	    parent->mdev_driver->get_available(mtype) == 0) {
		mutex_unlock(&vgsp_mdev_list_lock);
		up_read(&parent->unreg_sem);
		return -ENOSPC;
	}
	list_for_each_entry(pos, &vgsp_mdev_list, next) {
		if (guid_equal(&pos->uuid, &uuid)) {
			mutex_unlock(&vgsp_mdev_list_lock);
			up_read(&parent->unreg_sem);
			return -EEXIST;
		}
	}

	mdev = kzalloc(sizeof(*mdev), GFP_KERNEL);
	if (!mdev) {
		mutex_unlock(&vgsp_mdev_list_lock);
		up_read(&parent->unreg_sem);
		return -ENOMEM;
	}

	guid_copy(&mdev->uuid, &uuid);
	mdev->type = mtype;
	mdev->active = true;
	device_initialize(&mdev->dev);
	mdev->dev.parent = parent->dev;
	mdev->dev.bus = &vgsp_mdev_bus_type;
	mdev->dev.release = vgsp_mdev_device_release;
	dev_set_name(&mdev->dev, "%pUl", &mdev->uuid);
	list_add(&mdev->next, &vgsp_mdev_list);
	mutex_unlock(&vgsp_mdev_list_lock);

	ret = device_add(&mdev->dev);
	if (ret) {
		mutex_lock(&vgsp_mdev_list_lock);
		list_del(&mdev->next);
		mutex_unlock(&vgsp_mdev_list_lock);
		put_device(&mdev->dev);
		up_read(&parent->unreg_sem);
		return ret;
	}
	/*
	 * Linux's device_add() returns 0 even if bus probe() rejected the
	 * device (e.g. VRAM budget exceeded -> -ENOSPC). Roll back unbound
	 * devices so sysfs `create` surfaces the error cleanly.
	 */
	if (!mdev->dev.driver) {
		device_del(&mdev->dev);
		mutex_lock(&vgsp_mdev_list_lock);
		list_del(&mdev->next);
		mutex_unlock(&vgsp_mdev_list_lock);
		put_device(&mdev->dev);
		up_read(&parent->unreg_sem);
		return -ENOSPC;
	}

	if (mtype->devices_kobj) {
		ret = sysfs_create_link(mtype->devices_kobj, &mdev->dev.kobj,
					dev_name(&mdev->dev));
		if (ret)
			pr_warn("vgsp-mdev: symlink devices/%s failed: %d\n",
				dev_name(&mdev->dev), ret);
	}
	ret = sysfs_create_link(&mdev->dev.kobj, &mtype->kobj, "mdev_type");
	if (ret)
		pr_warn("vgsp-mdev: symlink mdev_type failed: %d\n", ret);

	up_read(&parent->unreg_sem);
	return count;
}
MDEV_TYPE_ATTR_WO(create);

static struct attribute *vgsp_mdev_type_attrs[] = {
	&mdev_type_attr_create.attr,
	&mdev_type_attr_name.attr,
	&mdev_type_attr_description.attr,
	&mdev_type_attr_device_api.attr,
	&mdev_type_attr_available_instances.attr,
	NULL,
};
ATTRIBUTE_GROUPS(vgsp_mdev_type);

static ssize_t vgsp_mdev_type_attr_show(struct kobject *kobj,
					struct attribute *attr, char *buf)
{
	struct mdev_type *mtype = container_of(kobj, struct mdev_type, kobj);
	struct vgsp_mdev_type_attr *mattr =
		container_of(attr, struct vgsp_mdev_type_attr, attr);

	if (!mattr->show)
		return -EIO;
	return mattr->show(mtype, buf);
}

static ssize_t vgsp_mdev_type_attr_store(struct kobject *kobj,
					 struct attribute *attr,
					 const char *buf, size_t count)
{
	struct mdev_type *mtype = container_of(kobj, struct mdev_type, kobj);
	struct vgsp_mdev_type_attr *mattr =
		container_of(attr, struct vgsp_mdev_type_attr, attr);

	if (!mattr->store)
		return -EIO;
	return mattr->store(mtype, buf, count);
}

static const struct sysfs_ops vgsp_mdev_type_sysfs_ops = {
	.show = vgsp_mdev_type_attr_show,
	.store = vgsp_mdev_type_attr_store,
};

static void vgsp_mdev_type_release(struct kobject *kobj)
{
	/* Lifetime of struct mdev_type is managed by the caller (vgsp). */
}

static const struct kobj_type vgsp_mdev_type_ktype = {
	.sysfs_ops = &vgsp_mdev_type_sysfs_ops,
	.default_groups = vgsp_mdev_type_groups,
	.release = vgsp_mdev_type_release,
};

int mdev_register_driver(struct mdev_driver *drv)
{
	if (!drv)
		return -EINVAL;
	drv->driver.bus = &vgsp_mdev_bus_type;
	return driver_register(&drv->driver);
}

void mdev_unregister_driver(struct mdev_driver *drv)
{
	if (!drv)
		return;
	driver_unregister(&drv->driver);
}

int mdev_register_parent(struct mdev_parent *parent, struct device *dev,
			 struct mdev_driver *mdev_driver,
			 struct mdev_type **types, unsigned int nr_types)
{
	const char *drv_name;
	unsigned int i;
	int ret;

	if (!parent || !dev || !mdev_driver)
		return -EINVAL;

	parent->dev = dev;
	parent->mdev_driver = mdev_driver;
	parent->types = types;
	parent->nr_types = nr_types;
	init_rwsem(&parent->unreg_sem);
	atomic_set(&parent->available_instances,
		   mdev_driver->max_instances ? mdev_driver->max_instances : 16);

	parent->mdev_types_kset = kset_create_and_add("mdev_supported_types",
						      NULL, &dev->kobj);
	if (!parent->mdev_types_kset)
		return -ENOMEM;

	drv_name = dev_driver_string(dev);
	if (!drv_name || !drv_name[0])
		drv_name = "nvidia";

	for (i = 0; i < nr_types; i++) {
		struct mdev_type *t = types[i];

		if (!t || !t->sysfs_name)
			continue;
		t->parent = parent;
		t->kobj.kset = parent->mdev_types_kset;
		ret = kobject_init_and_add(&t->kobj, &vgsp_mdev_type_ktype,
					   NULL, "%s-%s", drv_name,
					   t->sysfs_name);
		if (ret)
			goto err_unwind;
		t->devices_kobj = kobject_create_and_add("devices", &t->kobj);
		if (!t->devices_kobj) {
			kobject_put(&t->kobj);
			ret = -ENOMEM;
			goto err_unwind;
		}
	}

	return 0;

err_unwind:
	while (i-- > 0) {
		struct mdev_type *t = types[i];

		if (!t)
			continue;
		if (t->devices_kobj) {
			kobject_put(t->devices_kobj);
			t->devices_kobj = NULL;
		}
		kobject_put(&t->kobj);
		t->parent = NULL;
	}
	kset_unregister(parent->mdev_types_kset);
	parent->mdev_types_kset = NULL;
	return ret;
}

void mdev_unregister_parent(struct mdev_parent *parent)
{
	struct mdev_device *mdev, *tmp;
	LIST_HEAD(to_remove);
	unsigned int i;

	if (!parent)
		return;

	down_write(&parent->unreg_sem);

	mutex_lock(&vgsp_mdev_list_lock);
	list_for_each_entry_safe(mdev, tmp, &vgsp_mdev_list, next) {
		if (mdev->type && mdev->type->parent == parent && mdev->active) {
			mdev->active = false;
			list_move_tail(&mdev->next, &to_remove);
		}
	}
	mutex_unlock(&vgsp_mdev_list_lock);

	list_for_each_entry_safe(mdev, tmp, &to_remove, next) {
		list_del(&mdev->next);
		vgsp_mdev_device_remove_common(mdev);
	}

	for (i = 0; i < parent->nr_types; i++) {
		struct mdev_type *t = parent->types ? parent->types[i] : NULL;

		if (!t)
			continue;
		if (t->devices_kobj) {
			kobject_put(t->devices_kobj);
			t->devices_kobj = NULL;
		}
		kobject_put(&t->kobj);
		t->parent = NULL;
	}

	if (parent->mdev_types_kset) {
		kset_unregister(parent->mdev_types_kset);
		parent->mdev_types_kset = NULL;
	}

	up_write(&parent->unreg_sem);
}

int vgsp_mdev_compat_init(void)
{
	int ret;

	if (vgsp_mdev_bus_registered)
		return 0;
	ret = bus_register(&vgsp_mdev_bus_type);
	if (ret) {
		pr_err("vgsp-mdev: bus_register failed: %d\n", ret);
		return ret;
	}
	vgsp_mdev_bus_registered = true;
	pr_info("vgsp-mdev: registered in-module mdev bus compat layer (CONFIG_VFIO_MDEV unset)\n");
	return 0;
}

void vgsp_mdev_compat_exit(void)
{
	if (!vgsp_mdev_bus_registered)
		return;
	bus_unregister(&vgsp_mdev_bus_type);
	vgsp_mdev_bus_registered = false;
}

#endif /* !IS_ENABLED(CONFIG_VFIO_MDEV) */
