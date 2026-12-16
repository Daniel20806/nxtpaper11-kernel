// SPDX-License-Identifier: GPL-2.0
/*
 * Awinic AW87XXX Smart PA driver (4x AW87559 + ACF v0.0.0.1)
 * Reconstructed for TCL NXTPAPER 11 (eternals_11 / MT8788 / Linux 4.19.191).
 */

#include <linux/delay.h>
#include <linux/device.h>
#include <linux/firmware.h>
#include <linux/gpio.h>
#include <linux/i2c.h>
#include <linux/list.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_gpio.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/types.h>
#include <sound/control.h>
#include <sound/soc.h>

#include "aw87xxx.h"

#define AW_LOG_TAG "aw87xxx"

/* Packed ACF v0.0.0.1 container header (80 bytes) */
struct aw_acf_hdr_v0 {
	__le32 a_id;
	char a_project[16];
	__le32 a_custom_id;
	char a_vendor_pad[4];
	char a_vendor[16];
	__le32 a_version;
	__le32 a_author_id;
	__le32 a_ddt_size;
	__le32 a_ddt_num;
	__le32 a_hdr_offset;
	__le32 a_hdr_version;
	__le32 reserved[3];
} __packed;

/* Packed ACF v0.0.0.1 DDE entry (64 bytes) */
struct aw_acf_dde_v0 {
	__le32 type;
	char dev_name[16];
	__le16 dev_index;
	__le16 dev_bus;
	__le16 dev_addr;
	__le16 dev_profile;
	__le32 data_type;
	__le32 data_size;
	__le32 data_offset;
	__le32 data_crc;
	__le32 reserved[5];
} __packed;

#define AW_BIN_HEADER_LEN	60

struct aw87xxx_reg_data {
	u32 len;
	u8 *data;
};

struct aw87xxx_prof_desc {
	const char *name;
	bool valid;
	struct aw87xxx_reg_data reg_data;
};

struct aw87xxx_shared_gpio {
	struct list_head list;
	int gpio;
	int refcnt;
};

struct aw87xxx {
	struct list_head list;
	struct i2c_client *i2c;
	struct device *dev;
	struct snd_soc_component *component;
	struct mutex reg_lock;
	int dev_index;
	int reset_gpio;
	u8 chipid;
	bool hwen_status;
	bool kctl_added;
	bool acf_loaded;
	int current_prof; /* index into aw87xxx_kctl_prof_names */
	int monitor_en;
	int spin_mode;
	struct aw87xxx_prof_desc profs[AW_ACF_PROF_MAX];
};

/*
 * Exact profile names matched by vendor audio_device.xml and aw87xxx_acf.bin.
 * Order maps 1:1 to enum aw87xxx_acf_prof_id.
 */
static const char * const aw87xxx_acf_prof_names[AW_ACF_PROF_MAX] = {
	[AW_ACF_PROF_MUSIC]		= "Music",
	[AW_ACF_PROF_VOICE]		= "Voice",
	[AW_ACF_PROF_VOIP]		= "Voip",
	[AW_ACF_PROF_RINGTONE]		= "Ringtone",
	[AW_ACF_PROF_RINGTONE_HS]	= "Ringtone_hs",
	[AW_ACF_PROF_LOWPOWER]		= "Lowpower",
	[AW_ACF_PROF_BYPASS]		= "Bypass",
	[AW_ACF_PROF_MMI]		= "Mmi",
	[AW_ACF_PROF_FM]		= "Fm",
	[AW_ACF_PROF_NOTIFICATION]	= "Notification",
	[AW_ACF_PROF_RECEIVER]		= "Receiver",
	[AW_ACF_PROF_OFF]		= "Off",
};

/*
 * Exposed ALSA enum choices for aw87xxx_profile_switch_%d.
 * Always includes "Off", "Music", "Voice", "Fm", "Bypass", "Receiver" so
 * Audio HAL never fails even before userspace firmware loading finishes.
 */
