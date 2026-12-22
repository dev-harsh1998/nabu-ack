/*
 * Copyright (c) 2019, The Linux Foundation. All rights reserved.
 * Copyright (C) 2021 XiaoMi, Inc.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 and
 * only version 2 as published by the Free Software Foundation.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 */

#include <linux/mutex.h>
#include <linux/notifier.h>
#include <drm/drm_notifier.h>

static BLOCKING_NOTIFIER_HEAD(mi_drm_notifier_list);
static DEFINE_MUTEX(mi_drm_state_lock);
static enum drm_notifier_data mi_drm_blank_state = MI_DRM_BLANK_POWERDOWN;

int mi_drm_register_client_get_state(struct notifier_block *nb,
				     enum drm_notifier_data *state)
{
	int ret;

	mutex_lock(&mi_drm_state_lock);
	ret = blocking_notifier_chain_register(&mi_drm_notifier_list, nb);
	if (!ret && state)
		*state = mi_drm_blank_state;
	mutex_unlock(&mi_drm_state_lock);

	return ret;
}
EXPORT_SYMBOL(mi_drm_register_client_get_state);

/**
 * mi_drm_register_client - register a client notifier
 * @nb: notifier block to callback on events
 *
 * This function registers a notifier callback function
 * to msm_drm_notifier_list, which would be called when
 * received unblank/power down event.
 */
int mi_drm_register_client(struct notifier_block *nb)
{
	return mi_drm_register_client_get_state(nb, NULL);
}
EXPORT_SYMBOL(mi_drm_register_client);

/**
 * mi_drm_unregister_client - unregister a client notifier
 * @nb: notifier block to callback on events
 *
 * This function unregisters the callback function from
 * msm_drm_notifier_list.
 */
int mi_drm_unregister_client(struct notifier_block *nb)
{
	int ret;

	mutex_lock(&mi_drm_state_lock);
	ret = blocking_notifier_chain_unregister(&mi_drm_notifier_list, nb);
	mutex_unlock(&mi_drm_state_lock);

	return ret;
}
EXPORT_SYMBOL(mi_drm_unregister_client);

/**
 * mi_drm_notifier_call_chain - notify clients of drm_events
 * @val: event MSM_DRM_EARLY_EVENT_BLANK or MSM_DRM_EVENT_BLANK
 * @v: notifier data, inculde display id and display blank
 *     event(unblank or power down).
 */
int mi_drm_notifier_call_chain(unsigned long val, void *v)
{
	int ret;

	mutex_lock(&mi_drm_state_lock);
	if (v) {
		enum drm_notifier_data blank = *(enum drm_notifier_data *)v;

		if (val == MI_DRM_EVENT_BLANK &&
		    blank == MI_DRM_BLANK_UNBLANK)
			mi_drm_blank_state = MI_DRM_BLANK_UNBLANK;
		else if (val == MI_DRM_EARLY_EVENT_BLANK &&
			 blank == MI_DRM_BLANK_POWERDOWN)
			mi_drm_blank_state = MI_DRM_BLANK_POWERDOWN;
	}
	ret = blocking_notifier_call_chain(&mi_drm_notifier_list, val, v);
	mutex_unlock(&mi_drm_state_lock);

	return ret;
}
EXPORT_SYMBOL(mi_drm_notifier_call_chain);
