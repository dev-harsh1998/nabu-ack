#include <linux/delay.h>
#include <linux/err.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/gpio/machine.h>
#include <linux/gpio/consumer.h>
#include <linux/input.h>
#include <linux/input/touchpanel-sysfs.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>
#include <linux/pinctrl/consumer.h>
#include <linux/pm.h>
#include <linux/pm_runtime.h>
#include <linux/of.h>
#include <linux/slab.h>
#include <linux/device.h>
#include <linux/sysfs.h>
#include <linux/workqueue.h>
#include "xiaomi_keyboard.h"
#include <linux/gpio_keys.h>
#include <linux/notifier.h>
#include <linux/input/usbkbd-xiaomi.h>

static struct xiaomi_keyboard_data *mdata;

static ssize_t keyboard_show(struct kobject *kobj,
			     struct kobj_attribute *attr, char *buf)
{
	bool enabled;

	if (!mdata)
		return -ENODEV;

	mutex_lock(&mdata->lock);
	enabled = mdata->user_enabled;
	mutex_unlock(&mdata->lock);

	return sysfs_emit(buf, "%d\n", enabled ? 1 : 0);
}

static ssize_t keyboard_store(struct kobject *kobj,
			      struct kobj_attribute *attr,
			      const char *buf, size_t count)
{
	bool enable;

	if (!mdata)
		return -ENODEV;

	if (kstrtobool(buf, &enable))
		return -EINVAL;

	mutex_lock(&mdata->lock);
	mdata->user_enabled = enable;
	mutex_unlock(&mdata->lock);

	schedule_work(&mdata->state_work);
	flush_work(&mdata->state_work);

	return count;
}

static struct kobj_attribute keyboard_attr = __ATTR_RW(keyboard);

static irqreturn_t xiaomi_keyboard_irq_func(int irq, void *data)
{
	struct xiaomi_keyboard_data *kbdata = data;

	pm_wakeup_event(&kbdata->pdev->dev, 500);
	return IRQ_HANDLED;
}

static int xiaomi_keyboard_setup_gpio(struct xiaomi_keyboard_platdata *pdata)
{
	int ret, irq;

	if (!pdata) {
		MI_KB_ERR("xiaomi keyboard platdata is NULL\n");
		return -EINVAL;
	}

	ret = gpiod_direction_output(pdata->rst_gpio, 1);
	if (ret) {
		MI_KB_ERR("Failed to set rst gpio direction\n");
		return ret;
	}

	irq = gpiod_to_irq(pdata->in_irq_gpio);
	if (irq < 0) {
		MI_KB_ERR("failed to get irq from gpio (%d)\n", irq);
		gpiod_direction_output(pdata->rst_gpio, 0);
		return irq;
	}

	ret = request_threaded_irq(irq, NULL, xiaomi_keyboard_irq_func,
				   IRQF_TRIGGER_RISING | IRQF_ONESHOT,
				   "MiKB-IRQ", mdata);
	if (ret != 0) {
		MI_KB_ERR("request threaded irq failed (%d)\n", ret);
		gpiod_direction_output(pdata->rst_gpio, 0);
		return ret;
	}

	mdata->irq = irq;
	return 0;
}

static int xiaomi_keyboard_resetup_gpio(struct xiaomi_keyboard_platdata *pdata)
{
	int ret = 0;

	if (!mdata || !pdata) {
		MI_KB_ERR("mdata or pdata not ready, return!");
		return -EINVAL;
	}

	if (mdata->irq > 0) {
		if (mdata->irq_wake_enabled) {
			disable_irq_wake(mdata->irq);
			mdata->irq_wake_enabled = false;
		}
		free_irq(mdata->irq, mdata);
		mdata->irq = 0;
	}

	ret = gpiod_direction_output(pdata->rst_gpio, 0);
	if (ret)
		MI_KB_ERR("Failed to set rst_gpio to output low\n");

	return ret;
}

