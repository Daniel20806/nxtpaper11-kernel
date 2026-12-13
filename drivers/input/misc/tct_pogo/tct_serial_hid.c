// SPDX-License-Identifier: GPL-2.0
/*
 * TCL NXTPAPER 11 (eternals_11 / MT8788) Serial HID Virtual Input Family
 * Calibrated strictly against work/stock.elf:
 *   - tct_serial_hid_write      @ 0xffffff8008a90c38 (/proc/tct_serial_hid)
 *   - pen_serial_hid_write      @ 0xffffff8008adc96c (/proc/tct_pen_serial_hid)
 *   - keypadv3_serial_hid_write @ 0xffffff8008add1e8 (/proc/tct_keypadv3_serial_hid)
 *   - keypadv3_report_keyboard  @ 0xffffff8008add69c (keycode table @ 0xffffff8009560c38)
 */

#include <linux/device.h>
#include <linux/input.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/uaccess.h>

/* Standard USB HID Boot Keyboard usage-to-Linux keycode table (256 entries) */
static const unsigned char usb_kbd_keycode[256] = {
	  0,   0,   0,   0,  30,  48,  46,  32,  18,  33,  34,  35,  23,  36,  37,  38,
	 50,  49,  24,  25,  16,  19,  31,  20,  22,  47,  17,  45,  21,  44,   2,   3,
	  4,   5,   6,   7,   8,   9,  10,  11,  28,   1,  14,  15,  57,  12,  13,  26,
	 27,  43,  43,  39,  40,  41,  51,  52,  53,  58,  59,  60,  61,  62,  63,  64,
	 65,  66,  67,  68,  87,  88,  99,  70, 119, 110, 102, 104, 111, 107, 109, 106,
	105, 108, 103,  69,  98,  55,  74,  78,  96,  79,  80,  81,  75,  76,  77,  71,
	 72,  73,  82,  83,  86, 127, 116, 117, 183, 184, 185, 186, 187, 188, 189, 190,
	191, 192, 193, 194, 134, 138, 130, 132, 128, 129, 131, 137, 133, 135, 136, 113,
	115, 114,   0,   0,   0, 121,   0,  89,  93, 124,  92,  94,  95,   0,   0,   0,
	122, 123,  90,  91,  85,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
	  0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
	  0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
	  0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
	  0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
	 29,  42,  56, 125,  97,  54, 100, 126, 164, 166, 165, 163, 161, 115, 114, 113,
	150, 158, 159, 128, 136, 177, 178, 176, 142, 152, 173, 140,   0,   0,   0,   0
};

/*
 * Exact Keypad v3 keycode table extracted verbatim from stock.elf @ 0xffffff8009560c38
 * (used by keypadv3_register_device_keyboard & keypadv3_report_keyboard).
 */
static const unsigned int keypadv3_keycode[256] = {
	  0,   0,   0,   0,  30,  48,  46,  32,  18,  33,  34,  35,  23,  36,  37,  38,
	 50,  49,  24,  25,  16,  19,  31,  20,  22,  47,  17,  45,  21,  44,   2,   3,
	  4,   5,   6,   7,   8,   9,  10,  11,  28,   1,  14,  15,  57,  12,  13,  26,
	 27,  43,  43,  39,  40,  41,  51,  52,  53,  58,  59,  60,  61,  62,  63,  64,
	 65,  66,  67,  68,  87,  88,  99,  70, 119, 110, 102, 104, 111, 107, 109, 106,
	105, 108, 103,  69,  98,  55,  74,  78,  96,  79,  80,  81,  75,  76,  77,  71,
	 72,  73,  82,  83,  86, 127, 116, 117, 183, 184, 185, 186, 187, 188, 189, 190,
	191, 192, 193, 194, 134, 138, 130, 132, 128, 129, 131, 137, 133, 135, 136, 113,
	115, 114,   0,   0,   0, 121,   0,  89,  93, 124,  92,  94,  95,   0,   0,   0,
	122, 123,  90,  91,  85, 172, 141, 224, 225,   0,   0,   0,   0,   0,   0,   0,
	  0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
	  0,   0,   0, 164, 113,   0, 115, 114,   0,   0, 116,   0,   0,   0, 224, 225,
	  0,   0,   0,   0,   0,   0,   0,   0, 592, 204, 593,   0,   0,   0,   0,   0,
	  0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
	 29,  42,  56, 125,  97,  54, 100, 126, 164, 166, 165, 163, 161, 115, 114, 113,
	150, 158, 159, 128, 136, 177, 178, 176, 142, 152, 173, 140, 217, 215,   0,   0
};

