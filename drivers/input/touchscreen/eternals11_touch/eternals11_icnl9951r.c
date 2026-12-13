// SPDX-License-Identifier: GPL-2.0
/*
 * Chipone ICNL9951R TDDI Touchscreen + Active Stylus (T-Pen) driver
 * Reconstructed for TCL NXTPAPER 11 (eternals11_icnl9951r_zs_inx_fhd_dsi_vdo).
 * I2C0 @ 0x58, compatible = "chipone-tddi".
 */

#include <linux/delay.h>
#include <linux/fb.h>
#include <linux/firmware.h>
#include <linux/gpio.h>
#include <linux/i2c.h>
#include <linux/input.h>
#include <linux/input/mt.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/notifier.h>
#include <linux/of.h>
#include <linux/of_gpio.h>
#include <linux/slab.h>
#include <linux/workqueue.h>

#include "tct_touch_common.h"

#define CTS_PANEL_KEY		"eternals11_icnl9951r"
#define CTS_TOUCH_INPUT_NAME	"chipone-tddi"
#define CTS_PEN_INPUT_NAME	"chipone-tddi,pen"
#define CTS_FW_NAME		"chipone_firmware.bin"

#define CTS_DEFAULT_X_RES	1200
#define CTS_DEFAULT_Y_RES	2000
#define CTS_MAX_TOUCH		10

#define CTS_REG_FW_VERSION	0x0000
#define CTS_REG_TOUCH_INFO	0x1000
#define CTS_REG_PWR_MODE	0x0002

struct cts_ts_data {
	struct i2c_client *client;
	struct device *dev;
	struct input_dev *input_dev;
	struct input_dev *pen_dev;
	struct notifier_block fb_notif;
	struct work_struct resume_work;
	struct delayed_work fw_work;
	struct mutex lock;
	int rst_gpio;
	int irq_gpio;
	int irq;
	u32 x_res, y_res;
	u16 fw_ver;
	bool irq_enabled;
	bool suspended;
	bool pen_down;
};

static int cts_i2c_read(struct i2c_client *client, u16 reg, u8 *buf, int len)
{
	u8 addr_buf[2] = { (reg >> 8) & 0xff, reg & 0xff };
	struct i2c_msg msgs[2] = {
		{
			.addr = client->addr,
			.flags = 0,
			.len = 2,
			.buf = addr_buf,
		},
		{
			.addr = client->addr,
			.flags = I2C_M_RD,
			.len = len,
			.buf = buf,
		},
	};
	int ret, retry;

	for (retry = 0; retry < 3; retry++) {
		ret = i2c_transfer(client->adapter, msgs, 2);
		if (ret == 2)
			return 0;
		usleep_range(1000, 1500);
	}
	return ret < 0 ? ret : -EIO;
}

static int cts_i2c_write(struct i2c_client *client, u16 reg, u8 val)
{
	u8 buf[3] = { (reg >> 8) & 0xff, reg & 0xff, val };
	struct i2c_msg msg = {
		.addr = client->addr,
		.flags = 0,
		.len = 3,
		.buf = buf,
	};
	int ret, retry;

	for (retry = 0; retry < 3; retry++) {
		ret = i2c_transfer(client->adapter, &msg, 1);
		if (ret == 1)
			return 0;
		usleep_range(1000, 1500);
	}
	return ret < 0 ? ret : -EIO;
}

static void cts_plat_reset_device(struct cts_ts_data *ts)
{
	if (!gpio_is_valid(ts->rst_gpio))
		return;
	gpio_set_value_cansleep(ts->rst_gpio, 0);
	msleep(10);
	gpio_set_value_cansleep(ts->rst_gpio, 1);
	msleep(50);
}

static void cts_irq_enable(struct cts_ts_data *ts)
{
	if (!ts->irq_enabled && ts->irq > 0) {
		enable_irq(ts->irq);
		ts->irq_enabled = true;
	}
}

static void cts_irq_disable(struct cts_ts_data *ts)
{
	if (ts->irq_enabled && ts->irq > 0) {
		disable_irq_nosync(ts->irq);
		ts->irq_enabled = false;
	}
}