#ifdef CONFIG_OF
static int xiaomi_keyboard_parse_dt(struct device *dev)
{
	struct xiaomi_keyboard_platdata *pdata;

	pdata = mdata->pdata;

	pdata->rst_gpio = devm_gpiod_get(dev, "xiaomi-keyboard,rst", GPIOD_OUT_LOW);
	if (IS_ERR(pdata->rst_gpio)) {
		MI_KB_ERR("failed to get rst gpio\n");
		return PTR_ERR(pdata->rst_gpio);
	}
	MI_KB_INFO("xiaomi-kb,reset-gpio=%d\n", desc_to_gpio(pdata->rst_gpio));

	pdata->in_irq_gpio = devm_gpiod_get(dev, "xiaomi-keyboard,in-irq", GPIOD_IN);
	if (IS_ERR(pdata->in_irq_gpio)) {
		MI_KB_ERR("failed to get in-irq gpio\n");
		return PTR_ERR(pdata->in_irq_gpio);
	}
	MI_KB_INFO("xiaomi-kb,in-irq-gpio=%d\n", desc_to_gpio(pdata->in_irq_gpio));

	pdata->vdd_gpio = devm_gpiod_get(dev, "xiaomi-keyboard,vdd", GPIOD_OUT_LOW);
	if (IS_ERR(pdata->vdd_gpio)) {
		MI_KB_ERR("failed to get vdd gpio\n");
		return PTR_ERR(pdata->vdd_gpio);
	}
	MI_KB_INFO("xiaomi-kb,vdd-gpio=%d\n", desc_to_gpio(pdata->vdd_gpio));

	return 0;
}
#else
static int xiaomi_keyboard_parse_dt(struct device *dev)
{
	MI_KB_ERR("Xiaomi Keyboard dev is not defined\n");
	return -EINVAL;
}
#endif

static int xiaomi_keyboard_pinctrl_init(struct device *dev)
{
	int ret = 0;

	mdata->pinctrl = devm_pinctrl_get(dev);
	if (IS_ERR_OR_NULL(mdata->pinctrl)) {
		MI_KB_ERR("Failed to get pinctrl, please check dts\n");
		ret = PTR_ERR(mdata->pinctrl);
		goto err_pinctrl_get;
	}
	mdata->pins_active =
		pinctrl_lookup_state(mdata->pinctrl, "pm_kb_active");
	if (IS_ERR_OR_NULL(mdata->pins_active)) {
		MI_KB_ERR("Pin state [active] not found\n");
		ret = PTR_ERR(mdata->pins_active);
		goto err_pinctrl_lookup;
	}

	mdata->pins_suspend =
		pinctrl_lookup_state(mdata->pinctrl, "pm_kb_suspend");
	if (IS_ERR_OR_NULL(mdata->pins_suspend)) {
		MI_KB_ERR("Pin state [suspend] not found\n");
		ret = PTR_ERR(mdata->pins_suspend);
		goto err_pinctrl_lookup;
	}

	return 0;
err_pinctrl_lookup:
	if (mdata->pinctrl) {
		devm_pinctrl_put(mdata->pinctrl);
		mdata->pinctrl = NULL;
	}
err_pinctrl_get:
	return ret;
}

static int xiaomi_keyboard_power_on(void)
{
	int ret = 0;
	struct xiaomi_keyboard_platdata *pdata = mdata->pdata;

	MI_KB_INFO("Power On\n");

	ret = gpiod_direction_output(pdata->vdd_gpio, 1);
	if (ret)
		MI_KB_ERR("Failed to set vdd gpio direction\n");

	return ret;
}

static void xiaomi_keyboard_power_off(void)
{
	struct xiaomi_keyboard_platdata *pdata = mdata->pdata;

	MI_KB_INFO("Power Off\n");
	gpiod_direction_output(pdata->vdd_gpio, 0);
}

static int xiaomi_keyboard_pm_prepare(struct device *dev)
{
	if (!mdata)
		return 0;

	/*
	 * Finish pending transitions while USB/HID are still awake, then
	 * latch dev_pm_suspended so a late lid IRQ cannot race dpm_suspend().
	 */
	flush_work(&mdata->state_work);
	mutex_lock(&mdata->lock);
	mdata->dev_pm_suspended = true;
	mutex_unlock(&mdata->lock);
	flush_work(&mdata->state_work);

	return 0;
}

static int xiaomi_keyboard_pm_suspend(struct device *dev)
{
	if (!mdata)
		return 0;

	mutex_lock(&mdata->lock);
	if (device_may_wakeup(dev) && mdata->powered_on && mdata->irq > 0 &&
	    !mdata->irq_wake_enabled) {
		if (enable_irq_wake(mdata->irq)) {
			MI_KB_ERR("enable irq wake failed\n");
		} else {
			mdata->irq_wake_enabled = true;
		}
	}
	mutex_unlock(&mdata->lock);
	return 0;
}

static int xiaomi_keyboard_pm_resume(struct device *dev)
{
	if (!mdata)
		return 0;

	mutex_lock(&mdata->lock);
	if (mdata->irq_wake_enabled) {
		if (mdata->irq > 0)
			disable_irq_wake(mdata->irq);
		mdata->irq_wake_enabled = false;
	}
	mutex_unlock(&mdata->lock);
	return 0;
}

static void xiaomi_keyboard_pm_complete(struct device *dev)
{
	bool need_work;

	if (!mdata)
		return;

	mutex_lock(&mdata->lock);
	mdata->dev_pm_suspended = false;
	need_work = (mdata->user_enabled && !mdata->lid_is_closed) !=
		    mdata->powered_on;
	mutex_unlock(&mdata->lock);

	if (need_work)
		schedule_work(&mdata->state_work);
}