/* ============================================================================
 * 1. Serial Keyboard ("tct,serial-keyboard", /proc/tct_serial_hid)
 * ============================================================================ */
struct tct_kbd_ctx {
	struct platform_device *pdev;
	struct input_dev *input;
	struct mutex lock;
	int connected;
	u8 old[8];
};

static struct tct_kbd_ctx g_kbd;

static int kbd_register_device(void)
{
	struct input_dev *idev;
	int i, ret;

	mutex_lock(&g_kbd.lock);
	if (g_kbd.connected && g_kbd.input) {
		mutex_unlock(&g_kbd.lock);
		return 0;
	}

	idev = input_allocate_device();
	if (!idev) {
		mutex_unlock(&g_kbd.lock);
		return -ENOMEM;
	}

	idev->name = "Serial HID";
	idev->id.bustype = BUS_HOST;
	idev->id.vendor = 0x3000;
	idev->id.product = 0x0001;
	idev->id.version = 0x0001;
	if (g_kbd.pdev)
		idev->dev.parent = &g_kbd.pdev->dev;

	__set_bit(EV_KEY, idev->evbit);
	__set_bit(EV_REP, idev->evbit);
	for (i = 0; i < 255; i++) {
		if (usb_kbd_keycode[i])
			__set_bit(usb_kbd_keycode[i], idev->keybit);
	}
	__clear_bit(KEY_RESERVED, idev->keybit);

	ret = input_register_device(idev);
	if (ret) {
		input_free_device(idev);
		mutex_unlock(&g_kbd.lock);
		return ret;
	}

	g_kbd.input = idev;
	g_kbd.connected = 1;
	memset(g_kbd.old, 0, sizeof(g_kbd.old));
	mutex_unlock(&g_kbd.lock);
	return 0;
}

static void kbd_unregister_device(void)
{
	mutex_lock(&g_kbd.lock);
	if (g_kbd.input) {
		input_unregister_device(g_kbd.input);
		g_kbd.input = NULL;
	}
	g_kbd.connected = 0;
	memset(g_kbd.old, 0, sizeof(g_kbd.old));
	mutex_unlock(&g_kbd.lock);
}

void kbd_connect(int enable)
{
	if (enable) {
		if (g_kbd.pdev && kbd_register_device() == 0)
			pr_info("tct_serial_hid: register kbd\n");
	} else {
		kbd_unregister_device();
		pr_info("tct_serial_hid: unregister kbd\n");
	}
}
EXPORT_SYMBOL_GPL(kbd_connect);

/* Matches stock.elf::tct_serial_hid_write (0xffffff8008a90d38..08a90e94) */
static void report_usb_boot_kbd(struct input_dev *idev, u8 *old, const u8 *cur)
{
	int i;

	if (!idev)
		return;

	for (i = 0; i < 8; i++)
		input_report_key(idev, usb_kbd_keycode[i + 224], (cur[0] >> i) & 1);

	for (i = 2; i < 8; i++) {
		if (old[i] > 3 && memscan((void *)(cur + 2), old[i], 6) == cur + 8) {
			if (usb_kbd_keycode[old[i]])
				input_report_key(idev, usb_kbd_keycode[old[i]], 0);
		}
		if (cur[i] > 3 && memscan(old + 2, cur[i], 6) == old + 8) {
			if (usb_kbd_keycode[cur[i]])
				input_report_key(idev, usb_kbd_keycode[cur[i]], 1);
		}
	}

	input_sync(idev);
	memcpy(old, cur, 8);
}

static int tct_serial_hid_show(struct seq_file *m, void *v)
{
	seq_printf(m, "kbd_connected=%d\n", g_kbd.connected);
	return 0;
}

static int tct_serial_hid_open(struct inode *inode, struct file *file)
{
	return single_open(file, tct_serial_hid_show, NULL);
}

