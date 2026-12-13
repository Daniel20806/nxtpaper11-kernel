/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __TCT_TOUCH_COMMON_H__
#define __TCT_TOUCH_COMMON_H__

#include <linux/types.h>

struct tct_touch_ops {
	const char *name;
	int (*set_double_wakeup)(void *priv, bool enable);
	int (*set_grip_mode)(void *priv, int mode);
	int (*set_charger_mode)(void *priv, bool enable);
	int (*set_glove_mode)(void *priv, bool enable);
};

/*
 * Check kernel cmdline (lcm=<idx>-<name>) before touching any shared GPIO/IRQ/I2C.
 * Returns true strictly when saved_command_line contains panel_key.
 */
bool eternals11_touch_panel_match(const char *panel_key);

int tct_touch_register_ops(const struct tct_touch_ops *ops, void *priv);
void tct_touch_unregister_ops(const struct tct_touch_ops *ops);
bool tct_touch_double_wakeup_enabled(void);

#endif /* __TCT_TOUCH_COMMON_H__ */
