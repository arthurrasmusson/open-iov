/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _VGSP_COMPAT_H_
#define _VGSP_COMPAT_H_

#include <linux/version.h>

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 12, 0)
#include <linux/unaligned.h>
#include <linux/hex.h>
#ifndef no_llseek
#define no_llseek NULL
#endif
#else
#include <asm/unaligned.h>
#endif

#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 15, 0)
#ifndef timer_delete_sync
#define timer_delete_sync(t) del_timer_sync(t)
#endif
#endif

#endif /* _VGSP_COMPAT_H_ */
