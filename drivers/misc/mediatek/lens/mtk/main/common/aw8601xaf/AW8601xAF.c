// SPDX-License-Identifier: GPL-2.0
/*
 * Awinic AW8601x AF VCM lens actuator driver for TCL NXTPAPER 11 (eternals_11).
 * Protocol, chip ID detection, init/mode setup, smooth release, and power-down
 * reconstructed verbatim from stock kernel.
 */

#include <linux/delay.h>
#include <linux/fs.h>
#include <linux/i2c.h>
#include <linux/uaccess.h>

#include "lens_info.h"

#define AF_DRVNAME "AW8601XAF_DRV"
#define AF_I2C_SLAVE_ADDR 0x18

#define AW_REG_CHIP_ID   0x00
#define AW_REG_CONTROL   0x02
#define AW_REG_VCM_MSB   0x03
#define AW_REG_MODE      0x06
#define AW_REG_ADV_EN    0xED

#define LOG_INF(format, args...) \
	pr_debug(AF_DRVNAME " [%s] " format, __func__, ##args)

static struct i2c_client *g_pstAF_I2Cclient;
static int *g_pAF_Opened;
static spinlock_t *g_pAF_SpinLock;

static unsigned long g_u4AF_INF;
static unsigned long g_u4AF_MACRO = 1023;
static unsigned long g_u4CurrPosition;
static int g_chip_flag; /* 0: unidirectional (0x01/0x15), 1: bidirectional (0x03/0x41) */

static int aw8601x_i2c_write(u8 reg, const u8 *val, int len)
{
	u8 buf[8];
	int ret;

	if (!g_pstAF_I2Cclient || len < 0 || len > 7)
		return -EINVAL;

	g_pstAF_I2Cclient->addr = AF_I2C_SLAVE_ADDR >> 1;
	buf[0] = reg;
	if (len > 0)
		memcpy(&buf[1], val, len);

	ret = i2c_master_send(g_pstAF_I2Cclient, buf, len + 1);
	if (ret < 0) {
		LOG_INF("I2C write reg 0x%02x failed (%d)\n", reg, ret);
		return ret;
	}
	return 0;
}

static int aw8601x_i2c_read(u8 reg, u8 *val)
{
	int ret;

	if (!g_pstAF_I2Cclient || !val)
		return -EINVAL;

	g_pstAF_I2Cclient->addr = AF_I2C_SLAVE_ADDR >> 1;
	ret = i2c_master_send(g_pstAF_I2Cclient, &reg, 1);
	if (ret < 0) {
		LOG_INF("I2C write addr 0x%02x failed (%d)\n", reg, ret);
		return ret;
	}
	ret = i2c_master_recv(g_pstAF_I2Cclient, val, 1);
	if (ret < 0) {
		LOG_INF("I2C read reg 0x%02x failed (%d)\n", reg, ret);
		return ret;
	}
	return 0;
}

static int AW8601xAF_SetPos(unsigned long a_u4Position)
{
	u8 data[2];
	int ret;

	data[0] = (u8)((a_u4Position >> 8) & 0x03);
	data[1] = (u8)(a_u4Position & 0xff);

	ret = aw8601x_i2c_write(AW_REG_VCM_MSB, data, 2);
	if (ret < 0) {
		LOG_INF("SetPos %lu failed (%d)\n", a_u4Position, ret);
		return -1;
	}
	return 0;
}

static int aw8601x_init_drv(void)
{
	u8 val;
	u8 chip_id = 0;
	u8 mode_bidir[3] = { 0x80, 0x00, 0x00 };
	u8 mode_unidir[2] = { 0x00, 0x00 };
	int flag = 0;
	int retry;
	int ret;

	for (retry = 0; retry < 5; retry++) {
		/* Enter advanced register mode */
		val = 0xAB;
		ret = aw8601x_i2c_write(AW_REG_ADV_EN, &val, 1);
		if (ret < 0)
			goto retry_delay;

		/* Detect chip ID */
		ret = aw8601x_i2c_read(AW_REG_CHIP_ID, &chip_id);
		if (ret < 0)
			goto retry_delay;

		if (chip_id == 0x03 || chip_id == 0x41)
			flag = 1;
		else
			flag = 0;

		/* Soft reset */
		val = 0x01;
		ret = aw8601x_i2c_write(AW_REG_CONTROL, &val, 1);
		if (ret < 0)
			goto retry_delay;

		val = 0x00;
		ret = aw8601x_i2c_write(AW_REG_CONTROL, &val, 1);
		if (ret < 0)
			goto retry_delay;

		usleep_range(1000, 1200);

		/* Mode configuration */
		if (flag == 1) {
			ret = aw8601x_i2c_write(AW_REG_MODE, mode_bidir,
						sizeof(mode_bidir));
			if (ret < 0)
				goto retry_delay;
		} else {
			ret = aw8601x_i2c_read(AW_REG_CONTROL, &val);
			if (ret < 0)
				goto retry_delay;
			val |= 0x02;
			ret = aw8601x_i2c_write(AW_REG_CONTROL, &val, 1);
			if (ret < 0)
				goto retry_delay;

			ret = aw8601x_i2c_write(AW_REG_MODE, mode_unidir,
						sizeof(mode_unidir));
			if (ret < 0)
				goto retry_delay;
		}

		g_chip_flag = flag;
		pr_info(AF_DRVNAME " init ok, chip_id=0x%02x flag=%d\n",
			chip_id, g_chip_flag);
		return 0;

retry_delay:
		usleep_range(500, 1000);
	}

	pr_info(AF_DRVNAME " init failed after 5 retries\n");
	return -1;
}

static inline int getAFInfo(__user struct stAF_MotorInfo *pstMotorInfo)
{
	struct stAF_MotorInfo stMotorInfo;

	stMotorInfo.u4MacroPosition = g_u4AF_MACRO;
	stMotorInfo.u4InfPosition = g_u4AF_INF;
	stMotorInfo.u4CurrentPosition = g_u4CurrPosition;
	stMotorInfo.bIsSupportSR = 1;
	stMotorInfo.bIsMotorMoving = 1;

	if (*g_pAF_Opened >= 1)
		stMotorInfo.bIsMotorOpen = 1;
	else
		stMotorInfo.bIsMotorOpen = 0;

	if (copy_to_user(pstMotorInfo, &stMotorInfo,
			 sizeof(struct stAF_MotorInfo)))
		LOG_INF("copy to user failed when getting motor information\n");

	return 0;
}

static inline int moveAF(unsigned long a_u4Position)
{
	if ((a_u4Position > g_u4AF_MACRO) || (a_u4Position < g_u4AF_INF)) {
		LOG_INF("out of range (%lu)\n", a_u4Position);
		return -EINVAL;
	}

	if (*g_pAF_Opened == 0)
		return -EIO;

	if (*g_pAF_Opened == 1) {
		spin_lock(g_pAF_SpinLock);
		*g_pAF_Opened = 2;
		spin_unlock(g_pAF_SpinLock);
	}

	if (g_u4CurrPosition == a_u4Position)
		return 0;

	if (AW8601xAF_SetPos(a_u4Position) == 0) {
		spin_lock(g_pAF_SpinLock);
		g_u4CurrPosition = a_u4Position;
		spin_unlock(g_pAF_SpinLock);
		return 0;
	}

	LOG_INF("set I2C failed when moving the motor\n");
	return -EAGAIN;
}

static inline int setAFInf(unsigned long a_u4Position)
{
	if (a_u4Position >= 1024)
		return -EINVAL;

	spin_lock(g_pAF_SpinLock);
	g_u4AF_INF = a_u4Position;
	spin_unlock(g_pAF_SpinLock);
	return 0;
}

static inline int setAFMacro(unsigned long a_u4Position)
{
	if (a_u4Position >= 1024)
		return -EINVAL;

	spin_lock(g_pAF_SpinLock);
	g_u4AF_MACRO = a_u4Position;
	spin_unlock(g_pAF_SpinLock);
	return 0;
}

long AW8601xAF_Ioctl(struct file *a_pstFile, unsigned int a_u4Command,
		     unsigned long a_u4Param)
{
	long i4RetValue = 0;

	if (!g_pstAF_I2Cclient || !g_pAF_Opened || !g_pAF_SpinLock)
		return -EINVAL;

	switch (a_u4Command) {
	case AFIOC_G_MOTORINFO:
		i4RetValue = getAFInfo((__user struct stAF_MotorInfo *)(a_u4Param));
		break;
	case AFIOC_T_MOVETO:
		i4RetValue = moveAF(a_u4Param);
		break;
	case AFIOC_T_SETINFPOS:
		i4RetValue = setAFInf(a_u4Param);
		break;
	case AFIOC_T_SETMACROPOS:
		i4RetValue = setAFMacro(a_u4Param);
		break;
	default:
		LOG_INF("No CMD 0x%x\n", a_u4Command);
		i4RetValue = -EPERM;
		break;
	}

	return i4RetValue;
}

int AW8601xAF_Release(struct inode *a_pstInode, struct file *a_pstFile)
{
	unsigned long pos;

	if (!g_pAF_Opened || !g_pAF_SpinLock)
		return 0;

	if (*g_pAF_Opened == 2) {
		pos = g_u4CurrPosition;
		if (pos > g_u4AF_INF && pos <= g_u4AF_MACRO) {
			while (pos >= 51) {
				if (pos > 400)
					pos -= 80;
				else if (pos > 180)
					pos -= 50;
				else
					pos -= 25;
				AW8601xAF_SetPos(pos);
				mdelay(2);
			}
		}
		AW8601xAF_SetPos(g_chip_flag == 0 ? 512 : 0);
	}

	if (*g_pAF_Opened) {
		spin_lock(g_pAF_SpinLock);
		*g_pAF_Opened = 0;
		spin_unlock(g_pAF_SpinLock);
	}

	return 0;
}

int AW8601xAF_PowerDown(struct i2c_client *pstAF_I2Cclient, int *pAF_Opened)
{
	u8 val;

	if (!pstAF_I2Cclient || !pAF_Opened)
		return -EINVAL;

	g_pstAF_I2Cclient = pstAF_I2Cclient;
	g_pAF_Opened = pAF_Opened;

	val = 0xAB;
	aw8601x_i2c_write(AW_REG_ADV_EN, &val, 1);
	val = 0x01;
	aw8601x_i2c_write(AW_REG_CONTROL, &val, 1);

	*g_pAF_Opened = 0;
	return 0;
}

int AW8601xAF_SetI2Cclient(struct i2c_client *pstAF_I2Cclient,
			   spinlock_t *pAF_SpinLock, int *pAF_Opened)
{
	if (!pstAF_I2Cclient || !pAF_SpinLock || !pAF_Opened)
		return -EINVAL;

	g_pstAF_I2Cclient = pstAF_I2Cclient;
	g_pAF_SpinLock = pAF_SpinLock;
	g_pAF_Opened = pAF_Opened;

	if (*g_pAF_Opened == 1) {
		if (aw8601x_init_drv() < 0)
			return -1;
		spin_lock(g_pAF_SpinLock);
		*g_pAF_Opened = 2;
		spin_unlock(g_pAF_SpinLock);
	}

	return 1;
}

int AW8601xAF_GetFileName(unsigned char *pFileName)
{
	if (pFileName)
		pFileName[0] = '\0';
	return 1;
}
