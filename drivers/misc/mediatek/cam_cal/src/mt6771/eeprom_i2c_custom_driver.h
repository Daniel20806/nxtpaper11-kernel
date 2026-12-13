/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __EEPROM_I2C_CUSTOM_DRIVER_H
#define __EEPROM_I2C_CUSTOM_DRIVER_H
#include <linux/i2c.h>

unsigned int Custom_read_region(struct i2c_client *client,
				unsigned int addr,
				unsigned char *data,
				unsigned int size);

#ifdef ETERNALS_MAIN_GC08A3_MIPI_RAW
extern unsigned int main_gc08a3_read_region(struct i2c_client *client,
					    unsigned int addr,
					    unsigned char *data,
					    unsigned int size);
#endif

#ifdef ETERNALS_SUB_GC08A3_MIPI_RAW
extern unsigned int sub_gc08a3_read_region(struct i2c_client *client,
					   unsigned int addr,
					   unsigned char *data,
					   unsigned int size);
#endif

#endif
