/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _VGSP_MDEV_COMPAT_H_
#define _VGSP_MDEV_COMPAT_H_

#include <linux/mdev.h>

#if IS_ENABLED(CONFIG_VFIO_MDEV)
static inline int vgsp_mdev_compat_init(void) { return 0; }
static inline void vgsp_mdev_compat_exit(void) {}
#else
int vgsp_mdev_compat_init(void);
void vgsp_mdev_compat_exit(void);
#endif

#endif /* _VGSP_MDEV_COMPAT_H_ */
