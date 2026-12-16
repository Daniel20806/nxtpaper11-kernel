// SPDX-License-Identifier: GPL-2.0
/*
 * Awinic AW9610X (AW96103/AW96105) SAR proximity sensor driver.
 * Reconstructed for TCL NXTPAPER 11 (eternals_11 / I2C4 @ 0x12).
 */

#include <asm/unaligned.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/firmware.h>
#include <linux/gpio.h>
#include <linux/i2c.h>
#include <linux/input.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_gpio.h>
#include <linux/slab.h>
#include <linux/types.h>

#define AW9610X_I2C_NAME		"aw9610x_sar"
#define AW9610X_MAX_SAR_NUM		2
#define AW9610X_BIN_HEADER_LEN		64
#define AW9610X_BIN_REG_ENTRY_LEN	6

#define AW9610X_REG_SCANCTRL0		0x0000
#define AW9610X_REG_STAT0		0x0090
#define AW9610X_REG_CMD			0xf008
#define AW9610X_CMD_SLEEP		0x00000002U
#define AW9610X_REG_IRQSRC		0xf080
#define AW9610X_REG_IRQEN		0xf084
#define AW9610X_REG_RSTNALL		0xff18
#define AW9610X_REG_CHIPID		0xff00

#define AW9610X_CHIPID_MASK		0xffff0000U
#define AW96103_CHIPID			0x96100000U
#define AW9610X_SW_RESET_VAL		0x00000000U

struct aw9610x_bin_hdr {
	__le32 check_sum;
	__le32 header_ver;
	__le32 bin_data_type;
	__le32 bin_data_ver;
	__le32 bin_data_size;
	__le32 ui_ver;
	char chip_type[8];
	__le32 reg_byte_len;
	__le32 data_byte_len;
	__le32 device_addr;
	__le32 reserved[4];
	__le32 reg_num;
} __packed;

struct aw9610x {
	struct i2c_client *i2c;
	struct device *dev;
	struct input_dev *input;
	struct mutex lock;
	int irq_gpio;
	int irq;
	u32 sar_num;
	u32 channel_func;
	bool using_firmware;
	bool channel_revert;
	bool cfg_loaded;
	u32 chipid;
	u32 last_stat0;
	char fw_name[32];
};

static struct aw9610x *g_aw9610x[AW9610X_MAX_SAR_NUM];

static int aw9610x_i2c_read(struct aw9610x *aw, u16 reg_addr, u32 *reg_data)
{
	u8 addr_buf[2];
	u8 data_buf[4] = { 0 };
	struct i2c_msg msgs[2];
	int ret = -EIO;
	int retry;

	addr_buf[0] = (reg_addr >> 8) & 0xff;
	addr_buf[1] = reg_addr & 0xff;

	msgs[0].addr = aw->i2c->addr;
	msgs[0].flags = 0;
	msgs[0].len = 2;
	msgs[0].buf = addr_buf;

	msgs[1].addr = aw->i2c->addr;
	msgs[1].flags = I2C_M_RD;
	msgs[1].len = 4;
	msgs[1].buf = data_buf;

	for (retry = 0; retry < 5; retry++) {
		ret = i2c_transfer(aw->i2c->adapter, msgs, 2);
		if (ret == 2) {
			*reg_data = ((u32)data_buf[0] << 24) |
				    ((u32)data_buf[1] << 16) |
				    ((u32)data_buf[2] << 8) |
				    (u32)data_buf[3];
			return 0;
		}
		usleep_range(1000, 1500);
	}
	dev_err(aw->dev, "i2c read 0x%04x failed: %d\n", reg_addr, ret);
	return ret < 0 ? ret : -EIO;
}

static int aw9610x_i2c_write(struct aw9610x *aw, u16 reg_addr, u32 reg_data)
{
	u8 buf[6];
	struct i2c_msg msg;
	int ret = -EIO;
	int retry;

	buf[0] = (reg_addr >> 8) & 0xff;
	buf[1] = reg_addr & 0xff;
	buf[2] = (reg_data >> 24) & 0xff;
	buf[3] = (reg_data >> 16) & 0xff;
	buf[4] = (reg_data >> 8) & 0xff;
	buf[5] = reg_data & 0xff;

	msg.addr = aw->i2c->addr;
	msg.flags = 0;
	msg.len = sizeof(buf);
	msg.buf = buf;

	for (retry = 0; retry < 5; retry++) {
		ret = i2c_transfer(aw->i2c->adapter, &msg, 1);
		if (ret == 1)
			return 0;
		usleep_range(1000, 1500);
	}
	dev_err(aw->dev, "i2c write 0x%04x=0x%08x failed: %d\n",
		reg_addr, reg_data, ret);
	return ret < 0 ? ret : -EIO;
}