static const int aw87xxx_enum_to_acf_id[] = {
	AW_ACF_PROF_OFF,
	AW_ACF_PROF_MUSIC,
	AW_ACF_PROF_VOICE,
	AW_ACF_PROF_FM,
	AW_ACF_PROF_BYPASS,
	AW_ACF_PROF_RECEIVER,
};

static LIST_HEAD(g_aw87xxx_list);
static LIST_HEAD(g_shared_gpio_list);
static DEFINE_MUTEX(g_aw87xxx_lock);
static struct snd_soc_component *g_aw87xxx_component;
static int g_aw87xxx_dev_cnt;

static int aw87xxx_i2c_write_byte(struct aw87xxx *aw, u8 reg, u8 val)
{
	int ret = -EIO;
	int retry;

	for (retry = 0; retry < 5; retry++) {
		ret = i2c_smbus_write_byte_data(aw->i2c, reg, val);
		if (ret == 0)
			return 0;
		usleep_range(1000, 1500);
	}
	dev_err(aw->dev, "%s: dev%d i2c write reg 0x%02x=0x%02x failed: %d\n",
		__func__, aw->dev_index, reg, val, ret);
	return ret;
}

static int aw87xxx_i2c_read_byte(struct aw87xxx *aw, u8 reg, u8 *val)
{
	int ret = -EIO;
	int retry;

	for (retry = 0; retry < 5; retry++) {
		ret = i2c_smbus_read_byte_data(aw->i2c, reg);
		if (ret >= 0) {
			*val = (u8)ret;
			return 0;
		}
		usleep_range(1000, 1500);
	}
	dev_err(aw->dev, "%s: dev%d i2c read reg 0x%02x failed: %d\n",
		__func__, aw->dev_index, reg, ret);
	return ret;
}

static int aw87xxx_shared_gpio_acquire(struct device *dev, int gpio)
{
	struct aw87xxx_shared_gpio *sg;
	int ret;

	if (!gpio_is_valid(gpio))
		return 0;

	list_for_each_entry(sg, &g_shared_gpio_list, list) {
		if (sg->gpio == gpio) {
			sg->refcnt++;
			return 0;
		}
	}

	ret = gpio_request_one(gpio, GPIOF_OUT_INIT_LOW, "aw87xxx_rst");
	if (ret) {
		dev_err(dev, "request reset gpio %d failed: %d\n", gpio, ret);
		return ret;
	}

	sg = kzalloc(sizeof(*sg), GFP_KERNEL);
	if (!sg) {
		gpio_free(gpio);
		return -ENOMEM;
	}
	sg->gpio = gpio;
	sg->refcnt = 1;
	list_add_tail(&sg->list, &g_shared_gpio_list);

	/* Hardware reset pulse once per shared GPIO line */
	gpio_set_value_cansleep(gpio, 0);
	usleep_range(2000, 2500);
	gpio_set_value_cansleep(gpio, 1);
	usleep_range(2000, 2500);
	return 0;
}

static void aw87xxx_shared_gpio_release(int gpio)
{
	struct aw87xxx_shared_gpio *sg, *tmp;

	if (!gpio_is_valid(gpio))
		return;

	list_for_each_entry_safe(sg, tmp, &g_shared_gpio_list, list) {
		if (sg->gpio == gpio) {
			sg->refcnt--;
			if (sg->refcnt <= 0) {
				gpio_set_value_cansleep(gpio, 0);
				gpio_free(gpio);
				list_del(&sg->list);
				kfree(sg);
			}
			return;
		}
	}
}

static void aw87xxx_free_profiles(struct aw87xxx *aw)
{
	int i;

	for (i = 0; i < AW_ACF_PROF_MAX; i++) {
		kfree(aw->profs[i].reg_data.data);
		aw->profs[i].reg_data.data = NULL;
		aw->profs[i].reg_data.len = 0;
		aw->profs[i].valid = false;
	}
	aw->acf_loaded = false;
}

