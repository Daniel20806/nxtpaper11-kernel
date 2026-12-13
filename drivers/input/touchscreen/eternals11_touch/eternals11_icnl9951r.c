// SPDX-License-Identifier: GPL-2.0
/*
 * Chipone ICNL9951R TDDI Touchscreen + Active Stylus (T-Pen) driver
 * Calibrated strictly against work/stock.elf for TCL NXTPAPER 11
 * (eternals11_icnl9951r_zs_inx_fhd_dsi_vdo).
 *
 * DTBO registration: I2C0 @ 0x58, compatible = "chipone-tddi".
 * Actual TCS normal-mode I2C 7-bit address in stock.elf: 0x59 (89).
 * Onboard Flash safety: never erases or overwrites IC Flash.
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

#define CTS_PANEL_KEY			"eternals11_icnl9951r"
#define CTS_TOUCH_INPUT_NAME		"chipone-tddi"
#define CTS_PEN_INPUT_NAME		"chipone-tddi,pen"
#define CTS_FW_NAME			"chipone_firmware.bin"

#define CTS_DEFAULT_X_RES		1200
#define CTS_DEFAULT_Y_RES		2000
#define CTS_MAX_TOUCH			10
#define CTS_MAX_STYLUS			4

/*
 * Chipone TCS protocol constants calibrated from stock.elf:
 *   - cts_tcs_read          @ 0xffffff8008acb8ac: I2C addr 0x59 (89), 6-byte TX, rlen+5 RX
 *   - cts_tcs_write         @ 0xffffff8008acb990: I2C addr 0x59 (89), wlen+8 TX
 *   - cts_tcs_get_fw_ver    @ 0xffffff8008acbaf0: cmd 0x4005 (16389), rlen=4
 *   - cts_tcs_get_touchinfo @ 0xffffff8008acd334: cmd 0x4103 (16643), rlen=57 (RX 62)
 *   - cts_tcs_set_pwr_mode  @ 0xffffff8008acdab8: cmd 0x6204 (25092), wlen=1 (2=sleep, 3=gesture)
 */
#define CTS_DEV_NORMAL_MODE_I2CADDR	0x59
#define CTS_TCS_CMD_GET_FW_VER		0x4005
#define CTS_TCS_CMD_GET_TOUCHINFO	0x4103
#define CTS_TCS_CMD_SET_PWR_MODE	0x6204
#define CTS_TCS_TOUCHINFO_SIZE		57
#define CTS_TCS_TAIL_SIZE		5
#define CTS_TCS_PWR_SLEEP		2
#define CTS_TCS_PWR_GESTURE		3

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
	bool gesture_suspended;
	bool pen_down;
	u8 prev_finger_state[CTS_MAX_TOUCH];
};

static int cts_tcs_xfer_read(struct cts_ts_data *ts, u16 cmd, u8 *rbuf,
			     u16 rlen, bool check_ecode)
{
	u8 tx[6];
	u8 rx[CTS_TCS_TOUCHINFO_SIZE + CTS_TCS_TAIL_SIZE + 8];
	u16 rx_total = rlen + CTS_TCS_TAIL_SIZE;
	u16 cmd_rd = cmd & ~0x2000;
	u8 sum;
	struct i2c_msg msgs[2];
	int ret, retry;

	if (rx_total > sizeof(rx))
		return -EINVAL;

	/* stock.elf::cts_tcs_read @ 0xffffff8008acb8e0..08acb904 */
	tx[0] = cmd_rd & 0xff;
	tx[1] = (cmd_rd >> 8) & 0xff;
	tx[2] = rlen & 0xff;
	tx[3] = (rlen >> 8) & 0xff;
	sum = tx[0] + tx[1] + tx[2] + tx[3];
	tx[4] = ~sum;
	tx[5] = 0x01;

	msgs[0].addr = CTS_DEV_NORMAL_MODE_I2CADDR;
	msgs[0].flags = 0;
	msgs[0].len = sizeof(tx);
	msgs[0].buf = tx;

	msgs[1].addr = CTS_DEV_NORMAL_MODE_I2CADDR;
	msgs[1].flags = I2C_M_RD;
	msgs[1].len = rx_total;
	msgs[1].buf = rx;

	for (retry = 0; retry < 3; retry++) {
		ret = i2c_transfer(ts->client->adapter, msgs, 2);
		if (ret == 2) {
			if (check_ecode && rx[rlen] != 0)
				return -EIO;
			memcpy(rbuf, rx, rlen);
			return 0;
		}
		msleep(10);
	}
	return ret < 0 ? ret : -EIO;
}

