// SPDX-License-Identifier: GPL-2.0
/*
 * Silan SC7A20 3-axis accelerometer driver for MTK Sensor 1.0.
 * Reconstructed for TCL NXTPAPER 11 (eternals_11 / I2C1 @ 0x18).
 */

#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/slab.h>

#include "accel.h"
#include "accel_factory.h"
#include "cust_acc.h"
#include "hwmsensor.h"
#include "sensors_io.h"

#define SC7A20_DEV_NAME		"sc7a20"
#define SC7A20_REG_WHO_AM_I	0x0f
#define SC7A20_WHO_AM_I_VAL	0x11
#define SC7A20_REG_CFG_1F	0x1f
#define SC7A20_REG_CTRL1	0x20
#define SC7A20_REG_CTRL4	0x23
#define SC7A20_REG_OUT_X_L	0x28
#define SC7A20_REG_CFG_59	0x59
#define SC7A20_REG_CHIP_SUBID	0x70
#define SC7A20_CHIP_SUBID_EXT	0x26

#define SC7A20_ODR_POWER_DOWN	0x00
#define SC7A20_ODR_10HZ_XYZ	0x27
#define SC7A20_ODR_25HZ_XYZ	0x37
#define SC7A20_ODR_50HZ_XYZ	0x47
#define SC7A20_ODR_100HZ_XYZ	0x57
#define SC7A20_ODR_200HZ_XYZ	0x67
#define SC7A20_CTRL4_BDU_2G	0x80 /* BDU=1, FS=+-2g (stock reg[0x70]==0x26) */
#define SC7A20_CTRL4_BDU_HR_2G	0x88 /* BDU=1, FS=+-2g, HR=1 (12-bit, 1024 LSB/g) */
#define SC7A20_SENSITIVITY	1024
#define SC7A20_AXES_NUM		3

struct sc7a20_i2c_data {
	struct i2c_client *client;
	struct acc_hw *hw;
	struct hwmsen_convert cvt;
	struct mutex lock;
	bool power_on;
	bool is_sc7a20_ext;
	int cali_sw[SC7A20_AXES_NUM];
	u8 odr_reg;
};

static struct acc_hw sc7a20_accel_cust;
static struct acc_hw *sc7a20_hw = &sc7a20_accel_cust;
static struct sc7a20_i2c_data *sc7a20_obj;
static int sc7a20_init_flag = -1;

static int sc7a20_write_reg(struct i2c_client *client, u8 reg, u8 val)
{
	int ret;

	ret = i2c_smbus_write_byte_data(client, reg, val);
	if (ret < 0)
		pr_err("sc7a20: write reg 0x%02x=0x%02x failed: %d\n",
		       reg, val, ret);
	return ret;
}

static int sc7a20_read_reg(struct i2c_client *client, u8 reg, u8 *val)
{
	int ret;

	ret = i2c_smbus_read_byte_data(client, reg);
	if (ret < 0)
		return ret;
	*val = (u8)ret;
	return 0;
}

static int SC7A20_SetPowerMode(struct i2c_client *client, bool enable)
{
	struct sc7a20_i2c_data *obj = i2c_get_clientdata(client);
	u8 val;
	int ret;

	if (!obj)
		return -EINVAL;

	val = enable ? obj->odr_reg : SC7A20_ODR_POWER_DOWN;
	ret = sc7a20_write_reg(client, SC7A20_REG_CTRL1, val);
	if (ret == 0)
		obj->power_on = enable;
	return ret;
}

static int SC7A20_SetBWRate(struct i2c_client *client, u8 odr_reg)
{
	struct sc7a20_i2c_data *obj = i2c_get_clientdata(client);

	if (!obj)
		return -EINVAL;

	obj->odr_reg = odr_reg;
	if (!obj->power_on)
		return 0;
	return sc7a20_write_reg(client, SC7A20_REG_CTRL1, obj->odr_reg);
}

