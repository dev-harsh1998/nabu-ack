/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_INPUT_TOUCHPANEL_SYSFS_H
#define _LINUX_INPUT_TOUCHPANEL_SYSFS_H

#include <linux/kobject.h>

#if IS_ENABLED(CONFIG_TOUCHPANEL_SYSFS)
struct kobject *touchpanel_sysfs_get(void);
void touchpanel_sysfs_put(struct kobject *kobj);
#else
static inline struct kobject *touchpanel_sysfs_get(void)
{
	return NULL;
}

static inline void touchpanel_sysfs_put(struct kobject *kobj)
{
}
#endif

#endif /* _LINUX_INPUT_TOUCHPANEL_SYSFS_H */

