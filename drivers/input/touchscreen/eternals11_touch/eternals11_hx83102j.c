// SPDX-License-Identifier: GPL-2.0
/*
 * Himax HX83102J TDDI Touchscreen + Active Stylus (T-Pen) I2C driver
 * Reconstructed for TCL NXTPAPER 11 (eternals11_hx83102j_zs_inx_fhd_dsi_vdo).
 * I2C0 @ 0x48, compatible = "himax,hxcommon", firmware = "Himax_firmware.bin".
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
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/workqueue.h>

#include "tct_touch_common.h"

#define HX_PANEL_KEY		"eternals11_hx83102j"
#define HX_TOUCH_INPUT_NAME	"himax-touchscreen"
#define HX_STYLUS_INPUT_NAME	"himax-stylus"
#define HX_FW_NAME		"Himax_firmware.bin"

#define HX_MAX_X_DEFAULT	1200
#define HX_MAX_Y_DEFAULT	2000
#define HX_MAX_TOUCH		10
#define HX_FW_RETRY_MAX		10

/* Himax Incell AHB / I2C registers */
#define HX_REG_AHB_ADDR_0	0x00
#define HX_REG_AHB_RDATA_0	0x08
#define HX_REG_AHB_ACCESS_DIR	0x0c
#define HX_REG_AHB_CONT_MODE	0x13
#define HX_REG_EVENT_STACK	0x30
#define HX_REG_I2C_PSW_LB	0x31
#define HX_REG_I2C_PSW_UB	0x32
#define HX_ADDR_ICID		0x900000d0U
#define HX_ADDR_TCON_RST	0x80020004U
#define HX_EVENT_BUF_LEN	128

struct hx83102j_data {
	struct i2c_client *client;
	struct device *dev;
	struct input_dev *input_dev;
	struct input_dev *stylus_dev;
	struct notifier_block fb_notif;
	struct work_struct resume_work;
	struct delayed_work fw_work;
	struct proc_dir_entry *proc_dir;
	struct mutex lock;
	int rst_gpio;
	int irq_gpio;
	int irq;
	u32 x_min, x_max, y_min, y_max;
	u32 ic_id;
	int fw_retry;
	bool fw_loaded;
	bool irq_enabled;
	bool suspended;
	bool stylus_down;
};