static int SC7A20_Init(struct i2c_client *client, int reset_cali)
{
	struct sc7a20_i2c_data *obj = i2c_get_clientdata(client);
	u8 chip_id = 0, ctrl4 = 0;
	int ret;

	if (!obj)
		return -EINVAL;

	ret = sc7a20_read_reg(client, SC7A20_REG_WHO_AM_I, &chip_id);
	if (ret < 0) {
		dev_err(&client->dev, "read WHO_AM_I failed: %d\n", ret);
		return ret;
	}
	if (chip_id != SC7A20_WHO_AM_I_VAL) {
		dev_err(&client->dev, "unexpected WHO_AM_I: 0x%02x (expect 0x%02x)\n",
			chip_id, SC7A20_WHO_AM_I_VAL);
		return -ENODEV;
	}

	obj->odr_reg = SC7A20_ODR_100HZ_XYZ;
	ret = SC7A20_SetPowerMode(client, false);
	if (ret < 0)
		return ret;

	if (obj->is_sc7a20_ext) {
		sc7a20_write_reg(client, SC7A20_REG_CFG_59, 0x04);
		sc7a20_write_reg(client, SC7A20_REG_CFG_1F, 0x04);
	}

	ret = sc7a20_read_reg(client, SC7A20_REG_CTRL4, &ctrl4);
	if (ret < 0)
		ctrl4 = 0;
	ctrl4 = (ctrl4 & 0xcf) | (obj->is_sc7a20_ext ?
				  SC7A20_CTRL4_BDU_2G : SC7A20_CTRL4_BDU_HR_2G);
	ret = sc7a20_write_reg(client, SC7A20_REG_CTRL4, ctrl4);
	if (ret < 0)
		return ret;

	if (reset_cali)
		memset(obj->cali_sw, 0, sizeof(obj->cali_sw));

	dev_info(&client->dev, "SC7A20 initialized (WHO_AM_I=0x%02x, ext=%d, ctrl4=0x%02x)\n",
		 chip_id, obj->is_sc7a20_ext, ctrl4);
	return 0;
}

static int SC7A20_ReadData(struct i2c_client *client, s16 data[SC7A20_AXES_NUM])
{
	struct sc7a20_i2c_data *obj;
	u8 raw[6];
	s16 rx, ry, rz;
	int i, ret;

	if (!client)
		return -EINVAL;
	obj = i2c_get_clientdata(client);

	/* Read 6 bytes across OUT_X_L..OUT_Z_H (0x28..0x2d) */
	for (i = 0; i < 6; i++) {
		ret = sc7a20_read_reg(client, SC7A20_REG_OUT_X_L + i, &raw[i]);
		if (ret < 0)
			return ret;
	}

	/* 12-bit left-justified two's complement -> signed >> 4 */
	rx = (s16)(((u16)raw[1] << 8) | raw[0]) >> 4;
	ry = (s16)(((u16)raw[3] << 8) | raw[2]) >> 4;
	rz = (s16)(((u16)raw[5] << 8) | raw[4]) >> 4;

	/* Stock SC7A20_ReadData axis remap for reg[0x70] == 0x26 variant */
	if (obj && obj->is_sc7a20_ext) {
		data[0] = rz;
		data[1] = rx;
		data[2] = -ry;
	} else {
		data[0] = rx;
		data[1] = ry;
		data[2] = rz;
	}
	return 0;
}

static int SC7A20_ReadSensorData(struct i2c_client *client, int out[SC7A20_AXES_NUM])
{
	struct sc7a20_i2c_data *obj = i2c_get_clientdata(client);
	s16 raw[SC7A20_AXES_NUM];
	int acc[SC7A20_AXES_NUM];
	int ret;

	if (!obj)
		return -EINVAL;

	mutex_lock(&obj->lock);
	if (!obj->power_on) {
		ret = SC7A20_SetPowerMode(client, true);
		if (ret < 0) {
			mutex_unlock(&obj->lock);
			return ret;
		}
		msleep(20);
	}

	ret = SC7A20_ReadData(client, raw);
	mutex_unlock(&obj->lock);
	if (ret < 0)
		return ret;

	raw[0] += obj->cali_sw[0];
	raw[1] += obj->cali_sw[1];
	raw[2] += obj->cali_sw[2];

	/* Convert to m/s^2 * 1000 with board orientation map */
	acc[obj->cvt.map[0]] = obj->cvt.sign[0] * raw[0] * GRAVITY_EARTH_1000 /
			       SC7A20_SENSITIVITY;
	acc[obj->cvt.map[1]] = obj->cvt.sign[1] * raw[1] * GRAVITY_EARTH_1000 /
			       SC7A20_SENSITIVITY;
	acc[obj->cvt.map[2]] = obj->cvt.sign[2] * raw[2] * GRAVITY_EARTH_1000 /
			       SC7A20_SENSITIVITY;

	out[0] = acc[0];
	out[1] = acc[1];
	out[2] = acc[2];
	return 0;
}

static int sc7a20_open_report_data(int open)
{
	return 0;
}

static int sc7a20_enable_nodata(int en)
{
	int ret;

	if (!sc7a20_obj || !sc7a20_obj->client)
		return -ENODEV;

	mutex_lock(&sc7a20_obj->lock);
	ret = SC7A20_SetPowerMode(sc7a20_obj->client, en != 0);
	mutex_unlock(&sc7a20_obj->lock);
	return ret;
}

