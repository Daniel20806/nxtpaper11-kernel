/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __AW87XXX_H__
#define __AW87XXX_H__

#include <sound/soc.h>

#define AW87XXX_DRIVER_VERSION		"v2.8.0-eternals11"
#define AW87XXX_ACF_BIN_NAME		"aw87xxx_acf.bin"
#define AW87XXX_ACF_FILE_ID		0x0a15f908U
#define AW87XXX_ACF_HDR_VER_0_0_0_1	0x00000001U

#define AW87XXX_REG_CHIPID		0x00
#define AW87XXX_REG_SYSCTRL		0x01
#define AW87XXX_REG_DELAY		0xfe
#define AW87559_CHIPID			0x59

#define AW87XXX_DDE_DATA_TYPE_REG	4
#define AW87XXX_DDE_DATA_TYPE_MON	10

#define AW87XXX_MAX_PROFILES		12
#define AW87XXX_MAX_DEV_NUM		8

/* ACF v0.0.0.1 profile IDs verified against stock.elf @ 0xffffff8009591c78 */
enum aw87xxx_acf_prof_id {
	AW_ACF_PROF_MUSIC = 0,
	AW_ACF_PROF_VOICE = 1,
	AW_ACF_PROF_VOIP = 2,
	AW_ACF_PROF_RINGTONE = 3,
	AW_ACF_PROF_RINGTONE_HS = 4,
	AW_ACF_PROF_LOWPOWER = 5,
	AW_ACF_PROF_BYPASS = 6,
	AW_ACF_PROF_MMI = 7,
	AW_ACF_PROF_FM = 8,
	AW_ACF_PROF_NOTIFICATION = 9,
	AW_ACF_PROF_RECEIVER = 10,
	AW_ACF_PROF_OFF = 11,
	AW_ACF_PROF_MAX = 12,
};

#if IS_ENABLED(CONFIG_SND_SOC_AW87XXX)
int aw87xxx_add_codec_controls(void *codec);
#else
static inline int aw87xxx_add_codec_controls(void *codec)
{
	return 0;
}
#endif

#endif /* __AW87XXX_H__ */