/* Matches stock.elf::cts_tcs_write (0xffffff8008acb990) */
static int cts_tcs_write(struct cts_ts_data *ts, u16 cmd,
			 const u8 *wbuf, u16 wlen)
{
	u8 tx[64];
	u16 cmd_wr = cmd & ~0x4000;
	u16 tx_len;
	u8 sum;
	struct i2c_msg msg;
	int i, ret, retry;

	if (wlen + 8 > sizeof(tx))
		return -EINVAL;

	tx[0] = cmd_wr & 0xff;
	tx[1] = (cmd_wr >> 8) & 0xff;
	tx[2] = wlen & 0xff;
	tx[3] = (wlen >> 8) & 0xff;
	sum = tx[0] + tx[1] + tx[2] + tx[3];
	tx[4] = ~sum;
	tx[5] = 0x01;

	if (wlen > 0 && wbuf) {
		u8 dsum = 0;

		memcpy(&tx[6], wbuf, wlen);
		for (i = 0; i < wlen; i++)
			dsum += wbuf[i];
		tx[6 + wlen] = ~dsum;
		tx[7 + wlen] = 0x01;
		tx_len = wlen + 8;
	} else {
		tx_len = 6;
	}

	msg.addr = CTS_DEV_NORMAL_MODE_I2CADDR;
	msg.flags = 0;
	msg.len = tx_len;
	msg.buf = tx;

	for (retry = 0; retry < 3; retry++) {
		ret = i2c_transfer(ts->client->adapter, &msg, 1);
		if (ret == 1)
			return 0;
		msleep(10);
	}
	return ret < 0 ? ret : -EIO;
}

static int cts_tcs_get_fw_ver(struct cts_ts_data *ts, u16 *fw_ver)
{
	u8 buf[4] = { 0 };
	int ret;

	ret = cts_tcs_xfer_read(ts, CTS_TCS_CMD_GET_FW_VER, buf, 4, true);
	if (ret == 0 && fw_ver)
		*fw_ver = (u16)buf[0] | ((u16)buf[1] << 8);
	return ret;
}

