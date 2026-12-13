// SPDX-License-Identifier: GPL-2.0
/*
 * Himax HX83102J TDDI Touchscreen + Active Stylus (T-Pen) I2C driver
 * Calibrated strictly against work/stock.elf for TCL NXTPAPER 11
 * (eternals11_hx83102j_zs_inx_fhd_dsi_vdo).
 * I2C0 @ 0x48, compatible = "himax,hxcommon", onboard Flash (non-Zero-Flash).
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

/*
 * Himax Incell AHB / I2C registers calibrated from stock.elf:
 *   - himax_mcu_in_cmd_init @ 0xffffff8008ab19bc: addr_event_stack = 0x30
 *   - himax_mcu_tp_info_check @ 0xffffff8008ab5acc / 0xffffff8008ab5c18:
 *       0x1000719c byte[3] = HX_STYLUS_FUNC (default 1)
 *       0x100071fc byte[2] = HX_STYLUS_ID_V2 (default 0)
 *       0x100071fc byte[3] = HX_STYLUS_RATIO (default 1)
 *   - himax_report_data_init @ 0xffffff8008ab87a8..08ab881c:
 *       coord_size = 56 bytes (10 pts), +12 bytes when stylus enabled -> 68 bytes
 */
#define HX_REG_AHB_ADDR_0	0x00
#define HX_REG_AHB_RDATA_0	0x08
#define HX_REG_AHB_ACCESS_DIR	0x0c
#define HX_REG_EVENT_STACK	0x30
#define HX_REG_I2C_PSW_LB	0x31
#define HX_REG_I2C_PSW_UB	0x32
#define HX_ADDR_ICID		0x900000d0U
#define HX_ADDR_STYLUS_FUNC	0x1000719cU
#define HX_ADDR_STYLUS_INFO	0x100071fcU

#define HX_COORD_DATA_LEN	56
#define HX_STYLUS_TAIL_LEN	12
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
	u8 stylus_func;
	u8 stylus_id_v2;
	u8 stylus_ratio;
	int event_len;
	int fw_retry;
	bool fw_loaded;
	bool irq_enabled;
	bool suspended;
	bool stylus_down;
	u32 pre_finger_num;
	bool pre_stylus_btn1;
	bool pre_stylus_btn2;
};

/* Matches stock.elf::himax_bus_read (0xffffff8008abc630) */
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

/* Matches stock.elf::himax_bus_write (0xffffff8008abc79c) */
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

/* Matches stock.elf::himax_stylus_leave (0xffffff8008ab9760..08ab9850) */
static void hx_stylus_leave(struct hx83102j_data *ts)
{
	if (!ts->stylus_dev || !ts->stylus_down)
		return;

	input_report_key(ts->stylus_dev, BTN_STYLUS, 0);
	input_report_key(ts->stylus_dev, BTN_STYLUS2, 0);
	input_report_key(ts->stylus_dev, BTN_TOUCH, 0);
	input_report_abs(ts->stylus_dev, ABS_PRESSURE, 0);
	input_sync(ts->stylus_dev);

	input_report_abs(ts->stylus_dev, ABS_DISTANCE, 0);
	input_report_abs(ts->stylus_dev, ABS_TILT_X, 0);
	input_report_abs(ts->stylus_dev, ABS_TILT_Y, 0);
	input_report_key(ts->stylus_dev, BTN_TOOL_RUBBER, 0);
	input_report_key(ts->stylus_dev, BTN_TOOL_PEN, 0);
	input_sync(ts->stylus_dev);

	ts->stylus_down = false;
	ts->pre_stylus_btn1 = false;
	ts->pre_stylus_btn2 = false;
}

/* Matches stock.elf::himax_report_all_leave_event (0xffffff8008abb520) */
static void hx_release_all(struct hx83102j_data *ts)
{
	int i;

	if (ts->input_dev) {
		for (i = 0; i < HX_MAX_TOUCH; i++) {
			input_mt_slot(ts->input_dev, i);
			input_report_abs(ts->input_dev, ABS_MT_TOUCH_MAJOR, 0);
			input_report_abs(ts->input_dev, ABS_MT_WIDTH_MAJOR, 0);
			input_report_abs(ts->input_dev, ABS_MT_PRESSURE, 0);
			input_mt_report_slot_state(ts->input_dev,
						   MT_TOOL_FINGER, false);
		}
		input_report_key(ts->input_dev, BTN_TOUCH, 0);
		input_sync(ts->input_dev);
		ts->pre_finger_num = 0;
	}
	hx_stylus_leave(ts);
}