static void cts_plat_release_all_touch(struct cts_ts_data *ts)
{
	int i;

	if (ts->input_dev) {
		for (i = 0; i < CTS_MAX_TOUCH; i++) {
			input_mt_slot(ts->input_dev, i);
			input_mt_report_slot_state(ts->input_dev,
						   MT_TOOL_FINGER, false);
		}
		input_report_key(ts->input_dev, BTN_TOUCH, 0);
		input_sync(ts->input_dev);
	}
	if (ts->pen_dev && ts->pen_down) {
		input_report_key(ts->pen_dev, BTN_TOUCH, 0);
		input_report_key(ts->pen_dev, BTN_TOOL_PEN, 0);
		input_report_key(ts->pen_dev, BTN_STYLUS, 0);
		input_report_key(ts->pen_dev, BTN_STYLUS2, 0);
		input_sync(ts->pen_dev);
		ts->pen_down = false;
	}
}

static void cts_plat_process_stylus_msg(struct cts_ts_data *ts, const u8 *msg)
{
	u8 event = msg[0];
	u8 btns = msg[1];
	u16 x = (u16)msg[2] | ((u16)msg[3] << 8);
	u16 y = (u16)msg[4] | ((u16)msg[5] << 8);
	u16 pressure = (u16)msg[6] | ((u16)msg[7] << 8);

	if (!ts->pen_dev)
		return;

	if (event == 1 || event == 2) { /* DOWN / MOVE */
		input_report_key(ts->pen_dev, BTN_TOOL_PEN, 1);
		input_report_key(ts->pen_dev, BTN_TOUCH, pressure > 0 ? 1 : 0);
		input_report_key(ts->pen_dev, BTN_STYLUS, !!(btns & 0x01));
		input_report_key(ts->pen_dev, BTN_STYLUS2, !!(btns & 0x02));
		input_report_abs(ts->pen_dev, ABS_X,
				 clamp_t(u32, x, 0, ts->x_res));
		input_report_abs(ts->pen_dev, ABS_Y,
				 clamp_t(u32, y, 0, ts->y_res));
		input_report_abs(ts->pen_dev, ABS_PRESSURE,
				 clamp_t(u32, pressure, 0, 4095));
		input_sync(ts->pen_dev);
		ts->pen_down = true;
	} else if (ts->pen_down) {
		input_report_key(ts->pen_dev, BTN_TOUCH, 0);
		input_report_key(ts->pen_dev, BTN_TOOL_PEN, 0);
		input_report_key(ts->pen_dev, BTN_STYLUS, 0);
		input_report_key(ts->pen_dev, BTN_STYLUS2, 0);
		input_sync(ts->pen_dev);
		ts->pen_down = false;
	}
}

static irqreturn_t cts_plat_irq_handler(int irq, void *dev_id)
{
	struct cts_ts_data *ts = dev_id;
	u8 buf[2 + CTS_MAX_TOUCH * 8] = { 0 };
	unsigned long active_slots = 0;
	u8 num, i;

	if (!ts || ts->suspended)
		return IRQ_HANDLED;

	mutex_lock(&ts->lock);
	if (cts_i2c_read(ts->client, CTS_REG_TOUCH_INFO, buf, sizeof(buf)) < 0)
		goto out;

	if (buf[0] == 0x80) { /* Stylus frame */
		cts_plat_process_stylus_msg(ts, &buf[2]);
		goto out;
	}

	num = buf[1];
	if (num > CTS_MAX_TOUCH)
		goto out;

	for (i = 0; i < num; i++) {
		const u8 *p = &buf[2 + i * 8];
		u8 id = p[0];
		u8 event = p[7];
		u16 x = (u16)p[1] | ((u16)p[2] << 8);
		u16 y = (u16)p[3] | ((u16)p[4] << 8);
		u8 pressure = p[5] ? p[5] : 0x3f;

		if (id >= CTS_MAX_TOUCH)
			continue;

		if (event == 1 || event == 2 || event == 3) {
			__set_bit(id, &active_slots);
			input_mt_slot(ts->input_dev, id);
			input_mt_report_slot_state(ts->input_dev,
						   MT_TOOL_FINGER, true);
			input_report_abs(ts->input_dev, ABS_MT_POSITION_X,
					 clamp_t(u32, x, 0, ts->x_res));
			input_report_abs(ts->input_dev, ABS_MT_POSITION_Y,
					 clamp_t(u32, y, 0, ts->y_res));
			input_report_abs(ts->input_dev, ABS_MT_PRESSURE,
					 pressure);
			input_report_abs(ts->input_dev, ABS_MT_TOUCH_MAJOR,
					 pressure);
		}
	}

	for (i = 0; i < CTS_MAX_TOUCH; i++) {
		if (!test_bit(i, &active_slots)) {
			input_mt_slot(ts->input_dev, i);
			input_mt_report_slot_state(ts->input_dev,
						   MT_TOOL_FINGER, false);
		}
	}

	input_report_key(ts->input_dev, BTN_TOUCH, active_slots ? 1 : 0);
	input_sync(ts->input_dev);
out:
	mutex_unlock(&ts->lock);
	return IRQ_HANDLED;
}