static int sc7a20_set_delay(u64 ns)
{
	u64 ms = ns;
	u8 odr;
	int ret;

	if (!sc7a20_obj || !sc7a20_obj->client)
		return -ENODEV;

	do_div(ms, 1000000);
	if (ms <= 5)
		odr = SC7A20_ODR_200HZ_XYZ;
	else if (ms <= 10)
		odr = SC7A20_ODR_100HZ_XYZ;
	else if (ms <= 20)
		odr = SC7A20_ODR_50HZ_XYZ;
	else if (ms <= 40)
		odr = SC7A20_ODR_25HZ_XYZ;
	else
		odr = SC7A20_ODR_10HZ_XYZ;

	mutex_lock(&sc7a20_obj->lock);
	ret = SC7A20_SetBWRate(sc7a20_obj->client, odr);
	mutex_unlock(&sc7a20_obj->lock);
	return ret;
}

static int sc7a20_batch(int flag, int64_t samplingPeriodNs,
			int64_t maxBatchReportLatencyNs)
{
	return sc7a20_set_delay((u64)samplingPeriodNs);
}

static int sc7a20_flush(void)
{
	return acc_flush_report();
}

static int sc7a20_get_data(int *x, int *y, int *z, int *status)
{
	int out[SC7A20_AXES_NUM] = { 0 };
	int ret;

	if (!sc7a20_obj || !sc7a20_obj->client)
		return -ENODEV;

	ret = SC7A20_ReadSensorData(sc7a20_obj->client, out);
	if (ret < 0)
		return ret;

	*x = out[0];
	*y = out[1];
	*z = out[2];
	*status = SENSOR_STATUS_ACCURACY_MEDIUM;
	return 0;
}

static int sc7a20_factory_enable_sensor(bool enable_disable,
					int64_t sample_periods_ms)
{
	return sc7a20_enable_nodata(enable_disable ? 1 : 0);
}

static int sc7a20_factory_get_data(int32_t data[3], int *status)
{
	return sc7a20_get_data(&data[0], &data[1], &data[2], status);
}

static int sc7a20_factory_get_raw_data(int32_t data[3])
{
	s16 raw[SC7A20_AXES_NUM] = { 0 };
	int ret;

	if (!sc7a20_obj || !sc7a20_obj->client)
		return -ENODEV;

	mutex_lock(&sc7a20_obj->lock);
	ret = SC7A20_ReadData(sc7a20_obj->client, raw);
	mutex_unlock(&sc7a20_obj->lock);
	if (ret < 0)
		return ret;

	data[0] = raw[0];
	data[1] = raw[1];
	data[2] = raw[2];
	return 0;
}

static int sc7a20_factory_enable_calibration(void)
{
	return 0;
}

static int sc7a20_factory_clear_cali(void)
{
	if (!sc7a20_obj)
		return -ENODEV;
	memset(sc7a20_obj->cali_sw, 0, sizeof(sc7a20_obj->cali_sw));
	return 0;
}

static int sc7a20_factory_set_cali(int32_t data[3])
{
	int i;

	if (!sc7a20_obj)
		return -ENODEV;
	for (i = 0; i < SC7A20_AXES_NUM; i++)
		sc7a20_obj->cali_sw[i] =
			data[i] * SC7A20_SENSITIVITY / GRAVITY_EARTH_1000;
	return 0;
}

static int sc7a20_factory_get_cali(int32_t data[3])
{
	int i;

	if (!sc7a20_obj)
		return -ENODEV;
	for (i = 0; i < SC7A20_AXES_NUM; i++)
		data[i] = sc7a20_obj->cali_sw[i] * GRAVITY_EARTH_1000 /
			  SC7A20_SENSITIVITY;
	return 0;
}

static int sc7a20_factory_do_self_test(void)
{
	return 0;
}

static struct accel_factory_fops sc7a20_factory_fops = {
	.enable_sensor = sc7a20_factory_enable_sensor,
	.get_data = sc7a20_factory_get_data,
	.get_raw_data = sc7a20_factory_get_raw_data,
	.enable_calibration = sc7a20_factory_enable_calibration,
	.clear_cali = sc7a20_factory_clear_cali,
	.set_cali = sc7a20_factory_set_cali,
	.get_cali = sc7a20_factory_get_cali,
	.do_self_test = sc7a20_factory_do_self_test,
};

static struct accel_factory_public sc7a20_factory_device = {
	.gain = 1,
	.sensitivity = 1,
	.fops = &sc7a20_factory_fops,
};

