// SPDX-License-Identifier: GPL-2.0
/*
 * FSA4480 / HL5280 USB Type-C analog audio switch driver.
 * Wired to MT6370 TCPC ("type_c_port0") and MT6358 ACCDET
 * (accdet_eint_callback_wrapper) per TCL NXTPAPER 11 stock contract.
 */

#include <linux/delay.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/gpio.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/notifier.h>
#include <linux/of.h>
#include <linux/of_gpio.h>
#include <linux/pm_wakeup.h>
#include <linux/regmap.h>
#include <linux/slab.h>
#include <linux/workqueue.h>

#include "fsa4480-i2c.h"
#include "../tcpc/inc/tcpm.h"

#define FSA4480_REG_DEVICE_ID		0x00
#define FSA4480_REG_SWITCH_SETTINGS	0x04
#define FSA4480_REG_SWITCH_CONTROL	0x05
#define FSA4480_REG_SWITCH_STATUS0	0x06
#define FSA4480_REG_SWITCH_STATUS1	0x07
#define FSA4480_REG_SLOW_L		0x08
#define FSA4480_REG_SLOW_R		0x09
#define FSA4480_REG_SLOW_MIC		0x0A
#define FSA4480_REG_SLOW_SENSE		0x0B
#define FSA4480_REG_SLOW_GND		0x0C
#define FSA4480_REG_DELAY_L_R		0x0D
#define FSA4480_REG_DELAY_L_MIC		0x0E
#define FSA4480_REG_DELAY_L_SENSE	0x0F
#define FSA4480_REG_DELAY_L_AGND	0x10
#define FSA4480_REG_FUNC_ENABLE		0x12
#define FSA4480_REG_JACK_STATUS		0x17
#define FSA4480_REG_RESET		0x1E
#define FSA4480_REG_CURRENT_SRC		0x1F

#define HL5280_DEVICE_ID		0x49

extern void accdet_eint_callback_wrapper(int plug_state);

struct fsa4480_reg_val {
	u16 reg;
	u8 val;
};

struct fsa4480_priv {
	struct regmap *regmap;
	struct device *dev;
	struct tcpc_device *tcpc_dev;
	struct notifier_block pd_nb;
	struct work_struct usbc_analog_work;
	struct blocking_notifier_head fsa4480_notifier;
	struct mutex notification_lock;
	int hs_det_gpio;
	int is_hl5280;
	u8 plug_state;
};

static const struct regmap_config fsa4480_regmap_config = {
	.reg_bits = 8,
	.val_bits = 8,
	.max_register = FSA4480_REG_CURRENT_SRC,
};

/* Exact 11-entry default table verified from stock.elf @ 0xffffff80094f1d08 */
static const struct fsa4480_reg_val fsa4480_reg_i2c_defaults[] = {
	{ FSA4480_REG_SLOW_L,		0x00 },
	{ FSA4480_REG_SLOW_R,		0x00 },
	{ FSA4480_REG_SLOW_MIC,		0x00 },
	{ FSA4480_REG_SLOW_SENSE,	0x00 },
	{ FSA4480_REG_SLOW_GND,		0x00 },
	{ FSA4480_REG_DELAY_L_R,	0x00 },
	{ FSA4480_REG_DELAY_L_MIC,	0x00 },
	{ FSA4480_REG_DELAY_L_SENSE,	0x00 },
	{ FSA4480_REG_DELAY_L_AGND,	0x09 },
	{ FSA4480_REG_SWITCH_SETTINGS,	0x98 },
	{ FSA4480_REG_SWITCH_CONTROL,	0x18 },
};

static void fsa4480_usbc_update_settings(struct fsa4480_priv *fsa_priv,
					 u32 switch_control, u32 switch_enable)
{
	if (!fsa_priv || !fsa_priv->regmap)
		return;

	regmap_write(fsa_priv->regmap, FSA4480_REG_SWITCH_SETTINGS, 0x80);
	usleep_range(50, 55);
	regmap_write(fsa_priv->regmap, FSA4480_REG_SWITCH_SETTINGS,
		     switch_enable);
	usleep_range(50, 55);
	regmap_write(fsa_priv->regmap, FSA4480_REG_SWITCH_CONTROL,
		     switch_control);
}

static void fsa4480_dump_reg(struct fsa4480_priv *fsa_priv)
{
	u32 val = 0;

	if (!fsa_priv || !fsa_priv->regmap)
		return;

	if (regmap_read(fsa_priv->regmap, FSA4480_REG_SWITCH_SETTINGS, &val) == 0)
		dev_dbg(fsa_priv->dev, "reg[0x04]=0x%02x\n", val);
	if (regmap_read(fsa_priv->regmap, FSA4480_REG_SWITCH_CONTROL, &val) == 0)
		dev_dbg(fsa_priv->dev, "reg[0x05]=0x%02x\n", val);
	if (regmap_read(fsa_priv->regmap, FSA4480_REG_JACK_STATUS, &val) == 0)
		dev_dbg(fsa_priv->dev, "reg[0x17]=0x%02x\n", val);
}