static const struct dev_pm_ops xiaomi_keyboard_pm_ops = {
	.prepare = xiaomi_keyboard_pm_prepare,
	.complete = xiaomi_keyboard_pm_complete,
	.suspend = xiaomi_keyboard_pm_suspend,
	.resume = xiaomi_keyboard_pm_resume,
};

/* Called with mdata->lock held */
static void keyboard_pinctrl_apply_locked(bool active)
{
	struct pinctrl_state *state;
	int ret;

	state = active ? mdata->pins_active : mdata->pins_suspend;
	ret = pinctrl_select_state(mdata->pinctrl, state);
	if (ret < 0)
		MI_KB_ERR("Set %s pin state error: %d\n",
			  active ? "active" : "suspend", ret);
}

/*
 * Bring the hardware to the state described by user_enabled,
 * lid_is_closed and dev_pm_suspended. Called with mdata->lock held.
 */
static void keyboard_apply_state_locked(void)
{
	bool on = mdata->user_enabled && !mdata->lid_is_closed;
	int ret;

	if (mdata->dev_pm_suspended)
		return;

	if (on && !mdata->powered_on) {
		ret = xiaomi_keyboard_power_on();
		if (ret) {
			MI_KB_ERR("Init 3.3V power failed\n");
			return;
		}
		msleep(1);
		ret = xiaomi_keyboard_setup_gpio(mdata->pdata);
		if (ret) {
			MI_KB_ERR("setup gpio failed\n");
			xiaomi_keyboard_power_off();
			return;
		}
		msleep(2);

		keyboard_pinctrl_apply_locked(true);
		mdata->powered_on = true;
		xiaomi_keyboard_connection_change(true);
	} else if (!on && mdata->powered_on) {
		xiaomi_keyboard_connection_change(false);
		keyboard_pinctrl_apply_locked(false);
		ret = xiaomi_keyboard_resetup_gpio(mdata->pdata);
		if (ret < 0)
			MI_KB_ERR("resetup gpio failed\n");
		xiaomi_keyboard_power_off();
		mdata->powered_on = false;
	}
}

static void keyboard_state_work(struct work_struct *work)
{
	struct xiaomi_keyboard_data *data =
		container_of(work, struct xiaomi_keyboard_data, state_work);

	mutex_lock(&data->lock);
	keyboard_apply_state_locked();
	mutex_unlock(&data->lock);
}

static int xiaomi_keyboard_lid_notifier_callback(struct notifier_block *self,
						 unsigned long code,
						 void *state)
{
	struct xiaomi_keyboard_data *kbdata =
		container_of(self, struct xiaomi_keyboard_data, lid_notif);
	bool lid_is_closed;
	bool changed = false;

	if (code != SW_LID || !state)
		return NOTIFY_DONE;

	lid_is_closed = *(int *)state;
	mutex_lock(&kbdata->lock);
	if (lid_is_closed != kbdata->lid_is_closed) {
		kbdata->lid_is_closed = lid_is_closed;
		changed = true;
	}
	mutex_unlock(&kbdata->lock);

	if (changed) {
		MI_KB_INFO("lid state: %s\n",
			   lid_is_closed ? "closed" : "open");
		schedule_work(&kbdata->state_work);
	}

	return NOTIFY_OK;
}