static void cts_firmware_upgrade_work(struct work_struct *work)
{
	struct cts_ts_data *ts =
		container_of(to_delayed_work(work), struct cts_ts_data, fw_work);
	const struct firmware *fw = NULL;

	/* Optional FS upgrade check; ICNL9951R runs directly from onboard flash */
	if (request_firmware(&fw, CTS_FW_NAME, ts->dev) == 0 && fw) {
		dev_info(ts->dev, "found optional %s (%zu bytes)\n",
			 CTS_FW_NAME, fw->size);
		release_firmware(fw);
	}
}

static void cts_resume_work_func(struct work_struct *work)
{
	struct cts_ts_data *ts =
		container_of(work, struct cts_ts_data, resume_work);

	mutex_lock(&ts->lock);
	cts_plat_reset_device(ts);
	ts->suspended = false;
	cts_irq_enable(ts);
	mutex_unlock(&ts->lock);
}

static int cts_fb_notifier_callback(struct notifier_block *self,
				    unsigned long event, void *data)
{
	struct cts_ts_data *ts =
		container_of(self, struct cts_ts_data, fb_notif);
	struct fb_event *evdata = data;
	int *blank;

	if (!evdata || !evdata->data || event != FB_EVENT_BLANK)
		return 0;

	blank = evdata->data;
	if (*blank == FB_BLANK_UNBLANK) {
		schedule_work(&ts->resume_work);
	} else if (*blank == FB_BLANK_POWERDOWN) {
		cancel_work_sync(&ts->resume_work);
		mutex_lock(&ts->lock);
		if (!ts->suspended) {
			cts_irq_disable(ts);
			cts_plat_release_all_touch(ts);
			cts_i2c_write(ts->client, CTS_REG_PWR_MODE, 0x03);
			ts->suspended = true;
		}
		mutex_unlock(&ts->lock);
	}
	return 0;
}

static const struct tct_touch_ops cts_tct_ops = {
	.name = "icnl9951r",
};