static int sc7a20_i2c_probe(struct i2c_client *client,
			    const struct i2c_device_id *id)
{
	struct sc7a20_i2c_data *obj;
	struct acc_control_path ctl = { 0 };
	struct acc_data_path data = { 0 };
	int err;

	err = get_accel_dts_func(client->dev.of_node, sc7a20_hw);
	if (err < 0) {
		dev_err(&client->dev, "get_accel_dts_func failed: %d\n", err);
		return err;
	}

	obj = devm_kzalloc(&client->dev, sizeof(*obj), GFP_KERNEL);
	if (!obj)
		return -ENOMEM;

	obj->client = client;
	obj->hw = sc7a20_hw;
	mutex_init(&obj->lock);

	/* Stock sc7a20_i2c_probe hardcodes direction=0 (overrides DT direction=2) */
	obj->hw->direction = 0;
	err = hwmsen_get_convert(obj->hw->direction, &obj->cvt);
	if (err) {
		dev_err(&client->dev, "invalid direction %d\n",
			obj->hw->direction);
		return err;
	}

	i2c_set_clientdata(client, obj);
	sc7a20_obj = obj;

	{
		u8 sub_id = 0;

		if (sc7a20_read_reg(client, SC7A20_REG_CHIP_SUBID, &sub_id) == 0 &&
		    sub_id == SC7A20_CHIP_SUBID_EXT)
			obj->is_sc7a20_ext = true;
		dev_info(&client->dev, "sub_id=0x%02x, is_sc7a20_ext=%d\n",
			 sub_id, obj->is_sc7a20_ext);
	}

	err = SC7A20_Init(client, 1);
	if (err) {
		dev_err(&client->dev, "SC7A20_Init failed: %d\n", err);
		goto err_clear;
	}

	err = accel_factory_device_register(&sc7a20_factory_device);
	if (err) {
		dev_err(&client->dev, "accel_factory_device_register failed: %d\n",
			err);
		goto err_clear;
	}

	ctl.open_report_data = sc7a20_open_report_data;
	ctl.enable_nodata = sc7a20_enable_nodata;
	ctl.set_delay = sc7a20_set_delay;
	ctl.batch = sc7a20_batch;
	ctl.flush = sc7a20_flush;
	ctl.is_report_input_direct = false;
	ctl.is_support_batch = obj->hw->is_batch_supported;

	err = acc_register_control_path(&ctl);
	if (err) {
		dev_err(&client->dev, "acc_register_control_path failed: %d\n",
			err);
		goto err_factory;
	}

	data.get_data = sc7a20_get_data;
	data.vender_div = 1000;
	err = acc_register_data_path(&data);
	if (err) {
		dev_err(&client->dev, "acc_register_data_path failed: %d\n",
			err);
		goto err_factory;
	}

	sc7a20_init_flag = 0;
	dev_info(&client->dev, "probe OK (addr=0x%02x, dir=%d)\n",
		 client->addr, obj->hw->direction);
	return 0;

err_factory:
	accel_factory_device_deregister(&sc7a20_factory_device);
err_clear:
	sc7a20_obj = NULL;
	sc7a20_init_flag = -1;
	return err;
}

static int sc7a20_i2c_remove(struct i2c_client *client)
{
	accel_factory_device_deregister(&sc7a20_factory_device);
	SC7A20_SetPowerMode(client, false);
	sc7a20_obj = NULL;
	return 0;
}

static const struct i2c_device_id sc7a20_i2c_id[] = {
	{ SC7A20_DEV_NAME, 0 },
	{ }
};
MODULE_DEVICE_TABLE(i2c, sc7a20_i2c_id);

static const struct of_device_id sc7a20_of_match[] = {
	{ .compatible = "mediatek,sc7a20" },
	{ .compatible = "mediatek,SC7A20" },
	{ }
};
MODULE_DEVICE_TABLE(of, sc7a20_of_match);

static struct i2c_driver sc7a20_i2c_driver = {
	.driver = {
		.name = SC7A20_DEV_NAME,
		.of_match_table = sc7a20_of_match,
	},
	.probe = sc7a20_i2c_probe,
	.remove = sc7a20_i2c_remove,
	.id_table = sc7a20_i2c_id,
};

static int sc7a20_local_init(void)
{
	if (i2c_add_driver(&sc7a20_i2c_driver)) {
		pr_err("sc7a20: add i2c driver failed\n");
		return -1;
	}
	if (sc7a20_init_flag == -1) {
		pr_err("sc7a20: probe did not succeed\n");
		return -1;
	}
	return 0;
}

static int sc7a20_remove(void)
{
	i2c_del_driver(&sc7a20_i2c_driver);
	return 0;
}

static struct acc_init_info sc7a20_init_info = {
	.name = SC7A20_DEV_NAME,
	.init = sc7a20_local_init,
	.uninit = sc7a20_remove,
};

static int __init sc7a20_init(void)
{
	acc_driver_add(&sc7a20_init_info);
	return 0;
}

static void __exit sc7a20_exit(void)
{
	i2c_del_driver(&sc7a20_i2c_driver);
}

module_init(sc7a20_init);
module_exit(sc7a20_exit);

MODULE_DESCRIPTION("Silan SC7A20 Accelerometer Driver (MTK Sensor 1.0)");
MODULE_LICENSE("GPL v2");