/*
 * Non-Zero-Flash safety policy: verify /vendor/firmware/Himax_firmware.bin
 * availability asynchronously without overwriting onboard IC Flash.
 */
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
				 "%s unavailable after %d retries, keeping onboard IC flash FW\n",
				 HX_FW_NAME, HX_FW_RETRY_MAX);
		}
		return;
	}

	dev_info(ts->dev, "verified %s (%zu bytes); keeping onboard IC flash FW\n",
		 HX_FW_NAME, fw->size);
	ts->fw_loaded = true;
	release_firmware(fw);
}

/*
 * Decode and report 12-byte stylus tail buf[56..67]:
 *   - stock.elf::himax_parse_report_points @ 0xffffff8008ab8b20..08ab8dfc
 *   - stock.elf::himax_report_data         @ 0xffffff8008ab9640..08ab9b50
 */
static void hx_report_stylus(struct hx83102j_data *ts, const u8 *st)
{
	u32 ratio = ts->stylus_ratio ? ts->stylus_ratio : 1;
	u32 s_xmax = (ts->x_max + 1) * ratio - 1;
	u32 s_ymax = (ts->y_max + 1) * ratio - 1;
	u16 sx, sy, sp;
	s8 tx, ty;
	bool hover, btn1, btn2;

	if (!ts->stylus_dev)
		return;

	sx = ((u16)st[0] << 8) | st[1]; /* buf[len-12..len-11] */
	sy = ((u16)st[2] << 8) | st[3]; /* buf[len-10..len-9]  */
	sp = ((u16)st[4] << 8) | st[5]; /* buf[len-8..len-7]   */
	tx = (s8)st[6];                 /* buf[len-6]          */

	if (ts->stylus_id_v2) {
		/* stock.elf @ 0xffffff8008ab8b64..08ab8b70, 08ab8ce8 */
		hover = !!(st[8] & 0x01); /* buf[len-4] bit 0 */
		btn1 = !!(st[8] & 0x02);  /* buf[len-4] bit 1 */
		btn2 = !!(st[8] & 0x04);  /* buf[len-4] bit 2 */
		ty = (s8)st[7];           /* buf[len-5]       */
	} else {
		/* stock.elf @ 0xffffff8008ab8bd8..08ab8bf0 (default id_v2=0) */
		hover = !!st[7];          /* buf[len-5]       */
		btn1 = !!st[8];           /* buf[len-4]       */
		btn2 = !!st[9];           /* buf[len-3]       */
		ty = (s8)st[10];          /* buf[len-2]       */
	}

	if (sx > s_xmax || sy > s_ymax) {
		hx_stylus_leave(ts);
		return;
	}

	/* stock.elf::himax_report_data @ 0xffffff8008ab96e0..08ab99c8 */
	input_report_abs(ts->stylus_dev, ABS_X, sx);
	input_report_abs(ts->stylus_dev, ABS_Y, sy);

	if (btn1 != ts->pre_stylus_btn1) {
		input_report_key(ts->stylus_dev, BTN_STYLUS, btn1 ? 1 : 0);
		ts->pre_stylus_btn1 = btn1;
	}
	if (btn2 != ts->pre_stylus_btn2) {
		input_report_key(ts->stylus_dev, BTN_STYLUS2, btn2 ? 1 : 0);
		ts->pre_stylus_btn2 = btn2;
	}

	input_report_abs(ts->stylus_dev, ABS_TILT_X,
			 clamp_t(int, tx, -60, 60));
	input_report_abs(ts->stylus_dev, ABS_TILT_Y,
			 clamp_t(int, ty, -60, 60));
	input_report_key(ts->stylus_dev, BTN_TOOL_PEN, 1);

	if (hover) {
		input_report_key(ts->stylus_dev, BTN_TOUCH, 0);
		input_report_abs(ts->stylus_dev, ABS_DISTANCE, 1);
	} else {
		input_report_key(ts->stylus_dev, BTN_TOUCH, 1);
		input_report_abs(ts->stylus_dev, ABS_DISTANCE, 0);
		input_report_abs(ts->stylus_dev, ABS_PRESSURE,
				 clamp_t(u32, sp, 0, 4095));
	}

	input_sync(ts->stylus_dev);
	ts->stylus_down = true;
}