static int cts_plat_init_touch_device(struct cts_ts_data *ts)
{
	struct input_dev *idev, *pdev;
	int ret;

	idev = input_allocate_device();
	if (!idev)
		return -ENOMEM;

	idev->name = CTS_TOUCH_INPUT_NAME;
	idev->id.bustype = BUS_I2C;
	idev->dev.parent = ts->dev;

	__set_bit(EV_SYN, idev->evbit);
	__set_bit(EV_ABS, idev->evbit);
	__set_bit(EV_KEY, idev->evbit);
	__set_bit(BTN_TOUCH, idev->keybit);
	__set_bit(INPUT_PROP_DIRECT, idev->propbit);

	ret = input_mt_init_slots(idev, CTS_MAX_TOUCH, INPUT_MT_DIRECT);
	if (ret) {
		input_free_device(idev);
		return ret;
	}

	input_set_abs_params(idev, ABS_MT_POSITION_X, 0, ts->x_res, 0, 0);
	input_set_abs_params(idev, ABS_MT_POSITION_Y, 0, ts->y_res, 0, 0);
	input_set_abs_params(idev, ABS_MT_PRESSURE, 0, 255, 0, 0);
	input_set_abs_params(idev, ABS_MT_TOUCH_MAJOR, 0, 255, 0, 0);

	ret = input_register_device(idev);
	if (ret) {
		input_free_device(idev);
		return ret;
	}
	ts->input_dev = idev;

	pdev = input_allocate_device();
	if (!pdev) {
		ret = -ENOMEM;
		goto err_touch;
	}

	pdev->name = CTS_PEN_INPUT_NAME;
	pdev->id.bustype = BUS_I2C;
	pdev->dev.parent = ts->dev;

	__set_bit(EV_SYN, pdev->evbit);
	__set_bit(EV_ABS, pdev->evbit);
	__set_bit(EV_KEY, pdev->evbit);
	__set_bit(INPUT_PROP_DIRECT, pdev->propbit);
	input_set_capability(pdev, EV_KEY, BTN_TOOL_PEN);
	input_set_capability(pdev, EV_KEY, BTN_TOUCH);
	input_set_capability(pdev, EV_KEY, BTN_STYLUS);
	input_set_capability(pdev, EV_KEY, BTN_STYLUS2);

	input_set_abs_params(pdev, ABS_X, 0, ts->x_res, 0, 0);
	input_set_abs_params(pdev, ABS_Y, 0, ts->y_res, 0, 0);
	input_set_abs_params(pdev, ABS_PRESSURE, 0, 4095, 0, 0);
	input_set_abs_params(pdev, ABS_TILT_X, -60, 60, 0, 0);
	input_set_abs_params(pdev, ABS_TILT_Y, -60, 60, 0, 0);

	ret = input_register_device(pdev);
	if (ret) {
		input_free_device(pdev);
		goto err_touch;
	}
	ts->pen_dev = pdev;
	return 0;

err_touch:
	input_unregister_device(ts->input_dev);
	ts->input_dev = NULL;
	return ret;
}