static int aw87xxx_parse_acf_for_dev(struct aw87xxx *aw, const u8 *buf,
				     size_t size)
{
	const struct aw_acf_hdr_v0 *hdr;
	u32 file_id, hdr_ver, ddt_num, hdr_off;
	u32 i;
	int loaded = 0;

	if (!buf || size < sizeof(*hdr))
		return -EINVAL;

	hdr = (const struct aw_acf_hdr_v0 *)buf;
	file_id = le32_to_cpu(hdr->a_id);
	hdr_ver = le32_to_cpu(hdr->a_hdr_version);
	ddt_num = le32_to_cpu(hdr->a_ddt_num);
	hdr_off = le32_to_cpu(hdr->a_hdr_offset);

	if (file_id != AW87XXX_ACF_FILE_ID) {
		dev_err(aw->dev, "invalid ACF file id: 0x%08x\n", file_id);
		return -EINVAL;
	}
	if (hdr_ver != AW87XXX_ACF_HDR_VER_0_0_0_1) {
		dev_err(aw->dev, "unsupported ACF hdr version: 0x%08x\n",
			hdr_ver);
		return -EINVAL;
	}
	if (hdr_off > size || ddt_num > 256 ||
	    hdr_off + ddt_num * sizeof(struct aw_acf_dde_v0) > size) {
		dev_err(aw->dev, "corrupt ACF table (off=%u num=%u size=%zu)\n",
			hdr_off, ddt_num, size);
		return -EINVAL;
	}

	aw87xxx_free_profiles(aw);

	for (i = 0; i < ddt_num; i++) {
		const struct aw_acf_dde_v0 *dde;
		u16 d_idx, d_prof;
		u32 d_type, d_size, d_off;
		u32 reg_len;
		u8 *copy;

		dde = (const struct aw_acf_dde_v0 *)
			(buf + hdr_off + i * sizeof(*dde));
		d_idx = le16_to_cpu(dde->dev_index);
		d_prof = le16_to_cpu(dde->dev_profile);
		d_type = le32_to_cpu(dde->data_type);
		d_size = le32_to_cpu(dde->data_size);
		d_off = le32_to_cpu(dde->data_offset);

		if (d_idx != aw->dev_index)
			continue;
		if (d_type != AW87XXX_DDE_DATA_TYPE_REG)
			continue;
		if (d_prof >= AW_ACF_PROF_MAX)
			continue;
		if (d_size <= AW_BIN_HEADER_LEN || d_off > size ||
		    d_off + d_size > size)
			continue;

		reg_len = d_size - AW_BIN_HEADER_LEN;
		if (reg_len & 1)
			reg_len--;
		if (reg_len == 0)
			continue;

		copy = kmemdup(buf + d_off + AW_BIN_HEADER_LEN, reg_len,
			       GFP_KERNEL);
		if (!copy)
			return -ENOMEM;

		kfree(aw->profs[d_prof].reg_data.data);
		aw->profs[d_prof].reg_data.data = copy;
		aw->profs[d_prof].reg_data.len = reg_len;
		aw->profs[d_prof].name = aw87xxx_acf_prof_names[d_prof];
		aw->profs[d_prof].valid = true;
		loaded++;
	}

	aw->acf_loaded = (loaded > 0);
	dev_info(aw->dev, "dev%d loaded %d profiles from %s\n",
		 aw->dev_index, loaded, AW87XXX_ACF_BIN_NAME);
	return loaded > 0 ? 0 : -ENOENT;
}

static int aw87xxx_ensure_acf_loaded(struct aw87xxx *aw)
{
	const struct firmware *fw = NULL;
	int ret;

	if (aw->acf_loaded)
		return 0;

	ret = request_firmware(&fw, AW87XXX_ACF_BIN_NAME, aw->dev);
	if (ret || !fw) {
		dev_warn(aw->dev, "dev%d request_firmware(%s) failed: %d\n",
			 aw->dev_index, AW87XXX_ACF_BIN_NAME, ret);
		return ret ? ret : -ENOENT;
	}

	ret = aw87xxx_parse_acf_for_dev(aw, fw->data, fw->size);
	release_firmware(fw);
	return ret;
}

