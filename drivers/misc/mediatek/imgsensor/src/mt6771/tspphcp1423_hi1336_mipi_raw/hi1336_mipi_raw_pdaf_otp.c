// SPDX-License-Identifier: GPL-2.0
/*
 * HI1336 PDAF & Module EEPROM verification driver for TCL NXTPAPER 11 (eternals_11)
 * Reconstructed from stock.elf disassembly (work/cam_disasm/hi1336_otp.asm).
 */

#include <linux/videodev2.h>
#include <linux/i2c.h>
#include <linux/platform_device.h>
#include <linux/delay.h>
#include <linux/cdev.h>
#include <linux/uaccess.h>
#include <linux/slab.h>
#include <linux/fs.h>
#include <linux/atomic.h>

#include "hi1336_mipi_raw_Sensor.h"

#define PFX "HI1336_pdafotp"
#define LOG_INF(format, args...) pr_debug(PFX "[%s] " format, __func__, ##args)

#define HI1336_PDAF_EEPROM_WRITE_ID	0xB0
#define HI1336_OTP_EEPROM_WRITE_ID	0xA0
#define HI1336_PDAF_DATA_SIZE		1404
#define HI1336_PDAF_PROC1_SIZE		496
#define HI1336_PDAF_PROC2_SIZE		908

static BYTE hi1336_eeprom_data[HI1336_PDAF_DATA_SIZE];
static bool get_done;
static int last_size;
static int last_offset;

static bool selective_read_eeprom(kal_uint16 addr, BYTE *data)
{
	char pu_send_cmd[2] = { (char)(addr >> 8), (char)(addr & 0xFF) };

	if (iReadRegI2C(pu_send_cmd, 2, (u8 *)data, 1,
			HI1336_PDAF_EEPROM_WRITE_ID) < 0) {
		LOG_INF("I2C read failed at 0x%04x\n", addr);
		return false;
	}
	return true;
}

static bool _read_eeprom(kal_uint16 addr, BYTE *data, kal_uint32 size)
{
	int i;
	kal_uint16 offset = addr;

	for (i = 0; i < HI1336_PDAF_PROC1_SIZE; i++) {
		if (!selective_read_eeprom(offset + i, &data[i]))
			return false;
	}

	offset = addr + 0x0400;
	for (i = 0; i < HI1336_PDAF_PROC2_SIZE; i++) {
		if (!selective_read_eeprom(offset + i,
					   &data[HI1336_PDAF_PROC1_SIZE + i]))
			return false;
	}

	get_done = true;
	last_size = size;
	last_offset = addr;
	return true;
}

bool hi1336_read_pdaf_eeprom(kal_uint16 addr, BYTE *data, kal_uint32 size)
{
	kal_uint16 start_addr = 0x0900;
	kal_uint32 req_size = HI1336_PDAF_DATA_SIZE;

	if (!data || size < req_size)
		return false;

	if (!get_done || last_size != req_size || last_offset != start_addr) {
		if (!_read_eeprom(start_addr, hi1336_eeprom_data, req_size)) {
			get_done = false;
			last_size = 0;
			last_offset = 0;
			return false;
		}
	}

	memcpy(data, hi1336_eeprom_data, req_size);
	return true;
}

static void read_hi1336_eeprom(kal_uint16 addr, BYTE *data, int size)
{
	int remain = size;
	int offset = 0;
	char pu_send_cmd[2];

	while (remain > 0) {
		int chunk = (remain > 255) ? 255 : remain;
		kal_uint16 cur_addr = addr + offset;

		pu_send_cmd[0] = (char)((cur_addr >> 8) & 0xFF);
		pu_send_cmd[1] = (char)(cur_addr & 0xFF);

		if (iReadRegI2C(pu_send_cmd, 2, (u8 *)(data + offset),
				chunk, HI1336_OTP_EEPROM_WRITE_ID) < 0) {
			LOG_INF("read_hi1336_eeprom I2C failed at 0x%04x\n",
				cur_addr);
			return;
		}
		offset += chunk;
		remain -= chunk;
	}
}

bool check_hi1336_otp(void)
{
	BYTE *buf;
	int i, sum, sum2;
	unsigned int result = 0;

	/* 1. Module Info: 0x0000, 11 bytes */
	buf = kzalloc(11, GFP_KERNEL);
	if (!buf)
		return false;
	read_hi1336_eeprom(0x0000, buf, 11);
	if (buf[0] == 1) {
		sum = 0;
		for (i = 1; i < 10; i++)
			sum += buf[i];
		if ((sum % 256) == buf[10]) {
			if (buf[1] == 0x48 && buf[5] == 0x21 &&
			    buf[6] == 0xE4 && buf[7] == 0x13)
				result |= 0x07;
			else
				result |= 0x05;
		} else {
			result |= 0x01;
		}
	}
	kfree(buf);

	/* 2. AWB Info: 0x000B, 19 bytes */
	buf = kzalloc(19, GFP_KERNEL);
	if (!buf)
		return false;
	read_hi1336_eeprom(0x000B, buf, 19);
	if (buf[0] == 1) {
		sum = 0;
		for (i = 1; i < 18; i++)
			sum += buf[i];
		if ((sum % 256) == buf[18])
			result |= 0x18;
		else
			result |= 0x08;
	}
	kfree(buf);

	/* 3. LSC Info: 0x0B05 (2821), 1870 bytes */
	buf = kzalloc(1870, GFP_KERNEL);
	if (!buf)
		return false;
	read_hi1336_eeprom(0x0B05, buf, 1870);
	if (buf[0] == 1) {
		sum = 0;
		for (i = 1; i < 1869; i++)
			sum += buf[i];
		if ((sum % 256) == buf[1869])
			result |= 0x60;
		else
			result |= 0x20;
	}
	kfree(buf);

	/* 4. AF Info: 0x0708 (1800), 25 bytes */
	buf = kzalloc(25, GFP_KERNEL);
	if (!buf)
		return false;
	read_hi1336_eeprom(0x0708, buf, 25);
	if (buf[0] == 1) {
		sum = 0;
		for (i = 1; i < 24; i++)
			sum += buf[i];
		if ((sum % 256) == buf[24])
			result |= 0x180;
		else
			result |= 0x80;
	}
	kfree(buf);

	/* 5. PDAF Info: 0x1253 (4691), 1503 bytes */
	buf = kzalloc(1503, GFP_KERNEL);
	if (!buf)
		return false;
	read_hi1336_eeprom(0x1253, buf, 1503);
	if (buf[0] == 1) {
		sum = 0;
		for (i = 1; i < 497; i++)
			sum += buf[i];
		sum2 = 0;
		for (i = 497; i < 1501; i++)
			sum2 += buf[i];
		if ((sum % 256) == buf[1501] && (sum2 % 256) == buf[1502])
			result |= 0x600;
		else
			result |= 0x200;
	}
	kfree(buf);

	if (result == 0x7FF)
		return true;

	LOG_INF("hi1336 otp check result=0x%x\n", result);
	return false;
}
