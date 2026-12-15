// SPDX-License-Identifier: GPL-2.0
/*
 * FocalTech FT8205 TDDI Touchscreen + Active Stylus (T-Pen) driver
 * Calibrated strictly against work/stock.elf for TCL NXTPAPER 11
 * (eternals11_ft8205_xy_inx_fhd_dsi_vdo).
 * I2C0 @ 0x38, compatible = "focaltech,fts".
 */

#include <linux/delay.h>
#include <linux/fb.h>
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
#include <linux/pinctrl/consumer.h>
#include <linux/slab.h>
#include <linux/workqueue.h>

#include "tct_touch_common.h"

#define FTS_PANEL_KEY		"eternals11_ft8205"
#define FTS_INPUT_NAME		"fts_ts"
#define FTS_PEN_INPUT_NAME	"fts_ts,pen"

#define FTS_DEFAULT_MAX_X	1199
#define FTS_DEFAULT_MAX_Y	1999
#define FTS_DEFAULT_MAX_TOUCH	10

/*
 * FocalTech V3.4 registers calibrated from stock.elf:
 *   - fts_irq_handler @ 0xffffff8008a9486c..08a94950: start reg = 0x01, 62 bytes
 *   - fb_notifier_callback @ 0xffffff8008a94608: power mode reg 0xA5 = 0x03
 *   - fts_gesture_suspend/resume @ 0xffffff8008a984a0..08a98624: 0xD0..0xD6
 */
#define FTS_REG_TOUCH_DATA	0x01
#define FTS_REG_CHIP_ID_L	0x9f
#define FTS_REG_CHIP_ID_H	0xa3
#define FTS_REG_POWER_MODE	0xa5
#define FTS_REG_FW_VER		0xa6
#define FTS_REG_CHARGER_MODE	0x8b
#define FTS_REG_GLOVE_MODE	0xc0
#define FTS_REG_GESTURE_EN	0xd0
#define FTS_REG_GESTURE_MASK_1	0xd1
#define FTS_REG_GESTURE_MASK_2	0xd2
#define FTS_REG_GESTURE_MASK_5	0xd5
#define FTS_REG_GESTURE_MASK_6	0xd6
#define FTS_REG_GESTURE_MASK_7	0xd7
#define FTS_REG_GESTURE_MASK_8	0xd8

/* 2 header bytes (reg 0x01, reg 0x02) + 10 fingers * 6 bytes = 62 bytes */
#define FTS_POINT_DATA_LEN	(2 + FTS_DEFAULT_MAX_TOUCH * 6)
#define FTS_PKT_TYPE_DEFAULT	0x0
#define FTS_PKT_TYPE_V2		0x2
#define FTS_PKT_TYPE_EXTRA	0x8
#define FTS_PKT_TYPE_PEN	0xb

struct fts_ts_data {
	struct i2c_client *client;
	struct device *dev;
	struct input_dev *input_dev;
	struct input_dev *pen_dev;
	struct notifier_block fb_notif;
	struct work_struct resume_work;
	struct pinctrl *pinctrl;
	struct pinctrl_state *pins_resume;
	struct pinctrl_state *pins_suspend;
	struct mutex lock;
	int reset_gpio;
	int irq_gpio;
	int irq;
	u32 x_min, y_min, x_max, y_max;
	u32 max_touch_num;
	u8 chip_id_h, chip_id_l, fw_ver;
	bool irq_enabled;
	bool suspended;
	bool gesture_suspended;
	bool pen_down;
};