static ssize_t tct_serial_hid_write(struct file *file, const char __user *ubuf,
				    size_t count, loff_t *ppos)
{
	u8 buf[64];

	if (count == 0 || count > 63)
		return -EINVAL;
	if (copy_from_user(buf, ubuf, count))
		return -EFAULT;

	if (count >= 8) {
		mutex_lock(&g_kbd.lock);
		if (g_kbd.connected && g_kbd.input)
			report_usb_boot_kbd(g_kbd.input, g_kbd.old, buf);
		mutex_unlock(&g_kbd.lock);
	}

	return count;
}

static const struct file_operations tct_serial_hid_fops = {
	.owner = THIS_MODULE,
	.open = tct_serial_hid_open,
	.read = seq_read,
	.write = tct_serial_hid_write,
	.llseek = seq_lseek,
	.release = single_release,
};

/* ============================================================================
 * 2. Keypad v3 Keyboard + Touchpad (/proc/tct_keypadv3_serial_hid)
 * ============================================================================ */
struct tct_keypadv3_ctx {
	struct platform_device *pdev;
	struct input_dev *kbd_input;
	struct input_dev *tpd_input;
	struct mutex kbd_lock;
	struct mutex tpd_lock;
	int connected;
	u8 old[8];
	u8 ring[128];
	int head;
	int tail;
};

static struct tct_keypadv3_ctx g_kv3;

int keypadv3_register_device_touchpad(void)
{
	struct input_dev *idev;
	int ret;

	mutex_lock(&g_kv3.tpd_lock);
	if (g_kv3.tpd_input) {
		mutex_unlock(&g_kv3.tpd_lock);
		return 0;
	}

	idev = input_allocate_device();
	if (!idev) {
		mutex_unlock(&g_kv3.tpd_lock);
		return -ENOMEM;
	}

	idev->name = "Serial-keypadv3-touchpad";
	idev->id.bustype = BUS_HOST;
	idev->id.vendor = 0x4000;
	idev->id.product = 0x00f1;
	idev->id.version = 0x0001;
	if (g_kv3.pdev)
		idev->dev.parent = &g_kv3.pdev->dev;

	__set_bit(EV_KEY, idev->evbit);
	__set_bit(EV_REL, idev->evbit);
	__set_bit(BTN_LEFT, idev->keybit);
	__set_bit(BTN_RIGHT, idev->keybit);
	__set_bit(BTN_MIDDLE, idev->keybit);
	__set_bit(REL_X, idev->relbit);
	__set_bit(REL_Y, idev->relbit);

	ret = input_register_device(idev);
	if (ret) {
		input_free_device(idev);
		mutex_unlock(&g_kv3.tpd_lock);
		return ret;
	}

	g_kv3.tpd_input = idev;
	mutex_unlock(&g_kv3.tpd_lock);
	return 0;
}
EXPORT_SYMBOL_GPL(keypadv3_register_device_touchpad);

int keypadv3_register_device_keyboard(void)
{
	struct input_dev *idev;
	int i, ret;

	mutex_lock(&g_kv3.kbd_lock);
	if (g_kv3.connected && g_kv3.kbd_input) {
		mutex_unlock(&g_kv3.kbd_lock);
		return 0;
	}

	idev = input_allocate_device();
	if (!idev) {
		mutex_unlock(&g_kv3.kbd_lock);
		return -ENOMEM;
	}

	idev->name = "Serial-keypadv3-keyboard";
	idev->id.bustype = BUS_HOST;
	idev->id.vendor = 0x3000;
	idev->id.product = 0x0001;
	idev->id.version = 0x0001;
	if (g_kv3.pdev)
		idev->dev.parent = &g_kv3.pdev->dev;

	__set_bit(EV_KEY, idev->evbit);
	__set_bit(EV_REP, idev->evbit);
	for (i = 0; i < 255; i++) {
		if (keypadv3_keycode[i] && keypadv3_keycode[i] < KEY_MAX)
			__set_bit(keypadv3_keycode[i], idev->keybit);
	}
	__clear_bit(KEY_RESERVED, idev->keybit);

	ret = input_register_device(idev);
	if (ret) {
		input_free_device(idev);
		mutex_unlock(&g_kv3.kbd_lock);
		return ret;
	}

	g_kv3.kbd_input = idev;
	g_kv3.connected = 1;
	g_kv3.head = 0;
	g_kv3.tail = 0;
	memset(g_kv3.old, 0, sizeof(g_kv3.old));
	mutex_unlock(&g_kv3.kbd_lock);
	return 0;
}
EXPORT_SYMBOL_GPL(keypadv3_register_device_keyboard);