static int fsa4480_usbc_analog_setup_switches(struct fsa4480_priv *fsa_priv)
{
	u32 jack_status = 0;
	int plug;

	if (!fsa_priv || !fsa_priv->dev)
		return -EINVAL;

	mutex_lock(&fsa_priv->notification_lock);
	dev_info(fsa_priv->dev, "%s: plug_state %d\n",
		 __func__, fsa_priv->plug_state);

	if (fsa_priv->plug_state) {
		fsa4480_usbc_update_settings(fsa_priv, 0x00, 0x9f);
		regmap_write(fsa_priv->regmap, FSA4480_REG_CURRENT_SRC, 0x07);
		usleep_range(1000, 1005);
		regmap_write(fsa_priv->regmap, FSA4480_REG_FUNC_ENABLE, 0x45);
		usleep_range(10000, 10005);
		regmap_read(fsa_priv->regmap, FSA4480_REG_JACK_STATUS,
			    &jack_status);
		dev_info(fsa_priv->dev, "%s: reg[0x17]=0x%x\n",
			 __func__, jack_status);

		if (jack_status == 0x01) {
			dev_info(fsa_priv->dev, "%s: use 100uA detect again\n",
				 __func__);
			fsa4480_usbc_update_settings(fsa_priv, 0x00, 0x9f);
			regmap_write(fsa_priv->regmap,
				     FSA4480_REG_CURRENT_SRC, 0x01);
			usleep_range(1000, 1005);
			regmap_write(fsa_priv->regmap,
				     FSA4480_REG_FUNC_ENABLE, 0x45);
			usleep_range(10000, 10005);
			regmap_read(fsa_priv->regmap, FSA4480_REG_JACK_STATUS,
				    &jack_status);
			dev_info(fsa_priv->dev, "%s: reg[0x17]=0x%x\n",
				 __func__, jack_status);
		}

		if (jack_status & BIT(1)) {
			dev_info(fsa_priv->dev,
				 "%s: set mic to sbu2 for 3 pole\n", __func__);
			fsa4480_usbc_update_settings(fsa_priv, 0x00, 0x9f);
			usleep_range(4000, 4005);
		}

		if (gpio_is_valid(fsa_priv->hs_det_gpio))
			gpio_set_value_cansleep(fsa_priv->hs_det_gpio, 1);
		plug = 1;
	} else {
		if (gpio_is_valid(fsa_priv->hs_det_gpio))
			gpio_set_value_cansleep(fsa_priv->hs_det_gpio, 0);
		fsa4480_usbc_update_settings(fsa_priv, 0x18, 0x98);
		plug = 0;
	}

	fsa4480_dump_reg(fsa_priv);
	accdet_eint_callback_wrapper(plug);
	mutex_unlock(&fsa_priv->notification_lock);
	return 0;
}

static void fsa4480_usbc_analog_work_fn(struct work_struct *work)
{
	struct fsa4480_priv *fsa_priv =
		container_of(work, struct fsa4480_priv, usbc_analog_work);

	if (!fsa_priv)
		return;

	fsa4480_usbc_analog_setup_switches(fsa_priv);
	pm_relax(fsa_priv->dev);
}

static int fsa4480_usbc_event_changed(struct notifier_block *nb,
				      unsigned long evt, void *ptr)
{
	struct fsa4480_priv *fsa_priv =
		container_of(nb, struct fsa4480_priv, pd_nb);
	struct tcp_notify *noti = ptr;

	if (!fsa_priv || !fsa_priv->dev || !noti)
		return NOTIFY_OK;

	dev_info(fsa_priv->dev, "%s: typeC event: %lu\n", __func__, evt);

	if (evt != TCP_NOTIFY_TYPEC_STATE)
		return NOTIFY_OK;

	dev_info(fsa_priv->dev, "%s: old_state: %d, new_state: %d\n",
		 __func__, noti->typec_state.old_state,
		 noti->typec_state.new_state);

	if (noti->typec_state.old_state == TYPEC_UNATTACHED &&
	    noti->typec_state.new_state == TYPEC_ATTACHED_AUDIO) {
		dev_info(fsa_priv->dev, "%s: audio plug in\n", __func__);
		fsa_priv->plug_state = 1;
		pm_stay_awake(fsa_priv->dev);
		schedule_work(&fsa_priv->usbc_analog_work);
	} else if (noti->typec_state.old_state == TYPEC_ATTACHED_AUDIO &&
		   noti->typec_state.new_state == TYPEC_UNATTACHED) {
		dev_info(fsa_priv->dev, "%s: audio plug out\n", __func__);
		fsa_priv->plug_state = 0;
		pm_stay_awake(fsa_priv->dev);
		schedule_work(&fsa_priv->usbc_analog_work);
	}

	return NOTIFY_OK;
}