static void aw87xxx_acf_fw_cb(const struct firmware *fw, void *context)
{
	struct aw87xxx *aw = context;

	if (!aw)
		goto out;
	if (!fw || !fw->data) {
		dev_warn(aw->dev, "dev%d async %s not ready yet, will retry on demand\n",
			 aw->dev_index, AW87XXX_ACF_BIN_NAME);
		goto out;
	}

	mutex_lock(&aw->reg_lock);
	aw87xxx_parse_acf_for_dev(aw, fw->data, fw->size);
	mutex_unlock(&aw->reg_lock);
out:
	if (fw)
		release_firmware(fw);
}

static int aw87xxx_dev_reg_update(struct aw87xxx *aw,
				  const struct aw87xxx_reg_data *reg_data)
{
	u32 i;
	int ret;

	if (!reg_data || !reg_data->data || !reg_data->len)
		return -EINVAL;

	for (i = 0; i + 1 < reg_data->len; i += 2) {
		u8 reg = reg_data->data[i];
		u8 val = reg_data->data[i + 1];

		if (reg == AW87XXX_REG_DELAY) {
			usleep_range((unsigned long)val * 1000,
				     (unsigned long)val * 1000 + 10);
			continue;
		}
		ret = aw87xxx_i2c_write_byte(aw, reg, val);
		if (ret < 0)
			return ret;
	}
	return 0;
}

static int aw87xxx_update_profile_locked(struct aw87xxx *aw, int enum_idx)
{
	int acf_id;
	int ret;

	if (enum_idx < 0 || enum_idx >= ARRAY_SIZE(aw87xxx_enum_to_acf_id))
		return -EINVAL;

	acf_id = aw87xxx_enum_to_acf_id[enum_idx];

	if (!aw->acf_loaded)
		aw87xxx_ensure_acf_loaded(aw);

	if (acf_id == AW_ACF_PROF_OFF) {
		if (aw->profs[AW_ACF_PROF_OFF].valid)
			ret = aw87xxx_dev_reg_update(aw,
				&aw->profs[AW_ACF_PROF_OFF].reg_data);
		else
			ret = aw87xxx_i2c_write_byte(aw, AW87XXX_REG_SYSCTRL, 0x00);
		if (ret == 0) {
			aw->hwen_status = false;
			aw->current_prof = enum_idx;
		}
		return ret;
	}

	if (!aw->profs[acf_id].valid) {
		dev_warn(aw->dev, "dev%d profile %s not available in ACF\n",
			 aw->dev_index, aw87xxx_acf_prof_names[acf_id]);
		return -ENOENT;
	}

	if (gpio_is_valid(aw->reset_gpio))
		gpio_set_value_cansleep(aw->reset_gpio, 1);

	ret = aw87xxx_dev_reg_update(aw, &aw->profs[acf_id].reg_data);
	if (ret == 0) {
		aw->hwen_status = true;
		aw->current_prof = enum_idx;
	}
	return ret;
}

static int aw87xxx_profile_switch_info(struct snd_kcontrol *kcontrol,
				       struct snd_ctl_elem_info *uinfo)
{
	int count = ARRAY_SIZE(aw87xxx_enum_to_acf_id);

	uinfo->type = SNDRV_CTL_ELEM_TYPE_ENUMERATED;
	uinfo->count = 1;
	uinfo->value.enumerated.items = count;
	if (uinfo->value.enumerated.item >= count)
		uinfo->value.enumerated.item = count - 1;

	strlcpy(uinfo->value.enumerated.name,
		aw87xxx_acf_prof_names[aw87xxx_enum_to_acf_id[uinfo->value.enumerated.item]],
		sizeof(uinfo->value.enumerated.name));
	return 0;
}