void keypadv3_unregister_device(void)
{
	mutex_lock(&g_kv3.tpd_lock);
	if (g_kv3.tpd_input) {
		input_unregister_device(g_kv3.tpd_input);
		g_kv3.tpd_input = NULL;
	}
	mutex_unlock(&g_kv3.tpd_lock);

	mutex_lock(&g_kv3.kbd_lock);
	if (g_kv3.kbd_input) {
		input_unregister_device(g_kv3.kbd_input);
		g_kv3.kbd_input = NULL;
	}
	g_kv3.connected = 0;
	g_kv3.head = 0;
	g_kv3.tail = 0;
	memset(g_kv3.old, 0, sizeof(g_kv3.old));
	mutex_unlock(&g_kv3.kbd_lock);
}
EXPORT_SYMBOL_GPL(keypadv3_unregister_device);

void keypadv3_connect(int enable)
{
	if (enable) {
		keypadv3_register_device_keyboard();
		keypadv3_register_device_touchpad();
	} else {
		keypadv3_unregister_device();
	}
}
EXPORT_SYMBOL_GPL(keypadv3_connect);

/* Matches stock.elf::keypadv3_report_keyboard (0xffffff8008add69c) */
static void keypadv3_report_keyboard(const u8 *cur)
{
	int i;

	if (!g_kv3.connected || !g_kv3.kbd_input)
		return;

	for (i = 0; i < 8; i++)
		input_report_key(g_kv3.kbd_input, keypadv3_keycode[i + 224],
				 (cur[0] >> i) & 1);

	for (i = 2; i < 8; i++) {
		if (g_kv3.old[i] > 3 &&
		    memscan((void *)(cur + 2), g_kv3.old[i], 6) == cur + 8) {
			if (keypadv3_keycode[g_kv3.old[i]])
				input_report_key(g_kv3.kbd_input,
						 keypadv3_keycode[g_kv3.old[i]],
						 0);
		}
		if (cur[i] > 3 &&
		    memscan(g_kv3.old + 2, cur[i], 6) == g_kv3.old + 8) {
			if (keypadv3_keycode[cur[i]])
				input_report_key(g_kv3.kbd_input,
						 keypadv3_keycode[cur[i]], 1);
		}
	}

	input_sync(g_kv3.kbd_input);
	memcpy(g_kv3.old, cur, 8);
}

static int keypadv3_serial_hid_show(struct seq_file *m, void *v)
{
	seq_printf(m, "keypadv3_connected=%d\n", g_kv3.connected);
	return 0;
}

static int keypadv3_serial_hid_open(struct inode *inode, struct file *file)
{
	return single_open(file, keypadv3_serial_hid_show, NULL);
}

/*
 * Exact Keypad v3 framed parser calibrated from stock.elf::keypadv3_serial_hid_write
 * (0xffffff8008add1e8..08add660):
 *   - 128-byte ring buffer, max write 127 bytes, parse when avail >= 11, clear if >= 33
 *   - Header: 0xFE 0xEF 0x00 0x00; Trailer: 0x0D 0x0A 0xEE 0xEE
 *   - Type byte frame[5]:
 *       0xA5: touchpad (frame[6]=buttons, frame[7]=7-bit signed dx, frame[8]=7-bit signed dy)
 *       0x28: 8-byte keyboard at frame[6..13] (0x08/0x00 -> 0x00/149 remap)
 *       0x42: 2-byte multimedia key at frame[6..7] -> rep[2..3]
 */