/*
 * Matches stock.elf:
 *   - hx83102j_read_event_stack  @ 0xffffff8008ab7824 (direct read reg 0x30)
 *   - himax_ts_operation         @ 0xffffff8008ab9ff4..08aba034 (byte checksum)
 *   - himax_parse_report_points  @ 0xffffff8008ab8ac0..08ab8fc4
 *   - himax_report_data          @ 0xffffff8008ab9218..08ab9b50
 */
static irqreturn_t hx_irq_handler(int irq, void *dev_id)
{
	struct hx83102j_data *ts = dev_id;
	u8 buf[HX_EVENT_BUF_LEN] = { 0 };
	int len, i, zero_cnt = 0;
	u32 byte_sum = 0;
	u8 raw_fnum;
	u32 finger_num;

	if (!ts || ts->suspended)
		return IRQ_HANDLED;

	mutex_lock(&ts->lock);
	len = ts->event_len;
	if (len <= 0 || len > HX_EVENT_BUF_LEN)
		len = HX_COORD_DATA_LEN;

	if (hx_bus_read(ts->client, HX_REG_EVENT_STACK, buf, len) < 0)
		goto out;

	/*
	 * Exact byte-by-byte mod-256 checksum & all-zero filter from
	 * stock.elf::himax_ts_operation @ 0xffffff8008ab9ffc..08aba034:
	 *   sum = sum(u8 buf[0..len-1]); valid iff (sum & 0xff) == 0 && zero_cnt != len.
	 */
	for (i = 0; i < len; i++) {
		byte_sum += buf[i];
		if (buf[i] == 0)
			zero_cnt++;
	}
	if ((byte_sum & 0xff) != 0 || zero_cnt == len)
		goto out;

	/*
	 * Finger count at coord_end - 4 = buf[52] (stock.elf @ 0xffffff8008aba344):
	 *   buf[52] == 0xff -> 0 fingers, else buf[52] & 0x0f.
	 */
	raw_fnum = buf[HX_COORD_DATA_LEN - 4];
	finger_num = (raw_fnum == 0xff) ? 0 : (raw_fnum & 0x0f);

	if (finger_num > 0) {
		for (i = 0; i < HX_MAX_TOUCH; i++) {
			int base = i * 4;
			u16 x = ((u16)buf[base] << 8) | buf[base + 1];
			u16 y = ((u16)buf[base + 2] << 8) | buf[base + 3];
			u8 w = buf[4 * HX_MAX_TOUCH + i]; /* buf[40 + i] */

			input_mt_slot(ts->input_dev, i);
			if (x <= ts->x_max && y <= ts->y_max) {
				input_report_abs(ts->input_dev,
						 ABS_MT_TOUCH_MAJOR, w);
				input_report_abs(ts->input_dev,
						 ABS_MT_WIDTH_MAJOR, w);
				input_report_abs(ts->input_dev,
						 ABS_MT_PRESSURE, w);
				input_report_abs(ts->input_dev,
						 ABS_MT_POSITION_X, x);
				input_report_abs(ts->input_dev,
						 ABS_MT_POSITION_Y, y);
				input_mt_report_slot_state(ts->input_dev,
							   MT_TOOL_FINGER,
							   true);
			} else {
				input_report_abs(ts->input_dev,
						 ABS_MT_TOUCH_MAJOR, 0);
				input_report_abs(ts->input_dev,
						 ABS_MT_WIDTH_MAJOR, 0);
				input_report_abs(ts->input_dev,
						 ABS_MT_PRESSURE, 0);
				input_mt_report_slot_state(ts->input_dev,
							   MT_TOOL_FINGER,
							   false);
			}
		}
		input_report_key(ts->input_dev, BTN_TOUCH, 1);
		input_sync(ts->input_dev);
	} else if (ts->pre_finger_num > 0) {
		for (i = 0; i < HX_MAX_TOUCH; i++) {
			input_mt_slot(ts->input_dev, i);
			input_report_abs(ts->input_dev, ABS_MT_TOUCH_MAJOR, 0);
			input_report_abs(ts->input_dev, ABS_MT_WIDTH_MAJOR, 0);
			input_report_abs(ts->input_dev, ABS_MT_PRESSURE, 0);
			input_mt_report_slot_state(ts->input_dev,
						   MT_TOOL_FINGER, false);
		}
		input_report_key(ts->input_dev, BTN_TOUCH, 0);
		input_sync(ts->input_dev);
	}
	ts->pre_finger_num = finger_num;

	/* Report 12-byte stylus tail when HX_STYLUS_FUNC is active */
	if (ts->stylus_func && len >= HX_COORD_DATA_LEN + HX_STYLUS_TAIL_LEN)
		hx_report_stylus(ts, &buf[HX_COORD_DATA_LEN]);

out:
	mutex_unlock(&ts->lock);
	return IRQ_HANDLED;
}

