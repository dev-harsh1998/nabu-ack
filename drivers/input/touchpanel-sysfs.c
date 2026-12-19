// SPDX-License-Identifier: GPL-2.0-only
#include <linux/export.h>
#include <linux/init.h>
#include <linux/kobject.h>
#include <linux/input/touchpanel-sysfs.h>

static struct kobject *touchpanel_kobj;

struct kobject *touchpanel_sysfs_get(void)
{
	return kobject_get(touchpanel_kobj);
}
EXPORT_SYMBOL_GPL(touchpanel_sysfs_get);

void touchpanel_sysfs_put(struct kobject *kobj)
{
	kobject_put(kobj);
}
EXPORT_SYMBOL_GPL(touchpanel_sysfs_put);

static int __init touchpanel_sysfs_init(void)
{
	touchpanel_kobj = kobject_create_and_add("touchpanel", NULL);
	if (!touchpanel_kobj)
		return -ENOMEM;

	return 0;
}
subsys_initcall(touchpanel_sysfs_init);