static void keypadv3_process_ring(void)
{
	u8 frame[32];
	int avail, i;

	avail = (g_kv3.head - g_kv3.tail + 128) & 127;
	if (avail < 11)
		return;
	if (avail >= 33) {
		g_kv3.tail = g_kv3.head;
		return;
	}

	memset(frame, 0, sizeof(frame));
	for (i = 0; i < avail; i++)
		frame[i] = g_kv3.ring[(g_kv3.tail + i) & 127];

	/* Header mismatch -> resync tail to next 0xFE (stock.elf @ 0xffffff8008add5a4) */
	if (frame[0] != 0xfe || frame[1] != 0xef || (frame[2] | frame[3]) != 0) {
		while (g_kv3.tail != g_kv3.head) {
			g_kv3.tail = (g_kv3.tail + 1) & 127;
			if (g_kv3.ring[g_kv3.tail] == 0xfe)
				break;
		}
		return;
	}

	/* Wait for complete trailer 0x0D 0x0A 0xEE 0xEE (stock.elf @ 0xffffff8008add434) */
	if (frame[avail - 1] != 0xee || frame[avail - 2] != 0xee ||
	    frame[avail - 3] != 0x0a || frame[avail - 4] != 0x0d)
		return;

	/* Consume complete frame */
	g_kv3.tail = g_kv3.head;

	if (frame[5] == 0xa5 && avail >= 11) {
		/* Touchpad: 7-bit signed dx/dy (stock.elf @ 0xffffff8008add4f4..08add59c) */
		u8 btns = frame[6];
		int vx = frame[7] & 0x7f;
		int vy = frame[8] & 0x7f;
		int rel_x = (vx < 64) ? vx : (vx - 128);
		int rel_y = (vy < 64) ? vy : (vy - 128);

		mutex_lock(&g_kv3.tpd_lock);
		if (g_kv3.tpd_input) {
			input_report_rel(g_kv3.tpd_input, REL_X, rel_x);
			input_report_rel(g_kv3.tpd_input, REL_Y, rel_y);
			input_report_key(g_kv3.tpd_input, BTN_LEFT, btns & 0x01);
			input_report_key(g_kv3.tpd_input, BTN_RIGHT, (btns >> 1) & 0x01);
			input_report_key(g_kv3.tpd_input, BTN_MIDDLE, (btns >> 2) & 0x01);
			input_sync(g_kv3.tpd_input);
		}
		mutex_unlock(&g_kv3.tpd_lock);
	} else if (frame[5] == 0x28 && avail >= 14) {
		/* Keyboard 8-byte boot report (stock.elf @ 0xffffff8008add5fc..08add638) */
		u8 rep[8];

		memcpy(rep, &frame[6], 8);
		if (rep[0] == 0x08 && rep[2] == 0x00) {
			rep[0] = 0x00;
			rep[2] = 149; /* KEY_HOMEPAGE in keypadv3_keycode */
		}
		keypadv3_report_keyboard(rep);
	} else if (frame[5] == 0x42 && avail >= 11) {
		/* 2-byte multimedia key frame (stock.elf @ 0xffffff8008add63c..08add65c) */
		u8 rep[8] = { 0 };

		rep[2] = frame[6];
		rep[3] = frame[7];
		keypadv3_report_keyboard(rep);
	}
}

static ssize_t keypadv3_serial_hid_write(struct file *file, const char __user *ubuf,
					 size_t count, loff_t *ppos)
{
	u8 buf[128];
	size_t i;

	if (count == 0 || count > 127)
		return -EINVAL;
	if (copy_from_user(buf, ubuf, count))
		return -EFAULT;

	mutex_lock(&g_kv3.kbd_lock);
	for (i = 0; i < count; i++) {
		g_kv3.ring[g_kv3.head] = buf[i];
		g_kv3.head = (g_kv3.head + 1) & 127;
		if (g_kv3.head == g_kv3.tail)
			g_kv3.tail = (g_kv3.tail + 1) & 127;
		keypadv3_process_ring();
	}
	mutex_unlock(&g_kv3.kbd_lock);

	return count;
}

static const struct file_operations keypadv3_serial_hid_fops = {
	.owner = THIS_MODULE,
	.open = keypadv3_serial_hid_open,
	.read = seq_read,
	.write = keypadv3_serial_hid_write,
	.llseek = seq_lseek,
	.release = single_release,
};

/* Sysfs attributes for "tct,serial-keyboard" */
static ssize_t kbd_connect_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "kbd connect %d\n", g_kbd.connected);
}

static ssize_t kbd_connect_store(struct device *dev,
				 struct device_attribute *attr,
				 const char *buf, size_t count)
{
	unsigned long long val = 0;

	if (kstrtoull(buf, 10, &val) == 0)
		kbd_connect(val ? 1 : 0);
	return count;
}

static ssize_t keypadv3_connect_show(struct device *dev,
				     struct device_attribute *attr, char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "keypadv3 connect %d\n", g_kv3.connected);
}