/*
 * Matches stock.elf::himax_chip_common_resume (0xffffff8008abb5e4) and
 * himax_mcu_resume_ic_action (0xffffff8008ab2768 = no-op):
 * TDDI LCM driver owns display power/reset; resume releases stale points
 * and re-enables touch IRQ without glitching shared LCM reset.
 */
static void hx_resume_work(struct work_struct *work)
{
	struct hx83102j_data *ts =
		container_of(work, struct hx83102j_data, resume_work);

	mutex_lock(&ts->lock);
	if (ts->suspended) {
		ts->suspended = false;
		hx_release_all(ts);
		hx_irq_enable(ts);
	}
	mutex_unlock(&ts->lock);
}

/*
 * Matches stock.elf::himax_chip_common_suspend (0xffffff8008abb394) and
 * himax_mcu_suspend_ic_action (0xffffff8008ab277c = no-op).
 */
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
			ts->suspended = true;
			hx_irq_disable(ts);
			hx_release_all(ts);
		}
		mutex_unlock(&ts->lock);
	}
	return 0;
}

static int hx_self_test_show(struct seq_file *m, void *v)
{
	struct hx83102j_data *ts = m->private;

	seq_printf(m, "HX83102J ic_id=0x%08x fw_loaded=%d stylus=%u id_v2=%u ratio=%u len=%d\n",
		   ts ? ts->ic_id : 0, ts ? ts->fw_loaded : 0,
		   ts ? ts->stylus_func : 0, ts ? ts->stylus_id_v2 : 0,
		   ts ? ts->stylus_ratio : 1, ts ? ts->event_len : 0);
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
	u32 ratio = ts->stylus_ratio ? ts->stylus_ratio : 1;
	u32 s_xmax = (ts->x_max + 1) * ratio - 1;
	u32 s_ymax = (ts->y_max + 1) * ratio - 1;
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
	input_set_capability(sdev, EV_KEY, BTN_TOOL_RUBBER);
	input_set_capability(sdev, EV_KEY, BTN_TOUCH);
	input_set_capability(sdev, EV_KEY, BTN_STYLUS);
	input_set_capability(sdev, EV_KEY, BTN_STYLUS2);

	input_set_abs_params(sdev, ABS_X, ts->x_min, s_xmax, 0, 0);
	input_set_abs_params(sdev, ABS_Y, ts->y_min, s_ymax, 0, 0);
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

static void hx_read_stylus_info(struct hx83102j_data *ts)
{
	u8 tmp[4] = { 0 };

	/* Stock defaults from himax_mcu_touch_information (0xffffff8008ab5d64..08ab5d98) */
	ts->stylus_func = 1;
	ts->stylus_id_v2 = 0;
	ts->stylus_ratio = 1;

	/* Live AHB SRAM read matching himax_mcu_tp_info_check (0xffffff8008ab5acc / 5c18) */
	if (hx_register_read(ts->client, HX_ADDR_STYLUS_FUNC, tmp, 4) == 0 &&
	    tmp[3] != 0xff)
		ts->stylus_func = tmp[3] ? 1 : 0;

	if (ts->stylus_func &&
	    hx_register_read(ts->client, HX_ADDR_STYLUS_INFO, tmp, 4) == 0) {
		if (tmp[2] != 0xff)
			ts->stylus_id_v2 = tmp[2] ? 1 : 0;
		if (tmp[3] != 0xff && tmp[3] > 0 && tmp[3] <= 10)
			ts->stylus_ratio = tmp[3];
	}

	ts->event_len = HX_COORD_DATA_LEN +
			(ts->stylus_func ? HX_STYLUS_TAIL_LEN : 0);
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
	hx_read_stylus_info(ts);
	hx_pin_reset(ts);

	dev_info(ts->dev,
		 "HX83102J probed ic_id=0x%08x stylus=%u id_v2=%u ratio=%u event_len=%d\n",
		 ts->ic_id, ts->stylus_func, ts->stylus_id_v2,
		 ts->stylus_ratio, ts->event_len);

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
