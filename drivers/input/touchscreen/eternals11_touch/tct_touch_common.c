// SPDX-License-Identifier: GPL-2.0
/*
 * Shared panel mutual-exclusion guard and /sys/class/tct_touch/tct_touch_dev
 * contract for TCL NXTPAPER 11 (eternals_11) TDDI touchscreen drivers.
 */

#include <linux/device.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/string.h>

#include "tct_touch_common.h"

static DEFINE_MUTEX(tct_touch_lock);
static struct class *tct_touch_class;
static struct device *tct_touch_dev;
static const struct tct_touch_ops *active_ops;
static void *active_priv;

static int double_wakeup_state;
static int grip_mode_state;
static int charger_mode_state;
static int glove_mode_state;

#ifdef CONFIG_MTK_FB
extern char *mtkfb_find_lcm_driver(void);
#endif

static bool eternals11_tpvendor_match(const char *panel_key)
{
	const char *arg, *end, *suffix;
	size_t token_len, suffix_len;

	if (!saved_command_line)
		return false;

	arg = strstr(saved_command_line, "driver.tpvendor=");
	if (!arg)
		return false;

	arg += strlen("driver.tpvendor=");
	end = strchr(arg, ' ');
	token_len = end ? (size_t)(end - arg) : strlen(arg);
	if (!token_len)
		return false;

	/* Compare chip suffix (e.g. "ft8205" from "eternals11_ft8205") */
	suffix = strchr(panel_key, '_');
	suffix = suffix ? suffix + 1 : panel_key;
	suffix_len = strlen(suffix);
	if (token_len < 4 || suffix_len < 4)
		return false;

	if (strncasecmp(arg, suffix, min(token_len, suffix_len)) == 0) {
		pr_info("tct_touch: matched %s via driver.tpvendor=%.*s\n",
			panel_key, (int)token_len, arg);
		return true;
	}

	return false;
}

bool eternals11_touch_panel_match(const char *panel_key)
{
	const char *lcm_arg;
#ifdef CONFIG_MTK_FB
	const char *lcm_name;
#endif

	if (!panel_key)
		return false;

#ifdef CONFIG_MTK_FB
	/* Primary source on MT8788/LK: DTB /chosen atag,videolfb LCM name */
	lcm_name = mtkfb_find_lcm_driver();
	if (lcm_name && lcm_name[0]) {
		if (strstr(lcm_name, panel_key) != NULL) {
			pr_info("tct_touch: matched %s via atag,videolfb (%s)\n",
				panel_key, lcm_name);
			return true;
		}
		return false;
	}
#endif

	if (eternals11_tpvendor_match(panel_key))
		return true;

	if (!saved_command_line)
		return false;

	lcm_arg = strstr(saved_command_line, "lcm=");
	if (!lcm_arg)
		return false;

	return strstr(lcm_arg, panel_key) != NULL;
}
EXPORT_SYMBOL_GPL(eternals11_touch_panel_match);

bool tct_touch_double_wakeup_enabled(void)
{
	return READ_ONCE(double_wakeup_state) != 0;
}
EXPORT_SYMBOL_GPL(tct_touch_double_wakeup_enabled);

static ssize_t double_wakeup_enable_show(struct device *dev,
					 struct device_attribute *attr,
					 char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "%d\n", double_wakeup_state);
}

static ssize_t double_wakeup_enable_store(struct device *dev,
					  struct device_attribute *attr,
					  const char *buf, size_t count)
{
	unsigned int val = 0;

	if (kstrtouint(buf, 10, &val))
		return -EINVAL;

	mutex_lock(&tct_touch_lock);
	double_wakeup_state = !!val;
	if (active_ops && active_ops->set_double_wakeup)
		active_ops->set_double_wakeup(active_priv, !!val);
	mutex_unlock(&tct_touch_lock);
	return count;
}

static ssize_t grip_mode_show(struct device *dev,
			      struct device_attribute *attr, char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "%d\n", grip_mode_state);
}