static int aw87xxx_profile_switch_get(struct snd_kcontrol *kcontrol,
				      struct snd_ctl_elem_value *ucontrol)
{
	struct aw87xxx *aw = (struct aw87xxx *)kcontrol->private_value;

	if (!aw)
		return -EINVAL;

	mutex_lock(&aw->reg_lock);
	ucontrol->value.enumerated.item[0] = aw->current_prof;
	mutex_unlock(&aw->reg_lock);
	return 0;
}

static int aw87xxx_profile_switch_put(struct snd_kcontrol *kcontrol,
				      struct snd_ctl_elem_value *ucontrol)
{
	struct aw87xxx *aw = (struct aw87xxx *)kcontrol->private_value;
	int val = ucontrol->value.enumerated.item[0];
	int ret;

	if (!aw)
		return -EINVAL;

	mutex_lock(&aw->reg_lock);
	ret = aw87xxx_update_profile_locked(aw, val);
	mutex_unlock(&aw->reg_lock);

	return ret < 0 ? ret : 0;
}

static int aw87xxx_monitor_switch_info(struct snd_kcontrol *kcontrol,
				       struct snd_ctl_elem_info *uinfo)
{
	uinfo->type = SNDRV_CTL_ELEM_TYPE_INTEGER;
	uinfo->count = 1;
	uinfo->value.integer.min = 0;
	uinfo->value.integer.max = 1;
	return 0;
}

static int aw87xxx_monitor_switch_get(struct snd_kcontrol *kcontrol,
				      struct snd_ctl_elem_value *ucontrol)
{
	struct aw87xxx *aw = (struct aw87xxx *)kcontrol->private_value;

	if (!aw)
		return -EINVAL;
	ucontrol->value.integer.value[0] = aw->monitor_en;
	return 0;
}

static int aw87xxx_monitor_switch_put(struct snd_kcontrol *kcontrol,
				      struct snd_ctl_elem_value *ucontrol)
{
	struct aw87xxx *aw = (struct aw87xxx *)kcontrol->private_value;

	if (!aw)
		return -EINVAL;
	aw->monitor_en = !!ucontrol->value.integer.value[0];
	return 0;
}

static int aw87xxx_spin_switch_info(struct snd_kcontrol *kcontrol,
				    struct snd_ctl_elem_info *uinfo)
{
	uinfo->type = SNDRV_CTL_ELEM_TYPE_INTEGER;
	uinfo->count = 1;
	uinfo->value.integer.min = 0;
	uinfo->value.integer.max = 3;
	return 0;
}

static int aw87xxx_spin_switch_get(struct snd_kcontrol *kcontrol,
				   struct snd_ctl_elem_value *ucontrol)
{
	struct aw87xxx *aw = (struct aw87xxx *)kcontrol->private_value;

	if (!aw)
		return -EINVAL;
	ucontrol->value.integer.value[0] = aw->spin_mode;
	return 0;
}

static int aw87xxx_spin_switch_put(struct snd_kcontrol *kcontrol,
				   struct snd_ctl_elem_value *ucontrol)
{
	struct aw87xxx *aw = (struct aw87xxx *)kcontrol->private_value;

	if (!aw)
		return -EINVAL;
	aw->spin_mode = ucontrol->value.integer.value[0];
	return 0;
}

static int aw87xxx_add_controls_for_dev(struct snd_soc_component *component,
					struct aw87xxx *aw)
{
	struct snd_kcontrol_new *kctls;
	char *prof_name, *mon_name, *spin_name;
	int ret;

	if (!component || !aw || aw->kctl_added)
		return 0;

	kctls = devm_kcalloc(aw->dev, 3, sizeof(*kctls), GFP_KERNEL);
	if (!kctls)
		return -ENOMEM;