static int cts_driver_probe(struct i2c_client *client,
			    const struct i2c_device_id *id)
{
	struct device_node *np = client->dev.of_node;
	struct cts_ts_data *ts;
	u8 ver_buf[2] = { 0 };
	int ret;

	/* Mandatory panel mutual-exclusion gate BEFORE touching GPIO/IRQ/I2C */
	if (!eternals11_touch_panel_match(CTS_PANEL_KEY))
		return -ENODEV;

	if (!i2c_check_functionality(client->adapter, I2C_FUNC_I2C))
		return -ENODEV;

	ts = devm_kzalloc(&client->dev, sizeof(*ts), GFP_KERNEL);
	if (!ts)
		return -ENOMEM;

	ts->client = client;
	ts->dev = &client->dev;
	ts->rst_gpio = -EINVAL;
	ts->irq_gpio = -EINVAL;
	ts->x_res = CTS_DEFAULT_X_RES;
	ts->y_res = CTS_DEFAULT_Y_RES;
	mutex_init(&ts->lock);
	INIT_WORK(&ts->resume_work, cts_resume_work_func);
	INIT_DELAYED_WORK(&ts->fw_work, cts_firmware_upgrade_work);

	if (np) {
		of_property_read_u32(np, "chipone,x-res", &ts->x_res);
		of_property_read_u32(np, "chipone,y-res", &ts->y_res);
		ts->rst_gpio = of_get_named_gpio(np, "chipone,rst-gpio", 0);
		ts->irq_gpio = of_get_named_gpio(np, "chipone,irq-gpio", 0);
	}

	if (gpio_is_valid(ts->rst_gpio)) {
		ret = gpio_request_one(ts->rst_gpio, GPIOF_OUT_INIT_HIGH,
				       "chipone-tddi-rst");
		if (ret) {
			dev_err(ts->dev, "request rst gpio failed: %d\n", ret);
			return ret;
		}
	}
	if (gpio_is_valid(ts->irq_gpio)) {
		ret = gpio_request_one(ts->irq_gpio, GPIOF_IN,
				       "chipone-tddi-int");
		if (ret) {
			dev_err(ts->dev, "request irq gpio failed: %d\n", ret);
			goto err_rst;
		}
	}

	cts_plat_reset_device(ts);

	ret = cts_i2c_read(client, CTS_REG_FW_VERSION, ver_buf, 2);
	if (ret < 0) {
		dev_err(ts->dev, "ICNL9951R I2C probe failed (%d), aborting\n",
			ret);
		goto err_irq_gpio;
	}
	ts->fw_ver = (u16)ver_buf[0] | ((u16)ver_buf[1] << 8);
	dev_info(ts->dev, "ICNL9951R probed fw_ver=0x%04x (%ux%u)\n",
		 ts->fw_ver, ts->x_res, ts->y_res);

	ret = cts_plat_init_touch_device(ts);
	if (ret)
		goto err_irq_gpio;

	i2c_set_clientdata(client, ts);

	ts->irq = gpio_is_valid(ts->irq_gpio) ? gpio_to_irq(ts->irq_gpio)
					      : client->irq;
	if (ts->irq > 0) {
		ret = request_threaded_irq(ts->irq, NULL, cts_plat_irq_handler,
					   IRQF_TRIGGER_FALLING | IRQF_ONESHOT,
					   CTS_TOUCH_INPUT_NAME, ts);
		if (ret) {
			dev_err(ts->dev, "request irq %d failed: %d\n",
				ts->irq, ret);
			goto err_input;
		}
		ts->irq_enabled = true;
	}

	ts->fb_notif.notifier_call = cts_fb_notifier_callback;
	ret = fb_register_client(&ts->fb_notif);
	if (ret)
		goto err_irq;

	tct_touch_register_ops(&cts_tct_ops, ts);
	schedule_delayed_work(&ts->fw_work, msecs_to_jiffies(3000));
	return 0;

err_irq:
	if (ts->irq > 0)
		free_irq(ts->irq, ts);
err_input:
	if (ts->pen_dev)
		input_unregister_device(ts->pen_dev);
	if (ts->input_dev)
		input_unregister_device(ts->input_dev);
err_irq_gpio:
	if (gpio_is_valid(ts->irq_gpio))
		gpio_free(ts->irq_gpio);
err_rst:
	if (gpio_is_valid(ts->rst_gpio))
		gpio_free(ts->rst_gpio);
	return ret;
}

static int cts_driver_remove(struct i2c_client *client)
{
	struct cts_ts_data *ts = i2c_get_clientdata(client);

	if (!ts)
		return 0;

	tct_touch_unregister_ops(&cts_tct_ops);
	cancel_delayed_work_sync(&ts->fw_work);
	cancel_work_sync(&ts->resume_work);
	fb_unregister_client(&ts->fb_notif);
	if (ts->irq > 0)
		free_irq(ts->irq, ts);
	if (ts->pen_dev)
		input_unregister_device(ts->pen_dev);
	if (ts->input_dev)
		input_unregister_device(ts->input_dev);
	if (gpio_is_valid(ts->irq_gpio))
		gpio_free(ts->irq_gpio);
	if (gpio_is_valid(ts->rst_gpio))
		gpio_free(ts->rst_gpio);
	return 0;
}

static const struct i2c_device_id cts_i2c_id[] = {
	{ CTS_TOUCH_INPUT_NAME, 0 },
	{ }
};
MODULE_DEVICE_TABLE(i2c, cts_i2c_id);

static const struct of_device_id cts_of_match[] = {
	{ .compatible = "chipone-tddi" },
	{ }
};
MODULE_DEVICE_TABLE(of, cts_of_match);

static struct i2c_driver cts_i2c_driver = {
	.probe = cts_driver_probe,
	.remove = cts_driver_remove,
	.driver = {
		.name = CTS_TOUCH_INPUT_NAME,
		.of_match_table = cts_of_match,
	},
	.id_table = cts_i2c_id,
};

module_i2c_driver(cts_i2c_driver);

MODULE_DESCRIPTION("Chipone ICNL9951R TDDI Touchscreen + T-Pen Driver (eternals_11)");
MODULE_LICENSE("GPL v2");