static ssize_t keypadv3_connect_store(struct device *dev,
				      struct device_attribute *attr,
				      const char *buf, size_t count)
{
	unsigned long long val = 0;

	if (kstrtoull(buf, 10, &val) == 0)
		keypadv3_connect(val ? 1 : 0);
	return count;
}

static DEVICE_ATTR_RW(kbd_connect);
static DEVICE_ATTR_RW(keypadv3_connect);

static struct attribute *serial_kbd_attrs[] = {
	&dev_attr_kbd_connect.attr,
	&dev_attr_keypadv3_connect.attr,
	NULL,
};

static const struct attribute_group serial_kbd_attr_group = {
	.attrs = serial_kbd_attrs,
};

static int kbd_probe(struct platform_device *pdev)
{
	int ret;

	g_kbd.pdev = pdev;
	g_kv3.pdev = pdev;

	ret = sysfs_create_group(&pdev->dev.kobj, &serial_kbd_attr_group);
	if (ret)
		dev_warn(&pdev->dev, "tct_serial_keyboard: sysfs_create_group failed (%d)\n", ret);

	return 0;
}

static int kbd_remove(struct platform_device *pdev)
{
	sysfs_remove_group(&pdev->dev.kobj, &serial_kbd_attr_group);
	kbd_unregister_device();
	keypadv3_unregister_device();
	g_kbd.pdev = NULL;
	g_kv3.pdev = NULL;
	return 0;
}

static const struct of_device_id serial_kbd_of_match[] = {
	{ .compatible = "tct,serial-keyboard" },
	{ }
};
MODULE_DEVICE_TABLE(of, serial_kbd_of_match);

static struct platform_driver serial_kbd_driver = {
	.probe = kbd_probe,
	.remove = kbd_remove,
	.driver = {
		.name = "tct_serial_keyboard",
		.of_match_table = serial_kbd_of_match,
	},
};

/* ============================================================================
 * 3. Serial Handwrite Board ("tct,serial-handwrbd", /proc/tct_pen_serial_hid)
 * ============================================================================ */
struct tct_pen_ctx {
	struct platform_device *pdev;
	struct input_dev *input;
	struct mutex lock;
	int connected;
	u8 ring[64];
	int head;
	int tail;
};

static struct tct_pen_ctx g_pen;

static int pen_register_device(void)
{
	struct input_dev *idev;
	int ret;

	mutex_lock(&g_pen.lock);
	if (g_pen.connected && g_pen.input) {
		mutex_unlock(&g_pen.lock);
		return 0;
	}

	idev = input_allocate_device();
	if (!idev) {
		mutex_unlock(&g_pen.lock);
		return -ENOMEM;
	}

	idev->name = "Serial-handwrite-board";
	idev->id.bustype = BUS_HOST;
	idev->id.vendor = 0x3000;
	idev->id.product = 0x0002;
	idev->id.version = 0x0001;
	if (g_pen.pdev)
		idev->dev.parent = &g_pen.pdev->dev;

	__set_bit(EV_KEY, idev->evbit);
	__set_bit(EV_ABS, idev->evbit);
	__set_bit(BTN_TOOL_PEN, idev->keybit);
	__set_bit(BTN_TOUCH, idev->keybit);
	__set_bit(BTN_STYLUS, idev->keybit);
	__set_bit(BTN_STYLUS2, idev->keybit);

	input_set_abs_params(idev, ABS_X, 0, 14300, 0, 0);
	input_set_abs_params(idev, ABS_Y, 0, 14300, 0, 0);
	input_set_abs_params(idev, ABS_PRESSURE, 0, 4095, 0, 0);
	input_set_abs_params(idev, ABS_TILT_X, -90, 90, 0, 0);
	input_set_abs_params(idev, ABS_TILT_Y, -90, 90, 0, 0);

	ret = input_register_device(idev);
	if (ret) {
		input_free_device(idev);
		mutex_unlock(&g_pen.lock);
		return ret;
	}

	g_pen.input = idev;
	g_pen.connected = 1;
	g_pen.head = 0;
	g_pen.tail = 0;
	mutex_unlock(&g_pen.lock);
	return 0;
}