	prof_name = devm_kasprintf(aw->dev, GFP_KERNEL,
				   "aw87xxx_profile_switch_%d", aw->dev_index);
	mon_name = devm_kasprintf(aw->dev, GFP_KERNEL,
				  "aw87xxx_monitor_switch_%d", aw->dev_index);
	spin_name = devm_kasprintf(aw->dev, GFP_KERNEL,
				   "aw87xxx_spin_switch_%d", aw->dev_index);
	if (!prof_name || !mon_name || !spin_name)
		return -ENOMEM;

	kctls[0].iface = SNDRV_CTL_ELEM_IFACE_MIXER;
	kctls[0].name = prof_name;
	kctls[0].info = aw87xxx_profile_switch_info;
	kctls[0].get = aw87xxx_profile_switch_get;
	kctls[0].put = aw87xxx_profile_switch_put;
	kctls[0].private_value = (unsigned long)aw;

	kctls[1].iface = SNDRV_CTL_ELEM_IFACE_MIXER;
	kctls[1].name = mon_name;
	kctls[1].info = aw87xxx_monitor_switch_info;
	kctls[1].get = aw87xxx_monitor_switch_get;
	kctls[1].put = aw87xxx_monitor_switch_put;
	kctls[1].private_value = (unsigned long)aw;

	kctls[2].iface = SNDRV_CTL_ELEM_IFACE_MIXER;
	kctls[2].name = spin_name;
	kctls[2].info = aw87xxx_spin_switch_info;
	kctls[2].get = aw87xxx_spin_switch_get;
	kctls[2].put = aw87xxx_spin_switch_put;
	kctls[2].private_value = (unsigned long)aw;

	ret = snd_soc_add_component_controls(component, kctls, 3);
	if (ret) {
		dev_err(aw->dev, "add kcontrols for dev%d failed: %d\n",
			aw->dev_index, ret);
		return ret;
	}

	aw->component = component;
	aw->kctl_added = true;
	dev_info(aw->dev, "added kcontrols for dev%d (%s)\n",
		 aw->dev_index, prof_name);
	return 0;
}

int aw87xxx_add_codec_controls(void *codec)
{
	struct snd_soc_component *component = codec;
	struct aw87xxx *aw;
	int ret = 0;

	if (!component)
		return -EINVAL;

	mutex_lock(&g_aw87xxx_lock);
	g_aw87xxx_component = component;
	list_for_each_entry(aw, &g_aw87xxx_list, list) {
		ret = aw87xxx_add_controls_for_dev(component, aw);
		if (ret)
			dev_err(aw->dev, "failed to attach controls for dev%d: %d\n",
				aw->dev_index, ret);
	}
	mutex_unlock(&g_aw87xxx_lock);
	return 0;
}
EXPORT_SYMBOL_GPL(aw87xxx_add_codec_controls);

static ssize_t profile_show(struct device *dev, struct device_attribute *attr,
			    char *buf)
{
	struct aw87xxx *aw = dev_get_drvdata(dev);
	int prof_id;

	mutex_lock(&aw->reg_lock);
	prof_id = aw87xxx_enum_to_acf_id[aw->current_prof];
	mutex_unlock(&aw->reg_lock);
	return scnprintf(buf, PAGE_SIZE, "%s\n", aw87xxx_acf_prof_names[prof_id]);
}

static ssize_t profile_store(struct device *dev, struct device_attribute *attr,
			     const char *buf, size_t count)
{
	struct aw87xxx *aw = dev_get_drvdata(dev);
	int i;

	for (i = 0; i < ARRAY_SIZE(aw87xxx_enum_to_acf_id); i++) {
		const char *nm = aw87xxx_acf_prof_names[aw87xxx_enum_to_acf_id[i]];

		if (sysfs_streq(buf, nm)) {
			mutex_lock(&aw->reg_lock);
			aw87xxx_update_profile_locked(aw, i);
			mutex_unlock(&aw->reg_lock);
			return count;
		}
	}
	return -EINVAL;
}

static ssize_t hwen_show(struct device *dev, struct device_attribute *attr,
			 char *buf)
{
	struct aw87xxx *aw = dev_get_drvdata(dev);

	return scnprintf(buf, PAGE_SIZE, "%d\n", aw->hwen_status ? 1 : 0);
}