static int fts_i2c_read(struct i2c_client *client, u8 reg, u8 *buf, int len)
{
	struct i2c_msg msgs[2] = {
		{
			.addr = client->addr,
			.flags = 0,
			.len = 1,
			.buf = &reg,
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

static int fts_write_reg(struct i2c_client *client, u8 reg, u8 val)
{
	u8 buf[2] = { reg, val };
	struct i2c_msg msg = {
		.addr = client->addr,
		.flags = 0,
		.len = 2,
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

static void fts_irq_enable(struct fts_ts_data *ts)
{
	if (!ts->irq_enabled && ts->irq > 0) {
		enable_irq(ts->irq);
		ts->irq_enabled = true;
	}
}

static void fts_irq_disable(struct fts_ts_data *ts)
{
	if (ts->irq_enabled && ts->irq > 0) {
		disable_irq_nosync(ts->irq);
		ts->irq_enabled = false;
	}
}

static void fts_reset_proc(struct fts_ts_data *ts, int hdelayms)
{
	if (!gpio_is_valid(ts->reset_gpio))
		return;

	gpio_set_value_cansleep(ts->reset_gpio, 0);
	msleep(20);
	gpio_set_value_cansleep(ts->reset_gpio, 1);
	if (hdelayms > 0)
		msleep(hdelayms);
}

static void fts_release_all_finger(struct fts_ts_data *ts)
{
	u32 i;

	if (ts->input_dev) {
		for (i = 0; i < ts->max_touch_num; i++) {
			input_mt_slot(ts->input_dev, i);
			input_mt_report_slot_state(ts->input_dev,
						   MT_TOOL_FINGER, false);
		}
		input_report_key(ts->input_dev, BTN_TOUCH, 0);
		input_sync(ts->input_dev);
	}

	if (ts->pen_dev && ts->pen_down) {
		input_report_abs(ts->pen_dev, ABS_PRESSURE, 0);
		input_report_key(ts->pen_dev, BTN_TOUCH, 0);
		input_report_key(ts->pen_dev, BTN_TOOL_PEN, 0);
		input_report_key(ts->pen_dev, BTN_STYLUS, 0);
		input_report_key(ts->pen_dev, BTN_STYLUS2, 0);
		input_sync(ts->pen_dev);
		ts->pen_down = false;
	}
}

/*
 * 15-byte FT8205 T-Pen report calibrated from stock.elf::fts_irq_handler
 * @ 0xffffff8008a94b94..08a94d64 & 0xffffff8008a94f34..08a95050:
 *   buf[1] >> 4 == 0xB
 *   buf[2]: bit0=tip, bit1=BTN_STYLUS, bit3=BTN_STYLUS2, bit5=inrange
 *   buf[3]: bits[7:6]=flag (0/2=present), bits[3:0]=raw_x[11:8]; buf[4]=raw_x[7:0]
 *   buf[5]: bits[7:4]=id,                 bits[3:0]=raw_y[11:8]; buf[6]=raw_y[7:0]
 *   X/Y INVERTED: x = x_max - raw_x, y = y_max - raw_y (sub w8, max, raw)
 *   buf[7..8]: 12-bit pressure ((buf[7] & 0x0f) << 8) | buf[8]
 *   buf[9..10]: s16 BE tilt_x; buf[11..12]: s16 BE tilt_y
 *   buf[13..14]: u16 BE azimuth (ABS_Z)
 */
static void fts_input_pen_report(struct fts_ts_data *ts, const u8 *buf)
{
	bool inrange = !!((buf[2] >> 5) & 0x01);
	bool tip = !!(buf[2] & 0x01);
	bool btn1 = !!((buf[2] >> 1) & 0x01);
	bool btn2 = !!((buf[2] >> 3) & 0x01);
	u8 flag = buf[3] >> 6;
	u16 raw_x = ((u16)(buf[3] & 0x0f) << 8) | buf[4];
	u16 raw_y = ((u16)(buf[5] & 0x0f) << 8) | buf[6];
	int x = (int)ts->x_max - (int)raw_x;
	int y = (int)ts->y_max - (int)raw_y;
	u16 pressure = ((u16)(buf[7] & 0x0f) << 8) | buf[8];
	s16 tilt_x = (s16)(((u16)buf[9] << 8) | buf[10]);
	s16 tilt_y = (s16)(((u16)buf[11] << 8) | buf[12]);
	u16 azimuth = ((u16)buf[13] << 8) | buf[14];
	bool pen_present = inrange || (flag == 0 || flag == 2);

	if (!ts->pen_dev)
		return;

	input_report_key(ts->pen_dev, BTN_STYLUS, btn1 ? 1 : 0);
	input_report_key(ts->pen_dev, BTN_STYLUS2, btn2 ? 1 : 0);

	if (pen_present && (tip || inrange)) {
		input_report_abs(ts->pen_dev, ABS_X,
				 clamp_t(int, x, ts->x_min, ts->x_max));
		input_report_abs(ts->pen_dev, ABS_Y,
				 clamp_t(int, y, ts->y_min, ts->y_max));
		input_report_abs(ts->pen_dev, ABS_Z,
				 clamp_t(u32, azimuth, 0, 36000));
		input_report_abs(ts->pen_dev, ABS_PRESSURE,
				 clamp_t(u32, pressure, 0, 4096));
		input_report_abs(ts->pen_dev, ABS_TILT_X,
				 clamp_t(int, tilt_x, -9000, 9000));
		input_report_abs(ts->pen_dev, ABS_TILT_Y,
				 clamp_t(int, tilt_y, -9000, 9000));
		input_report_key(ts->pen_dev, BTN_TOOL_PEN, 1);
		input_report_key(ts->pen_dev, BTN_TOUCH,
				 (tip && pressure > 0) ? 1 : 0);
		input_sync(ts->pen_dev);
		ts->pen_down = true;
	} else if (ts->pen_down) {
		input_report_abs(ts->pen_dev, ABS_X,
				 clamp_t(int, x, ts->x_min, ts->x_max));
		input_report_abs(ts->pen_dev, ABS_Y,
				 clamp_t(int, y, ts->y_min, ts->y_max));
		input_report_abs(ts->pen_dev, ABS_PRESSURE, 0);
		input_report_key(ts->pen_dev, BTN_TOUCH, 0);
		input_report_key(ts->pen_dev, BTN_TOOL_PEN, 0);
		input_sync(ts->pen_dev);
		ts->pen_down = false;
	}
}

/*
 * Calibrated from stock.elf::fts_irq_handler (0xffffff8008a947e4..08a95088)
 * and stock.elf::fts_input_report_b (0xffffff8008a952e4..08a95754).
 */
static irqreturn_t fts_irq_handler(int irq, void *dev_id)
{
	struct fts_ts_data *ts = dev_id;
	u8 buf[FTS_POINT_DATA_LEN] = { 0 };
	unsigned long active_slots = 0;
	u8 pkt_type;
	u32 base, count, i;

	if (!ts || (ts->suspended && !ts->gesture_suspended))
		return IRQ_HANDLED;

	mutex_lock(&ts->lock);
	if (fts_i2c_read(ts->client, FTS_REG_TOUCH_DATA, buf, sizeof(buf)) < 0)
		goto out;

	/* Reject all-0xFF invalid frame (stock.elf @ 0xffffff8008a94a74..08a94aa0) */
	if (buf[1] == 0xff && buf[2] == 0xff && buf[3] == 0xff && buf[4] == 0xff)
		goto out;

	pkt_type = buf[1] >> 4;

	/* 0xB: 15-byte T-Pen active stylus frame */
	if (pkt_type == FTS_PKT_TYPE_PEN) {
		fts_input_pen_report(ts, buf);
		goto out;
	}

	if (pkt_type == FTS_PKT_TYPE_DEFAULT) {
		base = 2;
		count = ts->max_touch_num;
	} else if (pkt_type == FTS_PKT_TYPE_V2) {
		base = 2;
		count = buf[1] & 0x0f;
	} else if (pkt_type == FTS_PKT_TYPE_EXTRA) {
		base = 4;
		count = buf[1] & 0x0f;
	} else {
		goto out;
	}

	if (count > ts->max_touch_num)
		count = ts->max_touch_num;

	for (i = 0; i < count; i++) {
		u32 off = base + i * 6;
		u8 event, id, weight, area;
		u16 raw_x, raw_y;
		int x, y;

		if (off + 6 > sizeof(buf))
			break;

		/* stock.elf @ 0xffffff8008a94da8: default mode terminates on p[2] > 159 */
		if (pkt_type == FTS_PKT_TYPE_DEFAULT && buf[off + 2] > 159)
			break;

		id = buf[off + 2] >> 4;
		if (id >= ts->max_touch_num)
			continue;

		event = buf[off] >> 6;
		raw_x = ((u16)(buf[off] & 0x0f) << 8) | buf[off + 1];
		raw_y = ((u16)(buf[off + 2] & 0x0f) << 8) | buf[off + 3];
		/* stock.elf::fts_input_report_b @ 0xffffff8008a9543c / 08a9545c: inverted X/Y */
		x = (int)ts->x_max - (int)raw_x;
		y = (int)ts->y_max - (int)raw_y;
		/* stock.elf @ 0xffffff8008a94b48..08a94b80: default weight=63, area=9 */
		weight = buf[off + 4] ? buf[off + 4] : 63;
		area = buf[off + 5] ? buf[off + 5] : 9;

		if (event == 0 || event == 2) { /* DOWN or CONTACT */
			__set_bit(id, &active_slots);
			input_mt_slot(ts->input_dev, id);
			input_mt_report_slot_state(ts->input_dev,
						   MT_TOOL_FINGER, true);
			input_report_abs(ts->input_dev, ABS_MT_PRESSURE, weight);
			input_report_abs(ts->input_dev, ABS_MT_TOUCH_MAJOR, area);
			input_report_abs(ts->input_dev, ABS_MT_POSITION_X,
					 clamp_t(int, x, ts->x_min, ts->x_max));
			input_report_abs(ts->input_dev, ABS_MT_POSITION_Y,
					 clamp_t(int, y, ts->y_min, ts->y_max));
		}
	}

	for (i = 0; i < ts->max_touch_num; i++) {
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

/* Matches stock.elf::fts_gesture_suspend (0xffffff8008a98434) */
static void fts_gesture_suspend(struct fts_ts_data *ts)
{
	int i;
	u8 state = 0xff;

	if (ts->irq > 0)
		enable_irq_wake(ts->irq);

	for (i = 0; i < 5; i++) {
		fts_write_reg(ts->client, FTS_REG_GESTURE_MASK_1, 0xff);
		fts_write_reg(ts->client, FTS_REG_GESTURE_MASK_2, 0xff);
		fts_write_reg(ts->client, FTS_REG_GESTURE_MASK_5, 0xff);
		fts_write_reg(ts->client, FTS_REG_GESTURE_MASK_6, 0xff);
		fts_write_reg(ts->client, FTS_REG_GESTURE_MASK_7, 0xff);
		fts_write_reg(ts->client, FTS_REG_GESTURE_MASK_8, 0xff);
		fts_write_reg(ts->client, FTS_REG_GESTURE_EN, 0x01);
		msleep(1);
		if (fts_i2c_read(ts->client, FTS_REG_GESTURE_EN, &state, 1) == 0 &&
		    state == 0x01)
			break;
	}
}

/* Matches stock.elf::fts_gesture_resume (0xffffff8008a9858c) */
static void fts_gesture_resume(struct fts_ts_data *ts)
{
	int i;
	u8 state = 0xff;

	if (ts->irq > 0)
		disable_irq_wake(ts->irq);

	for (i = 0; i < 5; i++) {
		fts_write_reg(ts->client, FTS_REG_GESTURE_EN, 0x00);
		msleep(1);
		if (fts_i2c_read(ts->client, FTS_REG_GESTURE_EN, &state, 1) == 0 &&
		    state == 0x00)
			break;
	}
}

/* Matches stock.elf::fts_resume_work (0xffffff8008a9439c) */
static void fts_resume_work(struct work_struct *work)
{
	struct fts_ts_data *ts =
		container_of(work, struct fts_ts_data, resume_work);

	mutex_lock(&ts->lock);
	if (!ts->suspended) {
		mutex_unlock(&ts->lock);
		return;
	}

	ts->suspended = false;
	if (ts->pinctrl && !IS_ERR_OR_NULL(ts->pins_resume))
		pinctrl_select_state(ts->pinctrl, ts->pins_resume);
	if (gpio_is_valid(ts->reset_gpio))
		gpio_set_value_cansleep(ts->reset_gpio, 1);

	fts_release_all_finger(ts);

	if (ts->gesture_suspended) {
		fts_gesture_resume(ts);
		ts->gesture_suspended = false;
	} else {
		fts_reset_proc(ts, 200);
		fts_irq_enable(ts);
	}
	mutex_unlock(&ts->lock);
}

/* Matches stock.elf::fb_notifier_callback (0xffffff8008a9449c) */
static int fts_fb_notifier_callback(struct notifier_block *self,
				    unsigned long event, void *data)
{
	struct fts_ts_data *ts =
		container_of(self, struct fts_ts_data, fb_notif);
	struct fb_event *evdata = data;
	int *blank;

	if (!evdata || !evdata->data)
		return 0;

	blank = evdata->data;
	if (event == FB_EVENT_BLANK && *blank == FB_BLANK_UNBLANK) {
		schedule_work(&ts->resume_work);
	} else if (event == FB_EARLY_EVENT_BLANK &&
		   *blank == FB_BLANK_POWERDOWN) {
		cancel_work_sync(&ts->resume_work);
		mutex_lock(&ts->lock);
		if (!ts->suspended) {
			if (tct_touch_double_wakeup_enabled()) {
				fts_gesture_suspend(ts);
				ts->gesture_suspended = true;
			} else {
				fts_irq_disable(ts);
				fts_write_reg(ts->client, FTS_REG_POWER_MODE,
					      0x03);
				if (gpio_is_valid(ts->reset_gpio))
					gpio_set_value_cansleep(ts->reset_gpio, 0);
				if (ts->pinctrl &&
				    !IS_ERR_OR_NULL(ts->pins_suspend))
					pinctrl_select_state(ts->pinctrl,
							     ts->pins_suspend);
				ts->gesture_suspended = false;
			}
			fts_release_all_finger(ts);
			ts->suspended = true;
		}
		mutex_unlock(&ts->lock);
	}
	return 0;
}

static int fts_set_charger_mode(void *priv, bool enable)
{
	struct fts_ts_data *ts = priv;

	return fts_write_reg(ts->client, FTS_REG_CHARGER_MODE, enable ? 1 : 0);
}

static int fts_set_glove_mode(void *priv, bool enable)
{
	struct fts_ts_data *ts = priv;

	return fts_write_reg(ts->client, FTS_REG_GLOVE_MODE, enable ? 1 : 0);
}

static const struct tct_touch_ops fts_tct_ops = {
	.name = "ft8205",
	.set_charger_mode = fts_set_charger_mode,
	.set_glove_mode = fts_set_glove_mode,
};

static ssize_t fts_test_show(struct device *dev, struct device_attribute *attr,
			     char *buf)
{
	struct fts_ts_data *ts = dev_get_drvdata(dev);

	return scnprintf(buf, PAGE_SIZE, "FT8205 id=0x%02x%02x fw=0x%02x\n",
			 ts->chip_id_h, ts->chip_id_l, ts->fw_ver);
}

static DEVICE_ATTR_RO(fts_test);

static int fts_input_init(struct fts_ts_data *ts)
{
	struct input_dev *idev;
	struct input_dev *pdev;
	int ret;

	idev = input_allocate_device();
	if (!idev)
		return -ENOMEM;

	idev->name = FTS_INPUT_NAME;
	idev->id.bustype = BUS_I2C;
	idev->dev.parent = ts->dev;

	__set_bit(EV_SYN, idev->evbit);
	__set_bit(EV_ABS, idev->evbit);
	__set_bit(EV_KEY, idev->evbit);
	__set_bit(BTN_TOUCH, idev->keybit);
	__set_bit(INPUT_PROP_DIRECT, idev->propbit);

	ret = input_mt_init_slots(idev, ts->max_touch_num, INPUT_MT_DIRECT);
	if (ret) {
		input_free_device(idev);
		return ret;
	}

	input_set_abs_params(idev, ABS_MT_POSITION_X, ts->x_min, ts->x_max, 0, 0);
	input_set_abs_params(idev, ABS_MT_POSITION_Y, ts->y_min, ts->y_max, 0, 0);
	input_set_abs_params(idev, ABS_MT_PRESSURE, 0, 255, 0, 0);
	input_set_abs_params(idev, ABS_MT_TOUCH_MAJOR, 0, 255, 0, 0);

	ret = input_register_device(idev);
	if (ret) {
		input_free_device(idev);
		return ret;
	}
	ts->input_dev = idev;

	/* Active stylus (T-Pen) input device matching stock.elf @ 0xffffff8008a939e8 */
	pdev = input_allocate_device();
	if (!pdev) {
		ret = -ENOMEM;
		goto err_unreg_touch;
	}

	pdev->name = FTS_PEN_INPUT_NAME;
	pdev->id.bustype = BUS_I2C;
	pdev->dev.parent = ts->dev;

	__set_bit(EV_SYN, pdev->evbit);
	__set_bit(EV_ABS, pdev->evbit);
	__set_bit(EV_KEY, pdev->evbit);
	__set_bit(BTN_TOOL_PEN, pdev->keybit);
	__set_bit(BTN_TOUCH, pdev->keybit);
	__set_bit(BTN_STYLUS, pdev->keybit);
	__set_bit(BTN_STYLUS2, pdev->keybit);
	__set_bit(INPUT_PROP_DIRECT, pdev->propbit);

	input_set_abs_params(pdev, ABS_X, ts->x_min, ts->x_max, 0, 0);
	input_set_abs_params(pdev, ABS_Y, ts->y_min, ts->y_max, 0, 0);
	input_set_abs_params(pdev, ABS_PRESSURE, 0, 4096, 0, 0);
	input_set_abs_params(pdev, ABS_TILT_X, -9000, 9000, 0, 0);
	input_set_abs_params(pdev, ABS_TILT_Y, -9000, 9000, 0, 0);
	input_set_abs_params(pdev, ABS_Z, 0, 36000, 0, 0);

	ret = input_register_device(pdev);
	if (ret) {
		input_free_device(pdev);
		goto err_unreg_touch;
	}
	ts->pen_dev = pdev;
	return 0;

err_unreg_touch:
	input_unregister_device(ts->input_dev);
	ts->input_dev = NULL;
	return ret;
}

static int fts_ts_probe(struct i2c_client *client,
			const struct i2c_device_id *id)
{
	struct device_node *np = client->dev.of_node;
	struct fts_ts_data *ts;
	u32 coords[4] = { 0, 0, FTS_DEFAULT_MAX_X, FTS_DEFAULT_MAX_Y };
	int ret;

	/* Mandatory panel mutual-exclusion gate BEFORE touching GPIO/IRQ/I2C */
	if (!eternals11_touch_panel_match(FTS_PANEL_KEY))
		return -ENODEV;

	if (!i2c_check_functionality(client->adapter, I2C_FUNC_I2C))
		return -ENODEV;

	ts = devm_kzalloc(&client->dev, sizeof(*ts), GFP_KERNEL);
	if (!ts)
		return -ENOMEM;

	ts->client = client;
	ts->dev = &client->dev;
	ts->reset_gpio = -EINVAL;
	ts->irq_gpio = -EINVAL;
	ts->max_touch_num = FTS_DEFAULT_MAX_TOUCH;
	mutex_init(&ts->lock);
	INIT_WORK(&ts->resume_work, fts_resume_work);

	if (np) {
		if (of_property_read_u32_array(np, "focaltech,display-coords",
					       coords, 4) == 0) {
			ts->x_min = coords[0];
			ts->y_min = coords[1];
			ts->x_max = coords[2];
			ts->y_max = coords[3];
		} else {
			ts->x_max = FTS_DEFAULT_MAX_X;
			ts->y_max = FTS_DEFAULT_MAX_Y;
		}
		of_property_read_u32(np, "focaltech,max-touch-number",
				     &ts->max_touch_num);
		if (ts->max_touch_num == 0 || ts->max_touch_num > 10)
			ts->max_touch_num = FTS_DEFAULT_MAX_TOUCH;
		ts->reset_gpio = of_get_named_gpio(np, "focaltech,reset-gpio", 0);
		ts->irq_gpio = of_get_named_gpio(np, "focaltech,irq-gpio", 0);
	}

	ts->pinctrl = devm_pinctrl_get(&client->dev);
	if (!IS_ERR(ts->pinctrl)) {
		ts->pins_resume = pinctrl_lookup_state(ts->pinctrl,
						       "touch_i2c_resume");
		ts->pins_suspend = pinctrl_lookup_state(ts->pinctrl,
							"touch_i2c_suspend");
		if (!IS_ERR_OR_NULL(ts->pins_resume))
			pinctrl_select_state(ts->pinctrl, ts->pins_resume);
	} else {
		ts->pinctrl = NULL;
	}

	if (gpio_is_valid(ts->reset_gpio)) {
		ret = gpio_request_one(ts->reset_gpio, GPIOF_OUT_INIT_HIGH,
				       "fts_reset_gpio");
		if (ret) {
			dev_err(ts->dev, "request reset gpio failed: %d\n", ret);
			return ret;
		}
	}

	if (gpio_is_valid(ts->irq_gpio)) {
		ret = gpio_request_one(ts->irq_gpio, GPIOF_IN, "fts_irq_gpio");
		if (ret) {
			dev_err(ts->dev, "request irq gpio failed: %d\n", ret);
			goto err_rst_gpio;
		}
	}

	/*
	 * Match stock.elf::fts_ts_probe: reset_gpio is already initialized HIGH;
	 * read chip ID directly first so we do not glitch an active TDDI panel,
	 * and only toggle reset_gpio if the initial read fails.
	 */
	ret = fts_i2c_read(client, FTS_REG_CHIP_ID_H, &ts->chip_id_h, 1);
	if (ret < 0 || ts->chip_id_h == 0x00 || ts->chip_id_h == 0xff) {
		fts_reset_proc(ts, 200);
		ret = fts_i2c_read(client, FTS_REG_CHIP_ID_H, &ts->chip_id_h, 1);
	}
	if (ret < 0) {
		dev_err(ts->dev, "read chip id failed (%d), aborting probe\n",
			ret);
		goto err_irq_gpio;
	}
	fts_i2c_read(client, FTS_REG_CHIP_ID_L, &ts->chip_id_l, 1);
	fts_i2c_read(client, FTS_REG_FW_VER, &ts->fw_ver, 1);
	dev_info(ts->dev, "FT8205 probed chip_id=0x%02x%02x fw=0x%02x\n",
		 ts->chip_id_h, ts->chip_id_l, ts->fw_ver);

	ret = fts_input_init(ts);
	if (ret) {
		dev_err(ts->dev, "input init failed: %d\n", ret);
		goto err_irq_gpio;
	}

	i2c_set_clientdata(client, ts);

	ts->irq = gpio_is_valid(ts->irq_gpio) ? gpio_to_irq(ts->irq_gpio)
					      : client->irq;
	if (ts->irq > 0) {
		ret = request_threaded_irq(ts->irq, NULL, fts_irq_handler,
					   IRQF_TRIGGER_FALLING | IRQF_ONESHOT,
					   FTS_INPUT_NAME, ts);
		if (ret) {
			dev_err(ts->dev, "request irq %d failed: %d\n",
				ts->irq, ret);
			goto err_input;
		}
		ts->irq_enabled = true;
	}

	ts->fb_notif.notifier_call = fts_fb_notifier_callback;
	ret = fb_register_client(&ts->fb_notif);
	if (ret) {
		dev_err(ts->dev, "fb_register_client failed: %d\n", ret);
		goto err_irq;
	}

	device_create_file(&client->dev, &dev_attr_fts_test);
	tct_touch_register_ops(&fts_tct_ops, ts);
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
err_rst_gpio:
	if (gpio_is_valid(ts->reset_gpio))
		gpio_free(ts->reset_gpio);
	return ret;
}

static int fts_ts_remove(struct i2c_client *client)
{
	struct fts_ts_data *ts = i2c_get_clientdata(client);

	if (!ts)
		return 0;

	tct_touch_unregister_ops(&fts_tct_ops);
	device_remove_file(&client->dev, &dev_attr_fts_test);
	fb_unregister_client(&ts->fb_notif);
	cancel_work_sync(&ts->resume_work);
	if (ts->irq > 0)
		free_irq(ts->irq, ts);
	if (ts->pen_dev)
		input_unregister_device(ts->pen_dev);
	if (ts->input_dev)
		input_unregister_device(ts->input_dev);
	if (gpio_is_valid(ts->irq_gpio))
		gpio_free(ts->irq_gpio);
	if (gpio_is_valid(ts->reset_gpio))
		gpio_free(ts->reset_gpio);
	return 0;
}

static const struct i2c_device_id fts_ts_id[] = {
	{ FTS_INPUT_NAME, 0 },
	{ }
};
MODULE_DEVICE_TABLE(i2c, fts_ts_id);

static const struct of_device_id fts_dt_match[] = {
	{ .compatible = "focaltech,fts" },
	{ }
};
MODULE_DEVICE_TABLE(of, fts_dt_match);

static struct i2c_driver fts_ts_driver = {
	.probe = fts_ts_probe,
	.remove = fts_ts_remove,
	.driver = {
		.name = FTS_INPUT_NAME,
		.of_match_table = fts_dt_match,
	},
	.id_table = fts_ts_id,
};

module_i2c_driver(fts_ts_driver);

MODULE_DESCRIPTION("FocalTech FT8205 Touchscreen + T-Pen Driver (eternals_11)");
MODULE_LICENSE("GPL v2");