static void pen_unregister_device(void)
{
	mutex_lock(&g_pen.lock);
	if (g_pen.input) {
		input_unregister_device(g_pen.input);
		g_pen.input = NULL;
	}
	g_pen.connected = 0;
	mutex_unlock(&g_pen.lock);
}

void pen_connect(int enable)
{
	if (enable) {
		if (g_pen.pdev && pen_register_device() == 0)
			pr_info("tct_pen_serial_hid: pen connect 1\n");
	} else {
		pen_unregister_device();
		pr_info("tct_pen_serial_hid: pen connect 0\n");
	}
}
EXPORT_SYMBOL_GPL(pen_connect);

/* Matches stock.elf::pen_serial_hid_write (0xffffff8008adca80..08adcd08) */
static void pen_process_ring(void)
{
	while (1) {
		int avail = (g_pen.head - g_pen.tail + 64) & 63;
		u8 hdr;

		if (avail < 8)
			break;

		hdr = g_pen.ring[g_pen.tail];
		if (hdr == 0x12) {
			u8 pkt[11];
			int i, raw_x, x, y, p, tx, ty;
			u8 status;

			if (avail < 11)
				break;

			for (i = 0; i < 11; i++)
				pkt[i] = g_pen.ring[(g_pen.tail + i) & 63];
			g_pen.tail = (g_pen.tail + 11) & 63;

			if (!g_pen.connected || !g_pen.input)
				continue;

			status = pkt[1];
			y = pkt[2] | (pkt[3] << 8);
			raw_x = pkt[4] | (pkt[5] << 8);
			x = (14300 - raw_x) & 0xffff;
			p = pkt[6] | (pkt[7] << 8);
			tx = pkt[8];
			ty = pkt[9];

			input_report_key(g_pen.input, BTN_TOOL_PEN, status != 0xc0);
			input_report_abs(g_pen.input, ABS_X, x);
			input_report_abs(g_pen.input, ABS_Y, y);
			input_report_abs(g_pen.input, ABS_PRESSURE, p);
			input_report_abs(g_pen.input, ABS_TILT_X, tx);
			input_report_abs(g_pen.input, ABS_TILT_Y, ty);
			input_report_key(g_pen.input, BTN_TOUCH, status & 0x01);
			input_sync(g_pen.input);
		} else if (hdr == 0x06) {
			/* stock.elf @ 0xffffff8008adcbd4..08adcbf4: fixed 11-byte skip */
			if (avail < 11)
				break;
			g_pen.tail = (g_pen.tail + 11) & 63;
		} else if (hdr == 0x13) {
			/* stock.elf @ 0xffffff8008adcc04..08adcc2c: skip pkt[1] bytes */
			u8 skip = g_pen.ring[(g_pen.tail + 1) & 63];

			if (skip == 0)
				skip = 1;
			if (avail < skip)
				break;
			g_pen.tail = (g_pen.tail + skip) & 63;
		} else {
			g_pen.tail = (g_pen.tail + 1) & 63;
		}
	}
}

static int pen_serial_hid_show(struct seq_file *m, void *v)
{
	seq_printf(m, "pen_connected=%d\n", g_pen.connected);
	return 0;
}

static int pen_serial_hid_open(struct inode *inode, struct file *file)
{
	return single_open(file, pen_serial_hid_show, NULL);
}

static ssize_t pen_serial_hid_write(struct file *file, const char __user *ubuf,
				    size_t count, loff_t *ppos)
{
	u8 buf[64];
	size_t i;

	if (count == 0 || count > 63)
		return -EINVAL;
	if (copy_from_user(buf, ubuf, count))
		return -EFAULT;

	mutex_lock(&g_pen.lock);
	for (i = 0; i < count; i++) {
		g_pen.ring[g_pen.head] = buf[i];
		g_pen.head = (g_pen.head + 1) & 63;
		if (g_pen.head == g_pen.tail)
			g_pen.tail = (g_pen.tail + 1) & 63;
	}
	pen_process_ring();
	mutex_unlock(&g_pen.lock);

	return count;
}

static const struct file_operations pen_serial_hid_fops = {
	.owner = THIS_MODULE,
	.open = pen_serial_hid_open,
	.read = seq_read,
	.write = pen_serial_hid_write,
	.llseek = seq_lseek,
	.release = single_release,
};

static ssize_t pen_connect_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "pen connect %d\n", g_pen.connected);
}