static ssize_t reg_show(struct device *dev, struct device_attribute *attr,
			char *buf)
{
	struct aw87xxx *aw = dev_get_drvdata(dev);
	ssize_t len = 0;
	u8 reg, val = 0;

	mutex_lock(&aw->reg_lock);
	for (reg = 0; reg < 0x10; reg++) {
		if (aw87xxx_i2c_read_byte(aw, reg, &val) == 0)
			len += scnprintf(buf + len, PAGE_SIZE - len,
					 "reg:0x%02x=0x%02x\n", reg, val);
	}
	mutex_unlock(&aw->reg_lock);
	return len;
}

static DEVICE_ATTR_RW(profile);
static DEVICE_ATTR_RO(hwen);
static DEVICE_ATTR_RO(reg);

static struct attribute *aw87xxx_attributes[] = {
	&dev_attr_profile.attr,
	&dev_attr_hwen.attr,
	&dev_attr_reg.attr,
	NULL,
};

static const struct attribute_group aw87xxx_attr_group = {
	.attrs = aw87xxx_attributes,
};

static int aw87xxx_i2c_probe(struct i2c_client *client,
			     const struct i2c_device_id *id)
{
	struct device_node *np = client->dev.of_node;
	struct aw87xxx *aw;
	u32 dev_idx = 0;
	u8 chipid = 0;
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
	aw->reset_gpio = -EINVAL;
	aw->current_prof = 0; /* Off */
	mutex_init(&aw->reg_lock);

	if (np) {
		if (of_property_read_u32(np, "dev_index", &dev_idx) == 0)
			aw->dev_index = (int)dev_idx;
		else
			aw->dev_index = g_aw87xxx_dev_cnt;
		aw->reset_gpio = of_get_named_gpio(np, "reset-gpio", 0);
	} else {
		aw->dev_index = g_aw87xxx_dev_cnt;
	}

	mutex_lock(&g_aw87xxx_lock);
	ret = aw87xxx_shared_gpio_acquire(&client->dev, aw->reset_gpio);
	mutex_unlock(&g_aw87xxx_lock);
	if (ret) {
		dev_err(&client->dev, "failed to acquire reset-gpio: %d\n", ret);
		return ret;
	}

	ret = aw87xxx_i2c_read_byte(aw, AW87XXX_REG_CHIPID, &chipid);
	if (ret) {
		dev_err(&client->dev,
			"dev%d read chipid failed (%d), aborting probe cleanly\n",
			aw->dev_index, ret);
		goto err_gpio;
	}
	aw->chipid = chipid;
	dev_info(&client->dev, "dev%d detected chipid=0x%02x (addr=0x%02x)\n",
		 aw->dev_index, aw->chipid, client->addr);

	/* Put PA into safe OFF state on probe */
	aw87xxx_i2c_write_byte(aw, AW87XXX_REG_SYSCTRL, 0x00);

	i2c_set_clientdata(client, aw);

	ret = sysfs_create_group(&client->dev.kobj, &aw87xxx_attr_group);
	if (ret) {
		dev_err(&client->dev, "sysfs_create_group failed: %d\n", ret);
		goto err_gpio;
	}

	mutex_lock(&g_aw87xxx_lock);
	list_add_tail(&aw->list, &g_aw87xxx_list);
	g_aw87xxx_dev_cnt++;
	if (g_aw87xxx_component)
		aw87xxx_add_controls_for_dev(g_aw87xxx_component, aw);
	mutex_unlock(&g_aw87xxx_lock);

	ret = request_firmware_nowait(THIS_MODULE, FW_ACTION_HOTPLUG,
				      AW87XXX_ACF_BIN_NAME, &client->dev,
				      GFP_KERNEL, aw, aw87xxx_acf_fw_cb);
	if (ret)
		dev_warn(&client->dev,
			 "dev%d async request_firmware_nowait failed (%d), will load on demand\n",
			 aw->dev_index, ret);

	dev_info(&client->dev, "probe succeed, dev_index=%d, g_aw87xxx_dev_cnt=%d\n",
		 aw->dev_index, g_aw87xxx_dev_cnt);
	return 0;

err_gpio:
	mutex_lock(&g_aw87xxx_lock);
	aw87xxx_shared_gpio_release(aw->reset_gpio);
	mutex_unlock(&g_aw87xxx_lock);
	return ret;
}