/*
 * Reconstructed from stock.elf::send_aw9610_uevent (0xffffff800875ab80).
 * Sends kobject_uevent_env on the SAR device with envp {"0"/"1"/"2", NULL}.
 */
void send_aw9610_uevent(int status, u8 ch, u32 sar_num)
{
	struct aw9610x *aw;
	enum kobject_action action;
	char *envp[2] = { NULL, NULL };

	if (sar_num >= AW9610X_MAX_SAR_NUM)
		return;
	aw = g_aw9610x[sar_num];
	if (!aw || !aw->dev)
		return;

	if (aw->channel_revert)
		ch = (ch == 0) ? 1 : 0;

	if (ch == 0) {
		envp[0] = "0";
		action = status ? KOBJ_REMOVE : KOBJ_ADD;
	} else if (ch == 1) {
		envp[0] = "1";
		action = status ? KOBJ_OFFLINE : KOBJ_ONLINE;
	} else {
		envp[0] = "2";
		action = status ? KOBJ_MOVE : KOBJ_CHANGE;
	}

	kobject_uevent_env(&aw->dev->kobj, action, envp);
}
EXPORT_SYMBOL_GPL(send_aw9610_uevent);

static int aw9610x_parse_and_load_bin(struct aw9610x *aw, const u8 *buf,
				      size_t size)
{
	const struct aw9610x_bin_hdr *hdr;
	u32 reg_num, i;
	int ret;

	if (!buf || size < AW9610X_BIN_HEADER_LEN)
		return -EINVAL;

	hdr = (const struct aw9610x_bin_hdr *)buf;
	reg_num = le32_to_cpu(hdr->reg_num);
	if (reg_num == 0 ||
	    AW9610X_BIN_HEADER_LEN + reg_num * AW9610X_BIN_REG_ENTRY_LEN > size) {
		dev_err(aw->dev, "invalid %s (reg_num=%u size=%zu)\n",
			aw->fw_name, reg_num, size);
		return -EINVAL;
	}

	for (i = 0; i < reg_num; i++) {
		const u8 *p = buf + AW9610X_BIN_HEADER_LEN +
			      i * AW9610X_BIN_REG_ENTRY_LEN;
		u16 reg = get_unaligned_le16(p);
		u32 val = get_unaligned_le32(p + 2);

		ret = aw9610x_i2c_write(aw, reg, val);
		if (ret < 0)
			return ret;
	}

	aw->cfg_loaded = true;
	dev_info(aw->dev, "loaded %u registers from %s\n", reg_num, aw->fw_name);
	return 0;
}

static void aw9610x_cfg_fw_cb(const struct firmware *fw, void *context)
{
	struct aw9610x *aw = context;

	if (!aw)
		goto out;
	if (!fw || !fw->data) {
		dev_warn(aw->dev, "%s not available yet\n", aw->fw_name);
		goto out;
	}

	mutex_lock(&aw->lock);
	aw9610x_parse_and_load_bin(aw, fw->data, fw->size);
	mutex_unlock(&aw->lock);
out:
	if (fw)
		release_firmware(fw);
}

static irqreturn_t aw9610x_irq(int irq, void *dev_id)
{
	struct aw9610x *aw = dev_id;
	u32 irq_stat = 0, prox_stat = 0;
	u8 ch;

	if (!aw)
		return IRQ_NONE;

	mutex_lock(&aw->lock);
	if (aw9610x_i2c_read(aw, AW9610X_REG_IRQSRC, &irq_stat) < 0) {
		mutex_unlock(&aw->lock);
		return IRQ_HANDLED;
	}
	if (aw9610x_i2c_read(aw, AW9610X_REG_STAT0, &prox_stat) < 0) {
		mutex_unlock(&aw->lock);
		return IRQ_HANDLED;
	}
	aw->last_stat0 = prox_stat;
	mutex_unlock(&aw->lock);

	/* Report proximity state per enabled channel (STAT0 bits [29:24]) */
	for (ch = 0; ch < 3; ch++) {
		if (!(aw->channel_func & BIT(ch)))
			continue;
		send_aw9610_uevent(!!(prox_stat & BIT(24 + ch)), ch,
				   aw->sar_num);
	}
	if (aw->input) {
		input_report_abs(aw->input, ABS_DISTANCE,
				 (prox_stat >> 24) & 0x3f);
		input_sync(aw->input);
	}
	return IRQ_HANDLED;
}