static ssize_t pen_connect_store(struct device *dev,
				 struct device_attribute *attr,
				 const char *buf, size_t count)
{
	unsigned long long val = 0;

	if (kstrtoull(buf, 10, &val) == 0)
		pen_connect(val ? 1 : 0);
	return count;
}

static DEVICE_ATTR_RW(pen_connect);

static struct attribute *serial_pen_attrs[] = {
	&dev_attr_pen_connect.attr,
	NULL,
};

static const struct attribute_group serial_pen_attr_group = {
	.attrs = serial_pen_attrs,
};

static int pen_probe(struct platform_device *pdev)
{
	int ret;

	g_pen.pdev = pdev;
	ret = sysfs_create_group(&pdev->dev.kobj, &serial_pen_attr_group);
	if (ret)
		dev_warn(&pdev->dev, "tct_serial_handwrbd: sysfs_create_group failed (%d)\n", ret);

	return 0;
}

static int pen_remove(struct platform_device *pdev)
{
	sysfs_remove_group(&pdev->dev.kobj, &serial_pen_attr_group);
	pen_unregister_device();
	g_pen.pdev = NULL;
	return 0;
}

static const struct of_device_id serial_pen_of_match[] = {
	{ .compatible = "tct,serial-handwrbd" },
	{ }
};
MODULE_DEVICE_TABLE(of, serial_pen_of_match);

static struct platform_driver serial_pen_driver = {
	.probe = pen_probe,
	.remove = pen_remove,
	.driver = {
		.name = "tct_serial_handwrbd",
		.of_match_table = serial_pen_of_match,
	},
};

/* ============================================================================
 * Module Init / Exit
 * ============================================================================ */
static struct proc_dir_entry *g_proc_kbd;
static struct proc_dir_entry *g_proc_pen;
static struct proc_dir_entry *g_proc_kv3;

static int __init init_tct_serial_hid_ctrl(void)
{
	int ret;

	mutex_init(&g_kbd.lock);
	mutex_init(&g_kv3.kbd_lock);
	mutex_init(&g_kv3.tpd_lock);
	mutex_init(&g_pen.lock);

	g_proc_kbd = proc_create("tct_serial_hid", 0664, NULL, &tct_serial_hid_fops);
	if (!g_proc_kbd)
		pr_warn("tct_serial_hid: failed to create /proc/tct_serial_hid\n");

	g_proc_pen = proc_create("tct_pen_serial_hid", 0664, NULL, &pen_serial_hid_fops);
	if (!g_proc_pen)
		pr_warn("tct_serial_hid: failed to create /proc/tct_pen_serial_hid\n");

	g_proc_kv3 = proc_create("tct_keypadv3_serial_hid", 0664, NULL, &keypadv3_serial_hid_fops);
	if (!g_proc_kv3)
		pr_warn("tct_serial_hid: failed to create /proc/tct_keypadv3_serial_hid\n");

	ret = platform_driver_register(&serial_kbd_driver);
	if (ret)
		goto err_proc;

	ret = platform_driver_register(&serial_pen_driver);
	if (ret)
		goto err_kbd;

	pr_info("tct_serial_hid: initialized keyboard, keypadv3 and handwrite-board interfaces\n");
	return 0;

err_kbd:
	platform_driver_unregister(&serial_kbd_driver);
err_proc:
	if (g_proc_kv3)
		proc_remove(g_proc_kv3);
	if (g_proc_pen)
		proc_remove(g_proc_pen);
	if (g_proc_kbd)
		proc_remove(g_proc_kbd);
	return ret;
}

static void __exit exit_tct_serial_hid_ctrl(void)
{
	platform_driver_unregister(&serial_pen_driver);
	platform_driver_unregister(&serial_kbd_driver);
	if (g_proc_kv3)
		proc_remove(g_proc_kv3);
	if (g_proc_pen)
		proc_remove(g_proc_pen);
	if (g_proc_kbd)
		proc_remove(g_proc_kbd);
}

module_init(init_tct_serial_hid_ctrl);
module_exit(exit_tct_serial_hid_ctrl);

MODULE_DESCRIPTION("TCL NXTPAPER 11 Serial HID Keyboard / Keypadv3 / Handwrite-board Driver");
MODULE_LICENSE("GPL v2");