static int hx_bus_read(struct i2c_client *client, u8 cmd, u8 *buf, int len)
{
	struct i2c_msg msgs[2] = {
		{
			.addr = client->addr,
			.flags = 0,
			.len = 1,
			.buf = &cmd,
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

static int hx_bus_write(struct i2c_client *client, u8 cmd,
			const u8 *data, int len)
{
	u8 stack_buf[64];
	u8 *buf = stack_buf;
	struct i2c_msg msg;
	int ret, retry;

	if (len + 1 > sizeof(stack_buf)) {
		buf = kmalloc(len + 1, GFP_KERNEL);
		if (!buf)
			return -ENOMEM;
	}
	buf[0] = cmd;
	if (len > 0 && data)
		memcpy(buf + 1, data, len);

	msg.addr = client->addr;
	msg.flags = 0;
	msg.len = len + 1;
	msg.buf = buf;

	for (retry = 0; retry < 3; retry++) {
		ret = i2c_transfer(client->adapter, &msg, 1);
		if (ret == 1) {
			ret = 0;
			break;
		}
		usleep_range(1000, 1500);
	}
	if (buf != stack_buf)
		kfree(buf);
	return ret == 0 ? 0 : (ret < 0 ? ret : -EIO);
}

static int hx_register_read(struct i2c_client *client, u32 addr,
			    u8 *buf, int len)
{
	u8 addr_le[4] = {
		addr & 0xff,
		(addr >> 8) & 0xff,
		(addr >> 16) & 0xff,
		(addr >> 24) & 0xff,
	};
	u8 val = 0x00;
	int ret;

	ret = hx_bus_write(client, HX_REG_AHB_ADDR_0, addr_le, 4);
	if (ret < 0)
		return ret;
	ret = hx_bus_write(client, HX_REG_AHB_ACCESS_DIR, &val, 1);
	if (ret < 0)
		return ret;
	return hx_bus_read(client, HX_REG_AHB_RDATA_0, buf, len);
}

static void hx_pin_reset(struct hx83102j_data *ts)
{
	if (!gpio_is_valid(ts->rst_gpio))
		return;
	gpio_set_value_cansleep(ts->rst_gpio, 0);
	msleep(20);
	gpio_set_value_cansleep(ts->rst_gpio, 1);
	msleep(50);
}

static int hx83102j_sense_off(struct hx83102j_data *ts)
{
	u8 psw_lb = 0x27;
	u8 psw_ub = 0x95;
	int ret;

	ret = hx_bus_write(ts->client, HX_REG_I2C_PSW_LB, &psw_lb, 1);
	if (ret < 0)
		return ret;
	ret = hx_bus_write(ts->client, HX_REG_I2C_PSW_UB, &psw_ub, 1);
	if (ret < 0)
		return ret;
	usleep_range(10000, 11000);
	return 0;
}

static void hx_irq_enable(struct hx83102j_data *ts)
{
	if (!ts->irq_enabled && ts->irq > 0) {
		enable_irq(ts->irq);
		ts->irq_enabled = true;
	}
}

static void hx_irq_disable(struct hx83102j_data *ts)
{
	if (ts->irq_enabled && ts->irq > 0) {
		disable_irq_nosync(ts->irq);
		ts->irq_enabled = false;
	}
}

static void hx_release_all(struct hx83102j_data *ts)
{
	int i;

	if (ts->input_dev) {
		for (i = 0; i < HX_MAX_TOUCH; i++) {
			input_mt_slot(ts->input_dev, i);
			input_mt_report_slot_state(ts->input_dev,
						   MT_TOOL_FINGER, false);
		}
		input_report_key(ts->input_dev, BTN_TOUCH, 0);
		input_sync(ts->input_dev);
	}
	if (ts->stylus_dev && ts->stylus_down) {
		input_report_key(ts->stylus_dev, BTN_TOUCH, 0);
		input_report_key(ts->stylus_dev, BTN_TOOL_PEN, 0);
		input_report_key(ts->stylus_dev, BTN_STYLUS, 0);
		input_report_key(ts->stylus_dev, BTN_STYLUS2, 0);
		input_sync(ts->stylus_dev);
		ts->stylus_down = false;
	}
}

static void hx_boot_fw_work(struct work_struct *work)
{
	struct hx83102j_data *ts =
		container_of(to_delayed_work(work), struct hx83102j_data, fw_work);
	const struct firmware *fw = NULL;
	int ret;

	ret = request_firmware(&fw, HX_FW_NAME, ts->dev);
	if (ret || !fw) {
		if (++ts->fw_retry <= HX_FW_RETRY_MAX) {
			dev_info(ts->dev, "%s not ready yet (retry %d/%d)\n",
				 HX_FW_NAME, ts->fw_retry, HX_FW_RETRY_MAX);
			schedule_delayed_work(&ts->fw_work,
					      msecs_to_jiffies(2000));
		} else {
			dev_warn(ts->dev,
				 "%s unavailable after %d retries, keeping IC flash FW\n",
				 HX_FW_NAME, HX_FW_RETRY_MAX);
		}
		return;
	}

	dev_info(ts->dev, "loaded %s (%zu bytes) ready for HX83102J\n",
		 HX_FW_NAME, fw->size);
	ts->fw_loaded = true;
	release_firmware(fw);
}

static irqreturn_t hx_irq_handler(int irq, void *dev_id)
{
	struct hx83102j_data *ts = dev_id;
	u8 buf[HX_EVENT_BUF_LEN] = { 0 };
	unsigned long active_slots = 0;
	u32 checksum = 0;
	int i;

	if (!ts || ts->suspended)
		return IRQ_HANDLED;

	mutex_lock(&ts->lock);
	if (hx_bus_read(ts->client, HX_REG_EVENT_STACK, buf, 56) < 0)
		goto out;

	/* Verify Himax 56-byte touch packet 32-bit checksum */
	for (i = 0; i < 56; i += 4)
		checksum += (u32)buf[i] | ((u32)buf[i + 1] << 8) |
			    ((u32)buf[i + 2] << 16) | ((u32)buf[i + 3] << 24);
	if ((checksum & 0xff) != 0)
		goto out;

	for (i = 0; i < HX_MAX_TOUCH; i++) {
		int base = i * 4;
		u16 x = ((u16)buf[base] << 8) | buf[base + 1];
		u16 y = ((u16)buf[base + 2] << 8) | buf[base + 3];
		u8 w = buf[40 + i];

		if (x == 0xffff && y == 0xffff)
			continue;

		__set_bit(i, &active_slots);
		input_mt_slot(ts->input_dev, i);
		input_mt_report_slot_state(ts->input_dev, MT_TOOL_FINGER, true);
		input_report_abs(ts->input_dev, ABS_MT_POSITION_X,
				 clamp_t(u32, x, ts->x_min, ts->x_max));
		input_report_abs(ts->input_dev, ABS_MT_POSITION_Y,
				 clamp_t(u32, y, ts->y_min, ts->y_max));
		input_report_abs(ts->input_dev, ABS_MT_TOUCH_MAJOR, w);
		input_report_abs(ts->input_dev, ABS_MT_WIDTH_MAJOR, w);
		input_report_abs(ts->input_dev, ABS_MT_PRESSURE, w);
	}

	for (i = 0; i < HX_MAX_TOUCH; i++) {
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

static void hx_resume_work(struct work_struct *work)
{
	struct hx83102j_data *ts =
		container_of(work, struct hx83102j_data, resume_work);

	mutex_lock(&ts->lock);
	hx_pin_reset(ts);
	ts->suspended = false;
	hx_irq_enable(ts);
	mutex_unlock(&ts->lock);
}

static int hx_fb_notifier_callback(struct notifier_block *self,
				   unsigned long event, void *data)
{
	struct hx83102j_data *ts =
		container_of(self, struct hx83102j_data, fb_notif);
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
			hx_irq_disable(ts);
			hx_release_all(ts);
			ts->suspended = true;
		}
		mutex_unlock(&ts->lock);
	}
	return 0;
}

static int hx_self_test_show(struct seq_file *m, void *v)
{
	struct hx83102j_data *ts = m->private;

	seq_printf(m, "HX83102J ic_id=0x%08x fw_loaded=%d\n",
		   ts ? ts->ic_id : 0, ts ? ts->fw_loaded : 0);
	return 0;
}

static int hx_self_test_open(struct inode *inode, struct file *file)
{
	return single_open(file, hx_self_test_show, PDE_DATA(inode));
}

static const struct file_operations hx_self_test_fops = {
	.owner = THIS_MODULE,
	.open = hx_self_test_open,
	.read = seq_read,
	.llseek = seq_lseek,
	.release = single_release,
};

static const struct tct_touch_ops hx_tct_ops = {
	.name = "hx83102j",
};

static int himax_input_register(struct hx83102j_data *ts)
{
	struct input_dev *idev, *sdev;
	int ret;

	idev = input_allocate_device();
	if (!idev)
		return -ENOMEM;

	idev->name = HX_TOUCH_INPUT_NAME;
	idev->id.bustype = BUS_I2C;
	idev->dev.parent = ts->dev;

	__set_bit(EV_SYN, idev->evbit);
	__set_bit(EV_ABS, idev->evbit);
	__set_bit(EV_KEY, idev->evbit);
	__set_bit(BTN_TOUCH, idev->keybit);
	__set_bit(INPUT_PROP_DIRECT, idev->propbit);

	ret = input_mt_init_slots(idev, HX_MAX_TOUCH, INPUT_MT_DIRECT);
	if (ret) {
		input_free_device(idev);
		return ret;
	}

	input_set_abs_params(idev, ABS_MT_POSITION_X, ts->x_min, ts->x_max, 0, 0);
	input_set_abs_params(idev, ABS_MT_POSITION_Y, ts->y_min, ts->y_max, 0, 0);
	input_set_abs_params(idev, ABS_MT_TOUCH_MAJOR, 0, 200, 0, 0);
	input_set_abs_params(idev, ABS_MT_PRESSURE, 0, 200, 0, 0);
	input_set_abs_params(idev, ABS_MT_WIDTH_MAJOR, 0, 200, 0, 0);

	ret = input_register_device(idev);
	if (ret) {
		input_free_device(idev);
		return ret;
	}
	ts->input_dev = idev;

	/* Stylus device matching stock.elf::himax_input_register (0xffffff8008ab84d4) */
	sdev = input_allocate_device();
	if (!sdev) {
		ret = -ENOMEM;
		goto err_touch;
	}

	sdev->name = HX_STYLUS_INPUT_NAME;
	sdev->id.bustype = BUS_I2C;
	sdev->dev.parent = ts->dev;

	__set_bit(EV_SYN, sdev->evbit);
	__set_bit(EV_ABS, sdev->evbit);
	__set_bit(EV_KEY, sdev->evbit);
	__set_bit(INPUT_PROP_DIRECT, sdev->propbit);
	input_set_capability(sdev, EV_KEY, BTN_TOOL_PEN);
	input_set_capability(sdev, EV_KEY, BTN_TOUCH);
	input_set_capability(sdev, EV_KEY, BTN_STYLUS);
	input_set_capability(sdev, EV_KEY, BTN_STYLUS2);

	input_set_abs_params(sdev, ABS_X, ts->x_min, ts->x_max, 0, 0);
	input_set_abs_params(sdev, ABS_Y, ts->y_min, ts->y_max, 0, 0);
	input_set_abs_params(sdev, ABS_PRESSURE, 0, 4095, 0, 0);
	input_set_abs_params(sdev, ABS_DISTANCE, 0, 1, 0, 0);
	input_set_abs_params(sdev, ABS_TILT_X, -60, 60, 0, 0);
	input_set_abs_params(sdev, ABS_TILT_Y, -60, 60, 0, 0);

	ret = input_register_device(sdev);
	if (ret) {
		input_free_device(sdev);
		goto err_touch;
	}
	ts->stylus_dev = sdev;
	return 0;

err_touch:
	input_unregister_device(ts->input_dev);
	ts->input_dev = NULL;
	return ret;
}

static int himax_i2c_probe(struct i2c_client *client,
			   const struct i2c_device_id *id)
{
	struct device_node *np = client->dev.of_node;
	struct hx83102j_data *ts;
	u32 coords[4] = { 0, HX_MAX_X_DEFAULT, 0, HX_MAX_Y_DEFAULT };
	u8 id_buf[4] = { 0 };
	int ret;

	/* Mandatory panel mutual-exclusion gate BEFORE touching GPIO/IRQ/I2C */
	if (!eternals11_touch_panel_match(HX_PANEL_KEY))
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
	mutex_init(&ts->lock);
	INIT_WORK(&ts->resume_work, hx_resume_work);
	INIT_DELAYED_WORK(&ts->fw_work, hx_boot_fw_work);

	if (np) {
		if (of_property_read_u32_array(np, "himax,display-coords",
					       coords, 4) == 0) {
			ts->x_min = coords[0];
			ts->x_max = coords[1];
			ts->y_min = coords[2];
			ts->y_max = coords[3];
		} else {
			ts->x_max = HX_MAX_X_DEFAULT;
			ts->y_max = HX_MAX_Y_DEFAULT;
		}
		ts->rst_gpio = of_get_named_gpio(np, "himax,rst-gpio", 0);
		ts->irq_gpio = of_get_named_gpio(np, "himax,irq-gpio", 0);
	}

	if (gpio_is_valid(ts->rst_gpio)) {
		ret = gpio_request_one(ts->rst_gpio, GPIOF_OUT_INIT_HIGH,
				       "himax_rst");
		if (ret) {
			dev_err(ts->dev, "request rst gpio failed: %d\n", ret);
			return ret;
		}
	}
	if (gpio_is_valid(ts->irq_gpio)) {
		ret = gpio_request_one(ts->irq_gpio, GPIOF_IN, "himax_irq");
		if (ret) {
			dev_err(ts->dev, "request irq gpio failed: %d\n", ret);
			goto err_rst;
		}
	}

	hx_pin_reset(ts);
	ret = hx83102j_sense_off(ts);
	if (ret < 0) {
		dev_err(ts->dev, "HX83102J sense_off failed (%d), aborting probe\n",
			ret);
		goto err_irq_gpio;
	}
	if (hx_register_read(client, HX_ADDR_ICID, id_buf, 4) == 0)
		ts->ic_id = ((u32)id_buf[3] << 24) | ((u32)id_buf[2] << 16) |
			    ((u32)id_buf[1] << 8) | id_buf[0];
	hx_pin_reset(ts);
	dev_info(ts->dev, "HX83102J probed ic_id=0x%08x\n", ts->ic_id);

	ret = himax_input_register(ts);
	if (ret)
		goto err_irq_gpio;

	i2c_set_clientdata(client, ts);

	ts->irq = gpio_is_valid(ts->irq_gpio) ? gpio_to_irq(ts->irq_gpio)
					      : client->irq;
	if (ts->irq > 0) {
		ret = request_threaded_irq(ts->irq, NULL, hx_irq_handler,
					   IRQF_TRIGGER_LOW | IRQF_ONESHOT,
					   HX_TOUCH_INPUT_NAME, ts);
		if (ret) {
			dev_err(ts->dev, "request irq %d failed: %d\n",
				ts->irq, ret);
			goto err_input;
		}
		ts->irq_enabled = true;
	}

	ts->fb_notif.notifier_call = hx_fb_notifier_callback;
	ret = fb_register_client(&ts->fb_notif);
	if (ret)
		goto err_irq;

	ts->proc_dir = proc_mkdir("android_touch", NULL);
	if (ts->proc_dir)
		proc_create_data("self_test", 0444, ts->proc_dir,
				 &hx_self_test_fops, ts);

	tct_touch_register_ops(&hx_tct_ops, ts);
	schedule_delayed_work(&ts->fw_work, msecs_to_jiffies(3000));
	return 0;

err_irq:
	if (ts->irq > 0)
		free_irq(ts->irq, ts);
err_input:
	if (ts->stylus_dev)
		input_unregister_device(ts->stylus_dev);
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

static int himax_i2c_remove(struct i2c_client *client)
{
	struct hx83102j_data *ts = i2c_get_clientdata(client);

	if (!ts)
		return 0;

	tct_touch_unregister_ops(&hx_tct_ops);
	cancel_delayed_work_sync(&ts->fw_work);
	cancel_work_sync(&ts->resume_work);
	fb_unregister_client(&ts->fb_notif);
	if (ts->proc_dir)
		proc_remove(ts->proc_dir);
	if (ts->irq > 0)
		free_irq(ts->irq, ts);
	if (ts->stylus_dev)
		input_unregister_device(ts->stylus_dev);
	if (ts->input_dev)
		input_unregister_device(ts->input_dev);
	if (gpio_is_valid(ts->irq_gpio))
		gpio_free(ts->irq_gpio);
	if (gpio_is_valid(ts->rst_gpio))
		gpio_free(ts->rst_gpio);
	return 0;
}

static const struct i2c_device_id himax_i2c_id[] = {
	{ "himax_tp", 0 },
	{ }
};
MODULE_DEVICE_TABLE(i2c, himax_i2c_id);

static const struct of_device_id himax_of_match[] = {
	{ .compatible = "himax,hxcommon" },
	{ }
};
MODULE_DEVICE_TABLE(of, himax_of_match);

static struct i2c_driver himax_i2c_driver = {
	.probe = himax_i2c_probe,
	.remove = himax_i2c_remove,
	.driver = {
		.name = "himax_tp",
		.of_match_table = himax_of_match,
	},
	.id_table = himax_i2c_id,
};

module_i2c_driver(himax_i2c_driver);

MODULE_DESCRIPTION("Himax HX83102J I2C Touchscreen + T-Pen Driver (eternals_11)");
MODULE_LICENSE("GPL v2");