/*******************************************************
Description:
	xiami pad keyboard driver probe function.

return:
	Executive outcomes. 0---succeed. negative---failed
*******************************************************/
static int xiaomi_keyboard_probe(struct platform_device *pdev)
{
	struct xiaomi_keyboard_platdata *pdata;
	int ret = 0;
	mdata = kzalloc(sizeof(struct xiaomi_keyboard_data), GFP_KERNEL);
	if (!mdata) {
		MI_KB_ERR("Alloc Memory for xiaomi_keyboard_data failed\n");
		return -ENOMEM;
	}

	mdata->pdev = pdev;
	mutex_init(&mdata->lock);
	INIT_WORK(&mdata->state_work, keyboard_state_work);

	pdata = devm_kzalloc(&pdev->dev,
			     sizeof(struct xiaomi_keyboard_platdata),
			     GFP_KERNEL);
	if (!pdata) {
		MI_KB_ERR("Alloc Memory for xiaomi_keyboard_platdata failed\n");
		ret = -ENOMEM;
		goto err_free_mdata;
	}

	mdata->pdata = pdata;

	ret = xiaomi_keyboard_parse_dt(&pdev->dev);
	if (ret) {
		MI_KB_ERR("parse device tree failed\n");
		goto err_free_mdata;
	}

	ret = xiaomi_keyboard_pinctrl_init(&pdev->dev);
	if (ret) {
		MI_KB_ERR("Pinctrl init failed\n");
		goto err_free_mdata;
	}

	mdata->powered_on = false;
	mdata->lid_is_closed = false;
	mdata->user_enabled = false;
	mdata->irq = 0;
	mdata->irq_wake_enabled = false;
	mdata->dev_pm_suspended = false;

	mutex_lock(&mdata->lock);
	keyboard_pinctrl_apply_locked(false);
	mutex_unlock(&mdata->lock);

	device_init_wakeup(&pdev->dev, true);

	mdata->lid_notif.notifier_call = xiaomi_keyboard_lid_notifier_callback;
	ret = gpio_keys_lid_notifier_register(&mdata->lid_notif);
	if (ret) {
		MI_KB_ERR("register lid_notifier failed. ret=%d\n", ret);
		goto err_wakeup_fini;
	}

	mdata->tp_kobj = touchpanel_sysfs_get();
	if (!mdata->tp_kobj) {
		MI_KB_ERR("failed to get /sys/touchpanel kobject\n");
		ret = -ENODEV;
		goto err_lid_notif_unreg;
	}

	ret = sysfs_create_file(mdata->tp_kobj, &keyboard_attr.attr);
	if (ret < 0) {
		MI_KB_ERR("Create /sys/touchpanel/keyboard failed (%d)\n", ret);
		goto err_put_tp_kobj;
	}

	return 0;

err_put_tp_kobj:
	touchpanel_sysfs_put(mdata->tp_kobj);
	mdata->tp_kobj = NULL;
err_lid_notif_unreg:
	gpio_keys_lid_notifier_unregister(&mdata->lid_notif);
err_wakeup_fini:
	device_init_wakeup(&pdev->dev, false);
	cancel_work_sync(&mdata->state_work);
err_free_mdata:
	mutex_destroy(&mdata->lock);
	kfree(mdata);
	mdata = NULL;
	MI_KB_ERR("Failed\n");
	return ret;
}

static void xiaomi_keyboard_teardown(struct platform_device *pdev)
{
	if (!mdata)
		return;

	if (mdata->tp_kobj) {
		sysfs_remove_file(mdata->tp_kobj, &keyboard_attr.attr);
		touchpanel_sysfs_put(mdata->tp_kobj);
		mdata->tp_kobj = NULL;
	}

	gpio_keys_lid_notifier_unregister(&mdata->lid_notif);
	cancel_work_sync(&mdata->state_work);

	mutex_lock(&mdata->lock);
	if (mdata->powered_on) {
		xiaomi_keyboard_connection_change(false);
		keyboard_pinctrl_apply_locked(false);
		if (xiaomi_keyboard_resetup_gpio(mdata->pdata) < 0)
			MI_KB_ERR("resetup gpio failed\n");
		mdata->powered_on = false;
	}
	xiaomi_keyboard_power_off();
	mutex_unlock(&mdata->lock);

	device_init_wakeup(&pdev->dev, false);
}

static void xiaomi_keyboard_remove(struct platform_device *pdev)
{
	xiaomi_keyboard_teardown(pdev);
	if (mdata) {
		mutex_destroy(&mdata->lock);
		kfree(mdata);
		mdata = NULL;
	}
}

static void xiaomi_keyboard_shutdown(struct platform_device *pdev)
{
	xiaomi_keyboard_teardown(pdev);
}

#ifdef CONFIG_OF
static const struct of_device_id xiaomi_keyboard_dt_match[] = {
	{ .compatible = "xiaomi,keyboard" },
	{},
};
MODULE_DEVICE_TABLE(of, xiaomi_keyboard_dt_match);
#endif

static const struct platform_device_id xiaomi_keyboard_driver_ids[] = {
	{
		.name = "xiaomi-keyboard",
		.driver_data = 0,
	},
	{}
};
MODULE_DEVICE_TABLE(platform, xiaomi_keyboard_driver_ids);

static struct platform_driver xiaomi_keyboard_driver = {
	.probe        = xiaomi_keyboard_probe,
	.remove       = xiaomi_keyboard_remove,
	.shutdown     = xiaomi_keyboard_shutdown,
	.driver       = {
		.name = "xiaomi-keyboard",
		.of_match_table = of_match_ptr(xiaomi_keyboard_dt_match),
		.pm = &xiaomi_keyboard_pm_ops,
	},
	.id_table     = xiaomi_keyboard_driver_ids,
};

module_platform_driver(xiaomi_keyboard_driver);

MODULE_DESCRIPTION("Xiaomi Keyboard Control-driver");
MODULE_AUTHOR("Tonghui Wang<wangtonghui@xiaomi.com>");
MODULE_LICENSE("GPL");