int fsa4480_reg_notifier(struct notifier_block *nb, struct device_node *node)
{
	struct i2c_client *client;
	struct fsa4480_priv *fsa_priv;

	if (!node || !nb)
		return -EINVAL;

	client = of_find_i2c_device_by_node(node);
	if (!client)
		return -EINVAL;

	fsa_priv = i2c_get_clientdata(client);
	if (!fsa_priv)
		return -EINVAL;

	return blocking_notifier_chain_register(&fsa_priv->fsa4480_notifier, nb);
}
EXPORT_SYMBOL_GPL(fsa4480_reg_notifier);

int fsa4480_unreg_notifier(struct notifier_block *nb, struct device_node *node)
{
	struct i2c_client *client;
	struct fsa4480_priv *fsa_priv;

	if (!node || !nb)
		return -EINVAL;

	client = of_find_i2c_device_by_node(node);
	if (!client)
		return -EINVAL;

	fsa_priv = i2c_get_clientdata(client);
	if (!fsa_priv)
		return -EINVAL;

	return blocking_notifier_chain_unregister(&fsa_priv->fsa4480_notifier, nb);
}
EXPORT_SYMBOL_GPL(fsa4480_unreg_notifier);

int fsa4480_switch_event(struct device_node *node, enum fsa_function event)
{
	struct i2c_client *client;
	struct fsa4480_priv *fsa_priv;
	u32 switch_control = 0;

	if (!node)
		return -EINVAL;

	client = of_find_i2c_device_by_node(node);
	if (!client)
		return -EINVAL;

	fsa_priv = i2c_get_clientdata(client);
	if (!fsa_priv || !fsa_priv->regmap)
		return -EINVAL;

	switch (event) {
	case FSA_MIC_GND_SWAP:
		regmap_read(fsa_priv->regmap, FSA4480_REG_SWITCH_CONTROL,
			    &switch_control);
		if ((switch_control & 0x07) == 0x07)
			switch_control = 0x0;
		else
			switch_control = 0x7;
		fsa4480_usbc_update_settings(fsa_priv, switch_control, 0x9f);
		break;
	case FSA_USBC_ORIENTATION_CC1:
		fsa4480_usbc_update_settings(fsa_priv, 0x18, 0xf8);
		break;
	case FSA_USBC_ORIENTATION_CC2:
		fsa4480_usbc_update_settings(fsa_priv, 0x78, 0xf8);
		break;
	case FSA_USBC_DISPLAYPORT_DISCONNECTED:
		fsa4480_usbc_update_settings(fsa_priv, 0x18, 0x98);
		break;
	default:
		break;
	}
	return 0;
}
EXPORT_SYMBOL_GPL(fsa4480_switch_event);