static ssize_t aot_cali_show(struct device *dev, struct device_attribute *attr,
			     char *buf)
{
	struct aw9610x *aw = dev_get_drvdata(dev);
	u32 val = 0;

	if (!aw)
		return -ENODEV;

	mutex_lock(&aw->lock);
	aw9610x_i2c_read(aw, AW9610X_REG_IRQSRC, &val);
	mutex_unlock(&aw->lock);

	return scnprintf(buf, PAGE_SIZE, "%d\n", (val >> 3) & 0x1);
}

static ssize_t aot_cali_store(struct device *dev, struct device_attribute *attr,
			      const char *buf, size_t count)
{
	struct aw9610x *aw = dev_get_drvdata(dev);
	unsigned int enable = 0;
	u32 reg0 = 0;
	int ret;

	if (!aw)
		return -ENODEV;

	ret = kstrtouint(buf, 10, &enable);
	if (ret)
		return ret;

	if (!enable)
		return count;

	mutex_lock(&aw->lock);
	ret = aw9610x_i2c_read(aw, AW9610X_REG_SCANCTRL0, &reg0);
	if (ret == 0) {
		/* Exact stock.elf logic: copy bits [5:0] into AOT bits [13:8] */
		reg0 = (reg0 & ~(0x3fU << 8)) | ((reg0 & 0x3fU) << 8);
		ret = aw9610x_i2c_write(aw, AW9610X_REG_SCANCTRL0, reg0);
	}
	mutex_unlock(&aw->lock);

	return ret < 0 ? ret : count;
}

static DEVICE_ATTR_RW(aot_cali);

static struct attribute *aw9610x_attrs[] = {
	&dev_attr_aot_cali.attr,
	NULL,
};

static const struct attribute_group aw9610x_attr_group = {
	.attrs = aw9610x_attrs,
};

static int aw9610x_i2c_probe(struct i2c_client *client,
			     const struct i2c_device_id *id)
{
	struct device_node *np = client->dev.of_node;
	struct aw9610x *aw;
	u32 chipid = 0;
	int ret;

	if (!i2c_check_functionality(client->adapter, I2C_FUNC_I2C)) {
		dev_err(&client->dev, "I2C adapter lacks I2C_FUNC_I2C\n");
		return -ENODEV;
	}

	aw = devm_kzalloc(&client->dev, sizeof(*aw), GFP_KERNEL);
	if (!aw)
		return -ENOMEM;

	aw->i2c = client;
	aw->dev = &client->dev;
	aw->irq_gpio = -EINVAL;
	aw->irq = -EINVAL;
	mutex_init(&aw->lock);

	if (np) {
		of_property_read_u32(np, "sar-num", &aw->sar_num);
		if (of_property_read_u32(np, "channel-func", &aw->channel_func))
			aw->channel_func = 0x03;
		aw->using_firmware = of_property_read_bool(np,
							   "aw9610x,using-firmware");
		aw->channel_revert = of_property_read_bool(np,
							   "channel-revert");
		aw->irq_gpio = of_get_named_gpio(np, "irq-gpio", 0);
	}

	if (aw->sar_num >= AW9610X_MAX_SAR_NUM)
		aw->sar_num = 0;
	scnprintf(aw->fw_name, sizeof(aw->fw_name), "aw9610x_%u.bin",
		  aw->sar_num);

	ret = aw9610x_i2c_read(aw, AW9610X_REG_CHIPID, &chipid);
	if (ret < 0) {
		dev_err(&client->dev, "read chipid failed (%d), aborting probe\n",
			ret);
		return ret;
	}
	if ((chipid & AW9610X_CHIPID_MASK) != AW96103_CHIPID) {
		dev_err(&client->dev, "unsupported chipid 0x%08x\n", chipid);
		return -ENODEV;
	}
	aw->chipid = chipid;
	dev_info(&client->dev, "detected AW9610X chipid=0x%08x sar_num=%u\n",
		 chipid, aw->sar_num);

	aw9610x_i2c_write(aw, AW9610X_REG_RSTNALL, AW9610X_SW_RESET_VAL);
	usleep_range(20000, 25000);

	aw->input = devm_input_allocate_device(&client->dev);
	if (!aw->input)
		return -ENOMEM;
	aw->input->name = AW9610X_I2C_NAME;
	aw->input->id.bustype = BUS_I2C;
	__set_bit(EV_ABS, aw->input->evbit);
	input_set_abs_params(aw->input, ABS_DISTANCE, 0, 255, 0, 0);

	ret = input_register_device(aw->input);
	if (ret) {
		dev_err(&client->dev, "input_register_device failed: %d\n", ret);
		return ret;
	}

	if (gpio_is_valid(aw->irq_gpio)) {
		ret = gpio_request_one(aw->irq_gpio, GPIOF_IN, "aw9610x_irq");
		if (ret) {
			dev_err(&client->dev, "request irq-gpio %d failed: %d\n",
				aw->irq_gpio, ret);
			return ret;
		}
		aw->irq = gpio_to_irq(aw->irq_gpio);
		if (aw->irq > 0) {
			ret = request_threaded_irq(aw->irq, NULL, aw9610x_irq,
						   IRQF_TRIGGER_FALLING |
						   IRQF_ONESHOT,
						   "aw9610x_irq", aw);
			if (ret) {
				dev_err(&client->dev,
					"request_threaded_irq(%d) failed: %d\n",
					aw->irq, ret);
				gpio_free(aw->irq_gpio);
				return ret;
			}
			enable_irq_wake(aw->irq);
		}
	}

	i2c_set_clientdata(client, aw);
	g_aw9610x[aw->sar_num] = aw;

	ret = sysfs_create_group(&client->dev.kobj, &aw9610x_attr_group);
	if (ret) {
		dev_err(&client->dev, "sysfs_create_group failed: %d\n", ret);
		goto err_irq;
	}

	if (aw->using_firmware) {
		ret = request_firmware_nowait(THIS_MODULE, FW_ACTION_HOTPLUG,
					      aw->fw_name, &client->dev,
					      GFP_KERNEL, aw,
					      aw9610x_cfg_fw_cb);
		if (ret)
			dev_warn(&client->dev,
				 "request_firmware_nowait(%s) failed: %d\n",
				 aw->fw_name, ret);
	}

	send_aw9610_uevent(0, 0, aw->sar_num);
	return 0;

err_irq:
	g_aw9610x[aw->sar_num] = NULL;
	if (aw->irq > 0) {
		disable_irq_wake(aw->irq);
		free_irq(aw->irq, aw);
	}
	if (gpio_is_valid(aw->irq_gpio))
		gpio_free(aw->irq_gpio);
	return ret;
}

