/* SPDX-License-Identifier: GPL-2.0 */
#include <linux/kernel.h>
#include "cam_cal_list.h"
#include "eeprom_i2c_common_driver.h"
#include "eeprom_i2c_custom_driver.h"
#include "kd_imgsensor.h"

struct stCAM_CAL_LIST_STRUCT g_camCalList[] = {
#ifdef ETERNALS_MAIN_GC08A3_MIPI_RAW
	{ETERNALS_MAIN_GC08A3_SENSOR_ID, 0xA0, main_gc08a3_read_region},
#endif
#ifdef ETERNALS_SUB_GC08A3_MIPI_RAW
	{ETERNALS_SUB_GC08A3_SENSOR_ID, 0xA0, sub_gc08a3_read_region},
#endif
	{TSPPHCP1423_HI1336_SENSOR_ID, 0xB0, Common_read_region},
	/* Below is common sensor */
	{IMX519_SENSOR_ID, 0xA0, Common_read_region},
	{S5K2T7SP_SENSOR_ID, 0xA4, Common_read_region},
	{IMX338_SENSOR_ID, 0xA0, Common_read_region},
	{S5K4E6_SENSOR_ID, 0xA8, Common_read_region},
	{IMX386_SENSOR_ID, 0xA0, Common_read_region},
	{S5K3M3_SENSOR_ID, 0xA0, Common_read_region},
	{S5K2L7_SENSOR_ID, 0xA0, Common_read_region},
	{IMX398_SENSOR_ID, 0xA0, Common_read_region},
	{IMX350_SENSOR_ID, 0xA0, Common_read_region},
	{IMX318_SENSOR_ID, 0xA0, Common_read_region},
	{IMX386_MONO_SENSOR_ID, 0xA0, Common_read_region},
	{S5K2P7_SENSOR_ID, 0xA0, Common_read_region},
	/* ADD before this line */
	{0, 0, 0} /* end of list */
};

unsigned int cam_cal_get_sensor_list(
	struct stCAM_CAL_LIST_STRUCT **ppCamcalList)
{
	if (ppCamcalList == NULL)
		return 1;

	*ppCamcalList = &g_camCalList[0];
	return 0;
}