static int fsa4480_probe(struct i2c_client *i2c,
			 const struct i2c_device_id *id)
{
	struct fsa4480_priv *fsa_priv;
	u32 dev_id = 0;
	int i, rc;

	fsa_priv = devm_kzalloc(&i2c->dev, sizeof(*fsa_priv), GFP_KERNEL);
	if (!fsa_priv)
		return -ENOMEM;

	fsa_priv->dev = &i2c->dev;
	fsa_priv->hs_det_gpio = -EINVAL;

	if (i2c->dev.of_node) {
		fsa_priv->hs_det_gpio = of_get_named_gpio(i2c->dev.of_node,
							  "hs-det-gpio", 0);
		if (gpio_is_valid(fsa_priv->hs_det_gpio)) {
			rc = gpio_request_one(fsa_priv->hs_det_gpio,
					      GPIOF_OUT_INIT_LOW,
					      "fsa4480_hs_det");
			if (rc) {
				dev_warn(fsa_priv->dev,
					 "request hs-det-gpio %d failed: %d\n",
					 fsa_priv->hs_det_gpio, rc);
				fsa_priv->hs_det_gpio = -EINVAL;
			}
		}
	}

	fsa_priv->regmap = devm_regmap_init_i2c(i2c, &fsa4480_regmap_config);
	if (IS_ERR_OR_NULL(fsa_priv->regmap)) {
		rc = fsa_priv->regmap ? PTR_ERR(fsa_priv->regmap) : -EINVAL;
		dev_err(fsa_priv->dev, "failed to initialize regmap: %d\n", rc);
		goto err_gpio;
	}

	for (i = 0; i < ARRAY_SIZE(fsa4480_reg_i2c_defaults); i++) {
		rc = regmap_write(fsa_priv->regmap,
				  fsa4480_reg_i2c_defaults[i].reg,
				  fsa4480_reg_i2c_defaults[i].val);
		if (rc) {
			dev_err(fsa_priv->dev,
				"init reg 0x%02x failed (%d), aborting probe\n",
				fsa4480_reg_i2c_defaults[i].reg, rc);
			goto err_gpio;
		}
	}

	rc = regmap_read(fsa_priv->regmap, FSA4480_REG_DEVICE_ID, &dev_id);
	if (rc) {
		dev_err(fsa_priv->dev, "read device id failed: %d\n", rc);
		goto err_gpio;
	}
	fsa_priv->is_hl5280 = (dev_id == HL5280_DEVICE_ID);
	dev_info(fsa_priv->dev, "device id=0x%02x (%s)\n",
		 dev_id, fsa_priv->is_hl5280 ? "HL5280" : "FSA4480");

	fsa_priv->tcpc_dev = tcpc_dev_get_by_name("type_c_port0");
	if (!fsa_priv->tcpc_dev) {
		dev_warn(fsa_priv->dev,
			 "tcpc type_c_port0 not ready, deferring probe\n");
		rc = -EPROBE_DEFER;
		goto err_gpio;
	}

	mutex_init(&fsa_priv->notification_lock);
	BLOCKING_INIT_NOTIFIER_HEAD(&fsa_priv->fsa4480_notifier);
	INIT_WORK(&fsa_priv->usbc_analog_work, fsa4480_usbc_analog_work_fn);
	i2c_set_clientdata(i2c, fsa_priv);

	fsa_priv->pd_nb.notifier_call = fsa4480_usbc_event_changed;
	rc = register_tcp_dev_notifier(fsa_priv->tcpc_dev, &fsa_priv->pd_nb,
				       TCP_NOTIFY_TYPE_ALL);
	if (rc < 0) {
		dev_err(fsa_priv->dev,
			"register_tcp_dev_notifier failed: %d\n", rc);
		goto err_gpio;
	}

	device_init_wakeup(fsa_priv->dev, true);
	dev_info(fsa_priv->dev, "probe success\n");
	return 0;

err_gpio:
	if (gpio_is_valid(fsa_priv->hs_det_gpio))
		gpio_free(fsa_priv->hs_det_gpio);
	return rc;
}

static int fsa4480_remove(struct i2c_client *i2c)
{
	struct fsa4480_priv *fsa_priv = i2c_get_clientdata(i2c);

	if (!fsa_priv)
		return 0;

	if (fsa_priv->tcpc_dev)
		unregister_tcp_dev_notifier(fsa_priv->tcpc_dev,
					    &fsa_priv->pd_nb,
					    TCP_NOTIFY_TYPE_ALL);
	cancel_work_sync(&fsa_priv->usbc_analog_work);
	fsa4480_usbc_update_settings(fsa_priv, 0x18, 0x98);
	if (gpio_is_valid(fsa_priv->hs_det_gpio))
		gpio_free(fsa_priv->hs_det_gpio);
	return 0;
}

static void fsa4480_i2c_shutdown(struct i2c_client *i2c)
{
	struct fsa4480_priv *fsa_priv = i2c_get_clientdata(i2c);

	if (fsa_priv)
		fsa4480_usbc_update_settings(fsa_priv, 0x18, 0x98);
}

static const struct of_device_id fsa4480_i2c_dt_match[] = {
	{ .compatible = "mediatek,fsa4480-i2c" },
	{ }
};
MODULE_DEVICE_TABLE(of, fsa4480_i2c_dt_match);

static const struct i2c_device_id fsa4480_i2c_id[] = {
	{ "fsa4480-driver", 0 },
	{ }
};
MODULE_DEVICE_TABLE(i2c, fsa4480_i2c_id);

static struct i2c_driver fsa4480_i2c_driver = {
	.driver = {
		.name = "fsa4480-driver",
		.of_match_table = fsa4480_i2c_dt_match,
	},
	.probe = fsa4480_probe,
	.remove = fsa4480_remove,
	.shutdown = fsa4480_i2c_shutdown,
	.id_table = fsa4480_i2c_id,
};

static int __init fsa4480_init(void)
{
	return i2c_add_driver(&fsa4480_i2c_driver);
}

static void __exit fsa4480_exit(void)
{
	i2c_del_driver(&fsa4480_i2c_driver);
}

module_init(fsa4480_init);
module_exit(fsa4480_exit);

MODULE_DESCRIPTION("FSA4480 USB Type-C Analog Audio Switch Driver");
MODULE_LICENSE("GPL v2");