static ssize_t grip_mode_store(struct device *dev,
			       struct device_attribute *attr,
			       const char *buf, size_t count)
{
	int val = 0;

	if (kstrtoint(buf, 10, &val))
		return -EINVAL;

	mutex_lock(&tct_touch_lock);
	grip_mode_state = val;
	if (active_ops && active_ops->set_grip_mode)
		active_ops->set_grip_mode(active_priv, val);
	mutex_unlock(&tct_touch_lock);
	return count;
}

static ssize_t charger_mode_show(struct device *dev,
				 struct device_attribute *attr, char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "%d\n", charger_mode_state);
}

static ssize_t charger_mode_store(struct device *dev,
				  struct device_attribute *attr,
				  const char *buf, size_t count)
{
	unsigned int val = 0;

	if (kstrtouint(buf, 10, &val))
		return -EINVAL;

	mutex_lock(&tct_touch_lock);
	charger_mode_state = !!val;
	if (active_ops && active_ops->set_charger_mode)
		active_ops->set_charger_mode(active_priv, !!val);
	mutex_unlock(&tct_touch_lock);
	return count;
}

static ssize_t glove_mode_show(struct device *dev,
			       struct device_attribute *attr, char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "%d\n", glove_mode_state);
}

static ssize_t glove_mode_store(struct device *dev,
				struct device_attribute *attr,
				const char *buf, size_t count)
{
	unsigned int val = 0;

	if (kstrtouint(buf, 10, &val))
		return -EINVAL;

	mutex_lock(&tct_touch_lock);
	glove_mode_state = !!val;
	if (active_ops && active_ops->set_glove_mode)
		active_ops->set_glove_mode(active_priv, !!val);
	mutex_unlock(&tct_touch_lock);
	return count;
}

static DEVICE_ATTR_RW(double_wakeup_enable);
static DEVICE_ATTR_RW(grip_mode);
static DEVICE_ATTR_RW(charger_mode);
static DEVICE_ATTR_RW(glove_mode);

static struct attribute *tct_touch_attrs[] = {
	&dev_attr_double_wakeup_enable.attr,
	&dev_attr_grip_mode.attr,
	&dev_attr_charger_mode.attr,
	&dev_attr_glove_mode.attr,
	NULL,
};

static const struct attribute_group tct_touch_attr_group = {
	.attrs = tct_touch_attrs,
};

int tct_touch_register_ops(const struct tct_touch_ops *ops, void *priv)
{
	int ret = 0;

	mutex_lock(&tct_touch_lock);
	if (!tct_touch_class) {
		tct_touch_class = class_create(THIS_MODULE, "tct_touch");
		if (IS_ERR(tct_touch_class)) {
			ret = PTR_ERR(tct_touch_class);
			tct_touch_class = NULL;
			goto out;
		}
		tct_touch_dev = device_create(tct_touch_class, NULL, 0, NULL,
					      "tct_touch_dev");
		if (IS_ERR(tct_touch_dev)) {
			ret = PTR_ERR(tct_touch_dev);
			tct_touch_dev = NULL;
			class_destroy(tct_touch_class);
			tct_touch_class = NULL;
			goto out;
		}
		ret = sysfs_create_group(&tct_touch_dev->kobj,
					 &tct_touch_attr_group);
		if (ret) {
			device_unregister(tct_touch_dev);
			tct_touch_dev = NULL;
			class_destroy(tct_touch_class);
			tct_touch_class = NULL;
			goto out;
		}
	}
	active_ops = ops;
	active_priv = priv;
	pr_info("tct_touch: registered active driver %s\n",
		ops ? ops->name : "unknown");
out:
	mutex_unlock(&tct_touch_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(tct_touch_register_ops);

void tct_touch_unregister_ops(const struct tct_touch_ops *ops)
{
	mutex_lock(&tct_touch_lock);
	if (active_ops == ops) {
		active_ops = NULL;
		active_priv = NULL;
	}
	mutex_unlock(&tct_touch_lock);
}
EXPORT_SYMBOL_GPL(tct_touch_unregister_ops);

MODULE_DESCRIPTION("TCL NXTPAPER 11 Shared Touch Panel Guard and Sysfs");
MODULE_LICENSE("GPL v2");