static int cts_tcs_set_pwr_mode(struct cts_ts_data *ts, u8 mode)
{
	return cts_tcs_write(ts, CTS_TCS_CMD_SET_PWR_MODE, &mode, 1);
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
			ts->prev_finger_state[i] = 0;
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

/*
 * 5-byte finger messages calibrated from stock.elf::cts_plat_process_touch_msg
 * (0xffffff8008acf45c..08acf6f0):
 *   hdr = le16(&m[0]): event = hdr & 0x0f (1..3 active, 4 up), id = (hdr >> 4) & 0x0f
 *   raw_x = (hdr & 0x0f00) | m[2], raw_y = ((hdr >> 4) & 0x0f00) | m[3]
 *   INVERTED: x = (x_res - 1 - raw_x) & 0xffff, y = (y_res - 1 - raw_y) & 0xffff
 *   ABS_MT_TOUCH_MAJOR = m[4] & 0xf0, ABS_MT_PRESSURE = m[4] >> 4
 */
static void cts_plat_process_touch_msg(struct cts_ts_data *ts,
				       const u8 *msgs, u8 num)
{
	u8 cur_state[CTS_MAX_TOUCH] = { 0 };
	int active_cnt = 0;
	u8 i;

	if (!ts->input_dev || num == 0 || num > CTS_MAX_TOUCH)
		return;

	for (i = 0; i < num; i++) {
		const u8 *m = &msgs[i * 5];
		u16 hdr = (u16)m[0] | ((u16)m[1] << 8);
		u8 event = hdr & 0x0f;
		u8 id = (hdr >> 4) & 0x0f;
		u16 raw_x = (hdr & 0x0f00) | m[2];
		u16 raw_y = ((hdr >> 4) & 0x0f00) | m[3];
		u16 x = (ts->x_res - 1 - raw_x) & 0xffff;
		u16 y = (ts->y_res - 1 - raw_y) & 0xffff;

		if (id >= CTS_MAX_TOUCH)
			continue;

		if (event == 1 || event == 2 || event == 3) {
			cur_state[id] = 1;
			active_cnt++;
			input_mt_slot(ts->input_dev, id);
			input_mt_report_slot_state(ts->input_dev,
						   MT_TOOL_FINGER, true);
			input_report_abs(ts->input_dev, ABS_MT_POSITION_X,
					 clamp_t(u32, x, 0, ts->x_res));
			input_report_abs(ts->input_dev, ABS_MT_POSITION_Y,
					 clamp_t(u32, y, 0, ts->y_res));
			input_report_abs(ts->input_dev, ABS_MT_TOUCH_MAJOR,
					 m[4] & 0xf0);
			input_report_abs(ts->input_dev, ABS_MT_PRESSURE,
					 m[4] >> 4);
		}
	}

	for (i = 0; i < CTS_MAX_TOUCH; i++) {
		if (ts->prev_finger_state[i] && !cur_state[i]) {
			input_mt_slot(ts->input_dev, i);
			input_mt_report_slot_state(ts->input_dev,
						   MT_TOOL_FINGER, false);
		}
		ts->prev_finger_state[i] = cur_state[i];
	}

	input_report_key(ts->input_dev, BTN_TOUCH, active_cnt > 0 ? 1 : 0);
	input_sync(ts->input_dev);
}

/*
 * 13-byte stylus messages calibrated from stock.elf::cts_plat_process_stylus_msg
 * (0xffffff8008acf6f4..08acf930):
 *   hdr = le16(&m[0]): event = hdr & 0x0f (1..3 active, 4 up)
 *   x = (hdr & 0x0f00) | m[2], y = ((hdr >> 4) & 0x0f00) | m[3] (NOT inverted)
 *   pressure = ((m[10] & 0x1f) << 8) | m[9]
 *   BTN_STYLUS = (m[10] >> 5) & 1, BTN_STYLUS2 = (m[10] >> 6) & 1
 *   tilt_x = (s8)m[11], tilt_y = (s8)m[12]
 */
static void cts_plat_process_stylus_msg(struct cts_ts_data *ts,
					const u8 *msgs, u8 num)
{
	int active_cnt = 0;
	u8 i;

	if (!ts->pen_dev || num == 0 || num > CTS_MAX_STYLUS)
		return;

	for (i = 0; i < num; i++) {
		const u8 *m = &msgs[i * 13];
		u16 hdr = (u16)m[0] | ((u16)m[1] << 8);
		u8 event = hdr & 0x0f;
		u16 x = (hdr & 0x0f00) | m[2];
		u16 y = ((hdr >> 4) & 0x0f00) | m[3];
		u16 pressure = ((u16)(m[10] & 0x1f) << 8) | m[9];
		bool btn1 = !!((m[10] >> 5) & 0x01);
		bool btn2 = !!((m[10] >> 6) & 0x01);
		s8 tx = (s8)m[11];
		s8 ty = (s8)m[12];

		input_report_key(ts->pen_dev, BTN_STYLUS, btn1 ? 1 : 0);
		input_report_key(ts->pen_dev, BTN_STYLUS2, btn2 ? 1 : 0);

		if (event == 1 || event == 2 || event == 3) {
			active_cnt++;
			input_report_abs(ts->pen_dev, ABS_X,
					 clamp_t(u32, x, 0, ts->x_res));
			input_report_abs(ts->pen_dev, ABS_Y,
					 clamp_t(u32, y, 0, ts->y_res));
			input_report_abs(ts->pen_dev, ABS_PRESSURE,
					 clamp_t(u32, pressure, 0, 4095));
			input_report_abs(ts->pen_dev, ABS_TILT_X,
					 clamp_t(int, tx, -60, 60));
			input_report_abs(ts->pen_dev, ABS_TILT_Y,
					 clamp_t(int, ty, -60, 60));
		}
	}

	input_report_key(ts->pen_dev, BTN_TOUCH, active_cnt > 0 ? 1 : 0);
	input_report_key(ts->pen_dev, BTN_TOOL_PEN, active_cnt > 0 ? 1 : 0);
	input_sync(ts->pen_dev);
	ts->pen_down = (active_cnt > 0);
}

/* Matches stock.elf::cts_irq_handler (0xffffff8008abfca4..08abfe08) */
static irqreturn_t cts_plat_irq_handler(int irq, void *dev_id)
{
	struct cts_ts_data *ts = dev_id;
	u8 buf[CTS_TCS_TOUCHINFO_SIZE] = { 0 };
	u8 pkt_type;

	if (!ts || (ts->suspended && !ts->gesture_suspended))
		return IRQ_HANDLED;

	mutex_lock(&ts->lock);
	if (cts_tcs_xfer_read(ts, CTS_TCS_CMD_GET_TOUCHINFO, buf,
			      CTS_TCS_TOUCHINFO_SIZE, false) < 0)
		goto out;

	/* stock.elf @ 0xffffff8008abfd80..08abfdcc: require (buf[1] & 0x30) == 0x10 */
	if ((buf[1] & 0x30) != 0x10)
		goto out;

	pkt_type = buf[1] >> 6;
	if (pkt_type == 1) {
		cts_plat_process_touch_msg(ts, &buf[3], buf[1] & 0x0f);
	} else if (pkt_type == 2) {
		cts_plat_process_stylus_msg(ts, &buf[4], buf[3] & 0x0f);
	}

out:
	mutex_unlock(&ts->lock);
	return IRQ_HANDLED;
}

static void cts_firmware_upgrade_work(struct work_struct *work)
{
	struct cts_ts_data *ts =
		container_of(to_delayed_work(work), struct cts_ts_data, fw_work);
	const struct firmware *fw = NULL;

	/* Read-only check; ICNL9951R runs from onboard Flash without overwriting it */
	if (request_firmware(&fw, CTS_FW_NAME, ts->dev) == 0 && fw) {
		dev_info(ts->dev, "found optional %s (%zu bytes); keeping onboard flash FW\n",
			 CTS_FW_NAME, fw->size);
		release_firmware(fw);
	}
}

/* Matches stock.elf::cts_resume (0xffffff8008abd32c) & cts_resume_device (0xffffff8008ac0810) */
static void cts_resume_work_func(struct work_struct *work)
{
	struct cts_ts_data *ts =
		container_of(work, struct cts_ts_data, resume_work);
	u16 ver = 0;
	int i;

	mutex_lock(&ts->lock);
	if (!ts->suspended) {
		mutex_unlock(&ts->lock);
		return;
	}

	if (ts->gesture_suspended) {
		if (ts->irq > 0)
			disable_irq_wake(ts->irq);
		cts_irq_disable(ts);
		ts->gesture_suspended = false;
	}

	for (i = 0; i < 3; i++) {
		cts_plat_reset_device(ts);
		if (cts_tcs_get_fw_ver(ts, &ver) == 0) {
			ts->fw_ver = ver;
			break;
		}
	}

	ts->suspended = false;
	cts_plat_release_all_touch(ts);
	cts_irq_enable(ts);
	mutex_unlock(&ts->lock);
}

/* Matches stock.elf::fb_notifier_callback (0xffffff8008abda24) & cts_suspend (0xffffff8008abd224) */
static int cts_fb_notifier_callback(struct notifier_block *self,
				    unsigned long event, void *data)
{
	struct cts_ts_data *ts =
		container_of(self, struct cts_ts_data, fb_notif);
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
				cts_tcs_set_pwr_mode(ts, CTS_TCS_PWR_GESTURE);
				if (ts->irq > 0)
					enable_irq_wake(ts->irq);
				ts->gesture_suspended = true;
			} else {
				cts_tcs_set_pwr_mode(ts, CTS_TCS_PWR_SLEEP);
				cts_irq_disable(ts);
				cts_plat_release_all_touch(ts);
				if (gpio_is_valid(ts->rst_gpio)) {
					gpio_set_value_cansleep(ts->rst_gpio, 0);
					msleep(20);
				}
				ts->gesture_suspended = false;
			}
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

	/* Probe via TCS protocol at 0x59 (stock.elf::cts_tcs_get_fw_ver @ 0xffffff8008acbaf0) */
	ret = cts_tcs_get_fw_ver(ts, &ts->fw_ver);
	if (ret < 0) {
		dev_err(ts->dev, "ICNL9951R TCS probe @ 0x%02x failed (%d), aborting\n",
			CTS_DEV_NORMAL_MODE_I2CADDR, ret);
		goto err_irq_gpio;
	}
	dev_info(ts->dev, "ICNL9951R TCS probed @ 0x%02x fw_ver=0x%04x (%ux%u)\n",
		 CTS_DEV_NORMAL_MODE_I2CADDR, ts->fw_ver, ts->x_res, ts->y_res);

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