static int aw87xxx_i2c_remove(struct i2c_client *client)
{
	struct aw87xxx *aw = i2c_get_clientdata(client);

	if (!aw)
		return 0;

	sysfs_remove_group(&client->dev.kobj, &aw87xxx_attr_group);

	mutex_lock(&aw->reg_lock);
	aw87xxx_i2c_write_byte(aw, AW87XXX_REG_SYSCTRL, 0x00);
	aw87xxx_free_profiles(aw);
	mutex_unlock(&aw->reg_lock);

	mutex_lock(&g_aw87xxx_lock);
	list_del(&aw->list);
	if (g_aw87xxx_dev_cnt > 0)
		g_aw87xxx_dev_cnt--;
	aw87xxx_shared_gpio_release(aw->reset_gpio);
	mutex_unlock(&g_aw87xxx_lock);
	return 0;
}

static void aw87xxx_i2c_shutdown(struct i2c_client *client)
{
	struct aw87xxx *aw = i2c_get_clientdata(client);
	int ret;

	if (!aw)
		return;

	/*
	 * Never call aw87xxx_ensure_acf_loaded() / request_firmware() during
	 * device_shutdown(): mmc_bus_shutdown() has already quiesced mmcblk0
	 * and powered off eMMC, so any VFS read of /vendor/firmware/aw87xxx_acf.bin
	 * deadlocks both reboot and poweroff in TASK_UNINTERRUPTIBLE state.
	 */
	mutex_lock(&aw->reg_lock);
	if (aw->acf_loaded && aw->profs[AW_ACF_PROF_OFF].valid)
		ret = aw87xxx_dev_reg_update(aw,
				&aw->profs[AW_ACF_PROF_OFF].reg_data);
	else
		ret = aw87xxx_i2c_write_byte(aw, AW87XXX_REG_SYSCTRL, 0x00);
	if (ret == 0) {
		aw->hwen_status = false;
		aw->current_prof = 0; /* Off */
	}
	mutex_unlock(&aw->reg_lock);
}

static const struct i2c_device_id aw87xxx_i2c_id[] = {
	{ "aw87xxx_pa", 0 },
	{ }
};
MODULE_DEVICE_TABLE(i2c, aw87xxx_i2c_id);

static const struct of_device_id aw87xxx_of_match[] = {
	{ .compatible = "awinic,aw87xxx_pa" },
	{ }
};
MODULE_DEVICE_TABLE(of, aw87xxx_of_match);

static struct i2c_driver aw87xxx_i2c_driver = {
	.driver = {
		.name = "aw87xxx_pa",
		.owner = THIS_MODULE,
		.of_match_table = of_match_ptr(aw87xxx_of_match),
	},
	.probe = aw87xxx_i2c_probe,
	.remove = aw87xxx_i2c_remove,
	.shutdown = aw87xxx_i2c_shutdown,
	.id_table = aw87xxx_i2c_id,
};

static int __init aw87xxx_pa_init(void)
{
	return i2c_add_driver(&aw87xxx_i2c_driver);
}

static void __exit aw87xxx_pa_exit(void)
{
	i2c_del_driver(&aw87xxx_i2c_driver);
}

module_init(aw87xxx_pa_init);
module_exit(aw87xxx_pa_exit);

MODULE_DESCRIPTION("Awinic AW87XXX Smart PA Driver (" AW87XXX_DRIVER_VERSION ")");
MODULE_LICENSE("GPL v2");