static int aw9610x_i2c_remove(struct i2c_client *client)
{
	struct aw9610x *aw = i2c_get_clientdata(client);

	if (!aw)
		return 0;

	sysfs_remove_group(&client->dev.kobj, &aw9610x_attr_group);
	g_aw9610x[aw->sar_num] = NULL;
	if (aw->irq > 0) {
		disable_irq_wake(aw->irq);
		free_irq(aw->irq, aw);
	}
	if (gpio_is_valid(aw->irq_gpio))
		gpio_free(aw->irq_gpio);
	return 0;
}

static void aw9610x_i2c_shutdown(struct i2c_client *client)
{
	struct aw9610x *aw = i2c_get_clientdata(client);

	if (!aw)
		return;

	if (aw->irq > 0)
		disable_irq(aw->irq);

	/* Match stock.elf::aw9610x_i2c_shutdown (0xffffff800875b934): sleep */
	aw9610x_i2c_write(aw, AW9610X_REG_CMD, AW9610X_CMD_SLEEP);
}

static const struct i2c_device_id aw9610x_i2c_id[] = {
	{ AW9610X_I2C_NAME, 0 },
	{ }
};
MODULE_DEVICE_TABLE(i2c, aw9610x_i2c_id);

static const struct of_device_id aw9610x_of_match[] = {
	{ .compatible = "awinic,aw9610x_sar" },
	{ .compatible = "awinic,aw9610x_sar_1" },
	{ }
};
MODULE_DEVICE_TABLE(of, aw9610x_of_match);

static struct i2c_driver aw9610x_i2c_driver = {
	.driver = {
		.name = AW9610X_I2C_NAME,
		.of_match_table = aw9610x_of_match,
	},
	.probe = aw9610x_i2c_probe,
	.remove = aw9610x_i2c_remove,
	.shutdown = aw9610x_i2c_shutdown,
	.id_table = aw9610x_i2c_id,
};

module_i2c_driver(aw9610x_i2c_driver);

MODULE_DESCRIPTION("Awinic AW9610X SAR Proximity Sensor Driver");
MODULE_LICENSE("GPL v2");
