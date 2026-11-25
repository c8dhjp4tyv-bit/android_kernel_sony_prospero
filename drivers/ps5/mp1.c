// SPDX-License-Identifier: GPL-2.0-only

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/atomic.h>
#include <linux/module.h>
#include <linux/miscdevice.h>
#include <linux/mutex.h>
#include <linux/delay.h>
#include <linux/smp.h>
#include <linux/uaccess.h>
#include <linux/ps5.h>
#include <asm/amd/node.h>

#define MP1_IOC_MAGIC		'M'

#define MP1_BOOST_ENTER		_IO(MP1_IOC_MAGIC, 1)
#define MP1_BOOST_EXIT		_IO(MP1_IOC_MAGIC, 2)

/*
 * Read-only SMU queries, PS5 Pro with the Viola GPU firmware only.  arg is
 * passed to the SMU, val receives its reply.
 */
struct mp1_query {
	__u32 arg;
	__u32 val;
};

#define MP1_GET_SMU_VERSION		_IOWR(MP1_IOC_MAGIC, 3, struct mp1_query)
#define MP1_QUERY_CORE_PSTATE		_IOWR(MP1_IOC_MAGIC, 4, struct mp1_query)
#define MP1_QUERY_ACTIVE_WGP		_IOWR(MP1_IOC_MAGIC, 6, struct mp1_query)
#define MP1_GET_GFX_FREQ		_IOWR(MP1_IOC_MAGIC, 7, struct mp1_query)
#define MP1_QUERY_VDDCR_SOC_CLOCK	_IOWR(MP1_IOC_MAGIC, 8, struct mp1_query)
/* Read gfx clock and temperature from hwmon. */

#define CPU_MHZ_MIN		3200
#define CPU_MHZ_MAX		3500

#define GPU_MHZ_MIN		2000
#define GPU_MHZ_MAX		2230

#define MSR_ACCESS_DIS		BIT_ULL(62)

#define MSR_DPM_CFG		0xC0011074
#define MSR_DPM_WAC_ACC_INDEX	0xC0011076
#define MSR_DPM_WAC_DATA	0xC0011077

#define MP1_C2PMSG_56		0x3b109e0
#define MP1_C2PMSG_57		0x3b109e4
#define MP1_C2PMSG_58		0x3b109e8
#define MP1_C2PMSG_59		0x3b109ec
#define MP1_C2PMSG_66		0x3b10a08
#define MP1_C2PMSG_72		0x3b10a20
#define MP1_C2PMSG_81		0x3b10a44
#define MP1_C2PMSG_82		0x3b10a48
#define MP1_C2PMSG_90		0x3b10a68
#define MP1_C2PMSG_96		0x3b10a80
#define MP1_C2PMSG_98		0x3b10a88

#define PPSMC_MSG_GetSmuVersion				0x02
#define PPSMC_MSG_RequestCorePstate			0x0B
#define PPSMC_MSG_QueryCorePstate			0x0C
#define PPSMC_MSG_RequestGfxclk				0x0E
#define PPSMC_MSG_QueryGfxclk				0x0F
#define PPSMC_MSG_QueryVddcrSocClock			0x11
#define PPSMC_MSG_ConfigureS3PwrOffRegisterAddressHigh	0x16
#define PPSMC_MSG_ConfigureS3PwrOffRegisterAddressLow	0x17
#define PPSMC_MSG_RequestActiveWgp			0x18
#define PPSMC_MSG_QueryActiveWgp			0x1E
#define PPSMC_MSG_UniversalModeEntry			0x22
#define PPSMC_MSG_UniversalModeExit			0x23
#define PPSMC_MSG_SleepEntry				0x24
#define PPSMC_MSG_GfxCacWeightOperation			0x2F
#define PPSMC_MSG_L3CacWeightOperation			0x30
#define PPSMC_MSG_GetGfxFrequency			0x37

/* PS5 Pro (Viola A0).  The SMU reports 0x1e == 30 active WGPs (60 CUs). */
#define PS5PRO_ACTIVE_WGP_COUNT				0x1e

struct mp1_msg {
	u32 arg;
	u32 resp;
	u32 resp_val;
	u32 extra_arg;
	u32 extra;
};

struct bapm_param_set {
	u64 dpm_wac[21];
	u32 l3_cacw[80];
	u32 gfx_cacw[88];
	u64 gfx_cacw_len;
	u32 bapm_param[176][2];
};

static const struct bapm_param_set bapm_param_set_1 = {
	.dpm_wac = {
		0x0000bca79c8d0000, 0x0097000000000000, 0x007f0000000000ad,
		0x00930000c700bb00, 0x000000e0cad5ee00, 0x0000c60099ca00d1,
		0x00bab80000d8ff00, 0x000000000000a689, 0x0000b59d007300b1,
		0x0000009600ad0000, 0x00a000b1f8000000, 0x00000000d400b200,
		0x00a5000000980000, 0x0000969f00b49a00, 0xa48761a100b30000,
		0x8500869500008f00, 0x7a009700008400a1, 0x00000000a90031ac,
		0x00b7bd00a10000b5, 0xb000b2c8c3b1a500, 0xa600000000000000
	},
	.l3_cacw = {
		[71] = 0x3ff80000
	},
	.gfx_cacw = {
		[0]  = 0x17, 0x0, 0xa1,
		[5]  = 0x3f0000,
		[14] = 0x1c80000,
		[19] = 0x22, 0x12,
		[23] = 0x7019d, 0x28001e,
		[28] = 0x35, 0x15d, 0x1ab, 0x7f0000,
		[35] = 0xc4,
		[49] = 0x310000,
		[54] = 0x76
	},
	.gfx_cacw_len = 64,
	.bapm_param = {
		{1, 0x3d14a6f2}, {1, 0x00000000}, {1, 0x3ed4eb53}, {1, 0x3e16ae78},
		{1, 0xbe4d4746}, {1, 0x3f34470b}, {1, 0x37178941}, {1, 0x3f726e59},
		{1, 0x3f3ebeef}, {1, 0x00000000}, {1, 0x3f8e9ad0}, {1, 0xbc2c0ab6},
		{1, 0x3d1582c2}, {1, 0x35937309}, {1, 0x3f0f45c5}, {1, 0x3ee17477},
		{1, 0x00000000}, {1, 0x3f8e9ad0}, {1, 0xbc2c0ab6}, {1, 0x3d1582c2},
		{1, 0x387ba882}, {1, 0x40b1089a}, {1, 0x41751b15}, {1, 0x4287d1bc},
		{1, 0x3fb89949}, {1, 0x411eefdf}, {1, 0xbc816b59}, {1, 0x3d41513a},
		[49] =
		{1, 0x41751b15}, {1, 0x4287d1bc}, {1, 0x3fb89949}, {1, 0x412d973c},
		{1, 0xbc816b59}, {1, 0x3d41513a}, {1, 0x3e0654c8}, {1, 0xbe27b465},
		{1, 0x3f2d3daa}, {1, 0x41751b15}, {1, 0x4287d1bc}, {1, 0x3fb89949},
		{1, 0x4061d4cc}, {1, 0xbc816b59}, {1, 0x3d41513a}, {1, 0x3e97c980},
		{1, 0xbf1d9856}, {1, 0x3f828e45}, {1, 0x41751b15}, {1, 0x4287d1bc},
		{1, 0x3fb89949}, {1, 0x409c4b3c}, {1, 0xbc816b59}, {1, 0x3d41513a},
		{1, 0x3e7a6107}, {1, 0xbeedd766}, {1, 0x3f67aa70}, {1, 0x41751b15},
		{1, 0x4287d1bc}, {1, 0x3fb89949}, {1, 0x40ccf558}, {1, 0xbc816b59},
		{1, 0x3d41513a}, {1, 0x3e600a8a}, {1, 0xbecbe79c}, {1, 0x3f5b627c},
		{1, 0x41751b15}, {1, 0x4287d1bc}, {1, 0x3fb89949}, {1, 0x41050555},
		{1, 0xbc816b59}, {1, 0x3d41513a}, {1, 0x3e379205}, {1, 0xbe94367e},
		{1, 0x3f46233f}, {1, 0x3f726e59}, {1, 0x3f3ebeef}, {1, 0x00000000},
		{1, 0x3f8e9ad0}, {1, 0xbc2c0ab6}, {1, 0x3d1582c2}, {1, 0x3d14a6f2},
		{1, 0x00000000}, {1, 0x3ed4eb53}, {1, 0x3f726e59}, {1, 0x3f3ebeef},
		{1, 0x00000000}, {1, 0x3f8e9ad0}, {1, 0xbc2c0ab6}, {1, 0x3d1582c2},
		{1, 0x3d14a6f2}, {1, 0x00000000}, {1, 0x3ed4eb53}, {1, 0x3f726e59},
		{1, 0x3f3ebeef}, {1, 0x00000000}, {1, 0x3f8e9ad0}, {1, 0xbc2c0ab6},
		{1, 0x3d1582c2}, {1, 0x3d14a6f2}, {1, 0x00000000}, {1, 0x3ed4eb53},
		{1, 0x3f726e59}, {1, 0x3f3ebeef}, {1, 0x00000000}, {1, 0x3f8e9ad0},
		{1, 0xbc2c0ab6}, {1, 0x3d1582c2}, {1, 0x3d14a6f2}, {1, 0x00000000},
		{1, 0x3ed4eb53}, {1, 0x3f726e59}, {1, 0x3f3ebeef}, {1, 0x00000000},
		{1, 0x3f8e9ad0}, {1, 0xbc2c0ab6}, {1, 0x3d1582c2}, {1, 0x3d14a6f2},
		{1, 0x00000000}, {1, 0x3ed4eb53}, {1, 0x3f0f45c5}, {1, 0x3ee17477},
		{1, 0x00000000}, {1, 0x3f8e9ad0}, {1, 0xbc2c0ab6}, {1, 0x3d1582c2},
		{1, 0x3f0f45c5}, {1, 0x3ee17477}, {1, 0x00000000}, {1, 0x3f8e9ad0},
		{1, 0xbc2c0ab6}, {1, 0x3d1582c2}, {1, 0x3f0f45c5}, {1, 0x3ee17477},
		{1, 0x00000000}, {1, 0x3f8e9ad0}, {1, 0xbc2c0ab6}, {1, 0x3d1582c2},
		{1, 0x3f0f45c5}, {1, 0x3ee17477}, {1, 0x00000000}, {1, 0x3f8e9ad0},
		{1, 0xbc2c0ab6}, {1, 0x3d1582c2}, {1, 0x3f0f45c5}, {1, 0x3ee17477},
		{1, 0x00000000}, {1, 0x3f8e9ad0}, {1, 0xbc2c0ab6}, {1, 0x3d1582c2},
		{1, 0x3c437be5}, {1, 0x00000000}, {1, 0x00000000}, {1, 0x00000000},
		{1, 0x00000000}, {1, 0x00000000}, {1, 0x00000000}
	}
};

static const struct bapm_param_set bapm_param_set_2 = {
	.dpm_wac = {
		0x0000c3adb08d0000, 0x00a800008d000000, 0xa000008e000000a6,
		0x00000000c900a500, 0xc8d000d3b8daea00, 0x0000d000a3d200dc,
		0x00bfc80000c6f100, 0x00fe00000000ad00, 0x0000abb300000000,
		0x00008600000000cf, 0x00ae0095ff000000, 0x000000000000ac00,
		0x00b00000008500ad, 0x0098849600b18000, 0xa2a38bac00b00000,
		0x97007479000092ab, 0x0095a30000008f00, 0x000000b5000000a0,
		0x0000c200a80000bd, 0x0000bcc1c4b2a300, 0xa700000000000000
	},
	.l3_cacw = {
		[71] = 0x3ff80000,
	},
	.gfx_cacw = {
		[2] = 0xefa,
		[6] = 0x7bf,
		[12] = 0x14d10000,
		[14] = 0x287b0000,
		[20] = 0x2f2,
		[22] = 0x1085ffff, 0xcd80e51, 0x4b86145a,
		[27] = 0x15a7,
		[29] = 0x13c2, 0x2d02,
		[34] = 0x78ad0000, 0x2ea0,
		[54] = 0x257d, 0x8c8,
		[58] = 0x799e,
		[63] = 0x152,
	},
	.gfx_cacw_len = 64,
	.bapm_param = {
		{1, 0xbc22f028}, {1, 0x3e113314}, {1, 0xbe8d0750}, {1, 0x3e16ae78},
		{1, 0xbe4d4746}, {1, 0x3f34470b}, {1, 0x3704564c}, {1, 0x3f516a34},
		{1, 0x3f3fdd1c}, {1, 0x3f74f5de}, {1, 0x3dec9763}, {1, 0xbc2c0ab6},
		{1, 0x3d1582c2}, {1, 0x367468e6}, {1, 0x3f059935}, {1, 0x3ef4cd95},
		{1, 0x3f74f5de}, {1, 0x3d524dae}, {1, 0xbc2c0ab6}, {1, 0x3d1582c2},
		{1, 0x357db71b}, {1, 0x40b1089a}, {1, 0x41751b15}, {1, 0x4287d1bc},
		{1, 0x3fb89949}, {1, 0x411eefdf}, {1, 0xbc816b59}, {1, 0x3d41513a},
		[49] =
		{1, 0x41751b15}, {1, 0x4287d1bc}, {1, 0x3fb89949}, {1, 0x412d973c},
		{1, 0xbc816b59}, {1, 0x3d41513a}, {1, 0x3e0654c8}, {1, 0xbe27b465},
		{1, 0x3f2d3daa}, {1, 0x41751b15}, {1, 0x4287d1bc}, {1, 0x3fb89949},
		{1, 0x4061d4cc}, {1, 0xbc816b59}, {1, 0x3d41513a}, {1, 0x3e97c980},
		{1, 0xbf1d9856}, {1, 0x3f828e45}, {1, 0x41751b15}, {1, 0x4287d1bc},
		{1, 0x3fb89949}, {1, 0x409c4b3c}, {1, 0xbc816b59}, {1, 0x3d41513a},
		{1, 0x3e7a6107}, {1, 0xbeedd766}, {1, 0x3f67aa70}, {1, 0x41751b15},
		{1, 0x4287d1bc}, {1, 0x3fb89949}, {1, 0x40ccf558}, {1, 0xbc816b59},
		{1, 0x3d41513a}, {1, 0x3e600a8a}, {1, 0xbecbe79c}, {1, 0x3f5b627c},
		{1, 0x41751b15}, {1, 0x4287d1bc}, {1, 0x3fb89949}, {1, 0x41050555},
		{1, 0xbc816b59}, {1, 0x3d41513a}, {1, 0x3e379205}, {1, 0xbe94367e},
		{1, 0x3f46233f}, {1, 0x3f96c5af}, {1, 0x3eb99add}, {1, 0x3f85bb54},
		{1, 0x3e6a30f6}, {1, 0xbc2c0ab6}, {1, 0x3d1582c2}, {1, 0xbbda394d},
		{1, 0x3dff4eb1}, {1, 0xbe8b186c}, {1, 0x3f8fbf3f}, {1, 0x3ee87500},
		{1, 0x3f7c5aff}, {1, 0x3e92470e}, {1, 0xbc2c0ab6}, {1, 0x3d1582c2},
		{1, 0x396640ab}, {1, 0x3dad4b04}, {1, 0xbe6283c5}, {1, 0x3f8051ba},
		{1, 0x3f13f766}, {1, 0x3f87a42b}, {1, 0x3e52acf5}, {1, 0xbc2c0ab6},
		{1, 0x3d1582c2}, {1, 0xbbd8e837}, {1, 0x3e005ec6}, {1, 0xbe8c6197},
		{1, 0x3f61d86e}, {1, 0x3f276f79}, {1, 0x3f7b0bf0}, {1, 0x3e25ca59},
		{1, 0xbc2c0ab6}, {1, 0x3d1582c2}, {1, 0xbbc01a0e}, {1, 0x3dfb13b3},
		{1, 0xbe84dd83}, {1, 0x3fa32142}, {1, 0x3ea341fd}, {1, 0x3f85d724},
		{1, 0x3e8c3c1d}, {1, 0xbc2c0ab6}, {1, 0x3d1582c2}, {1, 0xbaa01624},
		{1, 0x3dbebfaf}, {1, 0xbe6f57f4}, {1, 0x3f43c147}, {1, 0x3e70fae5},
		{1, 0x3f85bb54}, {1, 0x3dd02b85}, {1, 0xbc2c0ab6}, {1, 0x3d1582c2},
		{1, 0x3f364cb6}, {1, 0x3e936695}, {1, 0x3f7c5aff}, {1, 0x3e020645},
		{1, 0xbc2c0ab6}, {1, 0x3d1582c2}, {1, 0x3f226119}, {1, 0x3ebb3dcd},
		{1, 0x3f87a42b}, {1, 0x3dbb4468}, {1, 0xbc2c0ab6}, {1, 0x3d1582c2},
		{1, 0x3f1302b3}, {1, 0x3ed9fa9b}, {1, 0x3f7b0bf0}, {1, 0x3d935e88},
		{1, 0xbc2c0ab6}, {1, 0x3d1582c2}, {1, 0x3f4cc495}, {1, 0x3e4cedab},
		{1, 0x3f85d724}, {1, 0x3df94e6d}, {1, 0xbc2c0ab6}, {1, 0x3d1582c2},
		{1, 0x3c437be5}, {1, 0x3f3de47f}, {1, 0x3f40c129}, {1, 0x3f3cc9e7},
		{1, 0x3f41350f}, {1, 0x3f3dcec6}, {1, 0x3f3e1c51}
	}
};

static const struct bapm_param_set bapm_param_set_3 = {
	.dpm_wac = {
		0x0000c3adb08d0000, 0x00a800008d000000, 0xa000008e000000a6, 0x00000000c900a500,
		0xc8d000d3b8daea00, 0x0000d000a3d200dc, 0x00bfc80000c6f100, 0x00fe00000000ad00,
		0x0000abb300000000, 0x00008600000000cf, 0x00ae0095ff000000, 0x000000000000ac00,
		0x00b00000008500ad, 0x0098849600b18000, 0xa2a38bac00b00000, 0x97007479000092ab,
		0x0095a30000008f00, 0x000000b5000000a0, 0x0000c200a80000bd, 0x0000bcc1c4b2a300,
		0xa700000000000000,
	},
	.l3_cacw = {
		[71] = 0x3ff80000,
	},
	.gfx_cacw = {
		[0] = 0x00000a3d,
		[1] = 0x12b20000,
		[2] = 0x0000087c,
		[5] = 0x0000144d,
		[6] = 0x0000000a,
		[7] = 0x0000021b,
		[14] = 0x324b0730,
		[16] = 0x06890000,
		[17] = 0x000071c8,
		[19] = 0x00000605,
		[20] = 0x10eb0000,
		[21] = 0x00001611,
		[22] = 0x0000e0e9,
		[23] = 0x031885dc,
		[24] = 0x09f80000,
		[27] = 0x107e247d,
		[28] = 0x1ae90000,
		[30] = 0x59fb0000,
		[33] = 0x000014bb,
		[54] = 0x000000b4,
		[60] = 0x0000f3f3,
		[63] = 0x000002e8,
		[64] = 0x000031f3,
		[66] = 0x070c0000,
		[71] = 0x00000948,
		[72] = 0x06fb0000,
		[76] = 0x14190000,
		[78] = 0x0000ffff,
		[81] = 0x000061cb,
		[82] = 0x0d40a81c,
		[83] = 0x000032b4,
		[84] = 0x000009ba,
	},
	.gfx_cacw_len = 88,
	.bapm_param = {
		[0] = {1, 0x3d02a964},
		[1] = {1, 0xbe67f8b7},
		[2] = {1, 0x3f31acd4},
		[3] = {1, 0x3e00d57b},
		[4] = {1, 0xbdeff796},
		[5] = {1, 0x3f15666a},
		[6] = {1, 0x3704564d},
		[7] = {1, 0x3ecc6361},
		[8] = {1, 0x3f487a30},
		[9] = {1, 0x40080000},
		[10] = {1, 0x3cd4cccd},
		[11] = {1, 0xbc2c0ab6},
		[12] = {1, 0x3d1582c2},
		[13] = {1, 0x367468e6},
		[14] = {1, 0x3eacdf35},
		[15] = {1, 0x3f299066},
		[16] = {1, 0x40080000},
		[17] = {1, 0x3cd4cccd},
		[18] = {1, 0xbc2c0ab6},
		[19] = {1, 0x3d1582c2},
		[20] = {1, 0x3590f484},
		[21] = {1, 0x40cacccd},
		[22] = {1, 0x41bf039f},
		[23] = {1, 0x424f7a04},
		[24] = {1, 0x3fbb5fce},
		[25] = {1, 0x4143200f},
		[26] = {1, 0xbc816b59},
		[27] = {1, 0x3d41513a},
		[49] = {1, 0x41be52e7},
		[50] = {1, 0x42500b5a},
		[51] = {1, 0x3fc8e425},
		[52] = {1, 0x413325da},
		[53] = {1, 0xbc816b59},
		[54] = {1, 0x3d41513a},
		[55] = {1, 0x3e1d8684},
		[56] = {1, 0xbe7eb875},
		[57] = {1, 0x3f3c6e05},
		[58] = {1, 0x41bd74c7},
		[59] = {1, 0x424f4b48},
		[60] = {1, 0x3fdb3746},
		[61] = {1, 0x40cb9d32},
		[62] = {1, 0xbc816b59},
		[63] = {1, 0x3d41513a},
		[64] = {1, 0x3e6ed012},
		[65] = {1, 0xbf0a9203},
		[66] = {1, 0x3f859638},
		[67] = {1, 0x41c55b1f},
		[68] = {1, 0x42498aed},
		[69] = {1, 0x3fd1f78b},
		[70] = {1, 0x40d31d5a},
		[71] = {1, 0xbc816b59},
		[72] = {1, 0x3d41513a},
		[73] = {1, 0x3e571591},
		[74] = {1, 0xbee541d9},
		[75] = {1, 0x3f753817},
		[76] = {1, 0x41c2be4f},
		[77] = {1, 0x424a50fa},
		[78] = {1, 0x3fe6818a},
		[79] = {1, 0x4064ccb7},
		[80] = {1, 0xbc816b59},
		[81] = {1, 0x3d41513a},
		[82] = {1, 0x3e77f83b},
		[83] = {1, 0xbf096eaf},
		[84] = {1, 0x3f84ffd3},
		[85] = {1, 0x41c87143},
		[86] = {1, 0x42472e15},
		[87] = {1, 0x3ffd116c},
		[88] = {1, 0x404962b5},
		[89] = {1, 0xbc816b59},
		[90] = {1, 0x3d41513a},
		[91] = {1, 0x3e7ee56c},
		[92] = {1, 0xbf118b19},
		[93] = {1, 0x3f8952db},
		[94] = {1, 0x3ed10cb3},
		[95] = {1, 0x3f4a9024},
		[96] = {1, 0x3fef0000},
		[97] = {1, 0x3d373333},
		[98] = {1, 0xbc2c0ab6},
		[99] = {1, 0x3d1582c2},
		[100] = {1, 0x3c0cc881},
		[101] = {1, 0xbc1b08a8},
		[102] = {1, 0x3c5a02ba},
		[103] = {1, 0x3ed0d11f},
		[104] = {1, 0x3f464ac2},
		[105] = {1, 0x3fd90000},
		[106] = {1, 0x3d8f3333},
		[107] = {1, 0xbc2c0ab6},
		[108] = {1, 0x3d1582c2},
		[109] = {1, 0x3bd08045},
		[110] = {1, 0x3c833aea},
		[111] = {1, 0xbd913696},
		[112] = {1, 0x3ed9cf98},
		[113] = {1, 0x3f45eeef},
		[114] = {1, 0x3fa40000},
		[115] = {1, 0x3e026667},
		[116] = {1, 0xbc2c0ab6},
		[117] = {1, 0x3d1582c2},
		[118] = {1, 0xbc190a68},
		[119] = {1, 0x3e1994ba},
		[120] = {1, 0xbee36dbf},
		[121] = {1, 0x3edb1c78},
		[122] = {1, 0x3f480316},
		[123] = {1, 0x3fa90000},
		[124] = {1, 0x3e366667},
		[125] = {1, 0xbc2c0ab6},
		[126] = {1, 0x3d1582c2},
		[127] = {1, 0xbc1eb10c},
		[128] = {1, 0x3e0d688d},
		[129] = {1, 0xbec110c5},
		[130] = {1, 0x3ee4c914},
		[131] = {1, 0x3f4202b9},
		[132] = {1, 0x3fad0000},
		[133] = {1, 0x3e340000},
		[134] = {1, 0xbc2c0ab6},
		[135] = {1, 0x3d1582c2},
		[136] = {1, 0x3c05940f},
		[137] = {1, 0xbccee655},
		[138] = {1, 0x3de33763},
		[139] = {1, 0x3eae4589},
		[140] = {1, 0x3f28dd3b},
		[141] = {1, 0x3fef0000},
		[142] = {1, 0x3d373333},
		[143] = {1, 0xbc2c0ab6},
		[144] = {1, 0x3d1582c2},
		[145] = {1, 0x3eb099c9},
		[146] = {1, 0x3f27b31b},
		[147] = {1, 0x3fd90000},
		[148] = {1, 0x3d8f3333},
		[149] = {1, 0xbc2c0ab6},
		[150] = {1, 0x3d1582c2},
		[151] = {1, 0x3eb5b907},
		[152] = {1, 0x3f25237c},
		[153] = {1, 0x3fa40000},
		[154] = {1, 0x3e026667},
		[155] = {1, 0xbc2c0ab6},
		[156] = {1, 0x3d1582c2},
		[157] = {1, 0x3eb53237},
		[158] = {1, 0x3f2566e5},
		[159] = {1, 0x3fa90000},
		[160] = {1, 0x3e366667},
		[161] = {1, 0xbc2c0ab6},
		[162] = {1, 0x3d1582c2},
		[163] = {1, 0x3ebde91f},
		[164] = {1, 0x3f210b70},
		[165] = {1, 0x3fad0000},
		[166] = {1, 0x3e340000},
		[167] = {1, 0xbc2c0ab6},
		[168] = {1, 0x3d1582c2},
		[169] = {1, 0x3c4f22b3},
		[170] = {1, 0xbd005db5},
		[171] = {1, 0x3f34d0c9},
		[172] = {1, 0x3f47596b},
		[173] = {1, 0x3f8c6fa6},
		[174] = {1, 0x3f78ef53},
		[175] = {1, 0x3efd5d82},
	}
};

static u32 pcirc_smn_read(u32 reg)
{
	u32 val = 0;
	if (amd_smn_read(0, reg, &val))
		pr_err_ratelimited("smn read %#x failed\n", reg);
	return val;
}

static void pcirc_smn_write(u32 reg, u32 val)
{
	if (amd_smn_write(0, reg, val))
		pr_err_ratelimited("smn write %#x failed\n", reg);
}

/* init, amdgpu, gpufreq, sleep and ioctls all send: one at a time. */
static DEFINE_MUTEX(mp1_mbox_mutex);
#define MP1_LOCK_POLLS	200000	/* 2 s at 10 us */

/*
 * Sleep entry sends with IRQs off (icc_power_suspend): poll for the lock
 * there instead of sleeping, and send anyway after 2 s. NULL if not taken.
 */
static struct mutex *mp1_mbox_lock(void)
{
	int i;

	if (!irqs_disabled()) {
		mutex_lock(&mp1_mbox_mutex);
		return &mp1_mbox_mutex;
	}
	for (i = 0; i < MP1_LOCK_POLLS; i++) {
		if (mutex_trylock(&mp1_mbox_mutex))
			return &mp1_mbox_mutex;
		udelay(10);
	}
	return NULL;
}

DEFINE_FREE(mp1_mbox_unlock, struct mutex *, if (_T) mutex_unlock(_T))

static int mp1fw_waitmsg(u32 reg, u8 msgid)
{
        int timeout = 0;

        while (!pcirc_smn_read(reg)) {
                udelay(10);
                if (++timeout == 200000) {
                        return 1;
                }
        }

        if (timeout >= 10000) {
                pr_err("[MP1] wait %d msec (msgid=0x%X)\n", timeout / 100, msgid);
                return 0;
        }

        return 0;
}

static int mp1fw_sendmsg(struct mp1_msg *msg, u8 msgid)
{
	struct mutex *lock __free(mp1_mbox_unlock) = mp1_mbox_lock();

	if (mp1fw_waitmsg(MP1_C2PMSG_90, msgid)) {
		pr_err("[MP1ERROR] : %s: Error : busy msgid=0x%X, arg=0x%08X\n", __func__, msgid, msg->arg);
		return -EBUSY;
	}

	pcirc_smn_write(MP1_C2PMSG_90, 0);
	pcirc_smn_write(MP1_C2PMSG_82, msg->arg);
	if (msg->extra == 1)
		pcirc_smn_write(MP1_C2PMSG_81, msg->extra_arg);
	pcirc_smn_write(MP1_C2PMSG_66, msgid);

	if (mp1fw_waitmsg(MP1_C2PMSG_90, msgid)) {
		pr_err("[MP1ERROR] : %s: Error : retry over msgid=0x%X, arg=0x%08X\n", __func__, msgid, msg->arg);
		return -EBUSY;
	}

	u32 resp = pcirc_smn_read(MP1_C2PMSG_90);
	u32 resp_val = pcirc_smn_read(MP1_C2PMSG_82);
	if (resp != 1) {
		pr_err("[MP1ERROR] : %s: invalid response msgid=0x%X, resp=0x%08X\n", __func__, msgid, resp);
		return -EINVAL;
	}

	msg->resp = resp;
	msg->resp_val = resp_val;

	return 0;
}

static int mp1fw_test_sendmsg(struct mp1_msg *msg, uint8_t msgid)
{
	guard(mutex)(&mp1_mbox_mutex);

	if (mp1fw_waitmsg(MP1_C2PMSG_96, msgid)) {
		printk("[MP1ERROR] : %s: Error : busy msgid=0x%X, arg=0x%08X\n", __func__, msgid, msg->arg);
		return -EBUSY;
	}
	pcirc_smn_write(MP1_C2PMSG_96, 0);
	pcirc_smn_write(MP1_C2PMSG_98, msg->arg);
	pcirc_smn_write(MP1_C2PMSG_72, msgid);
	if (mp1fw_waitmsg(MP1_C2PMSG_96, msgid)) {
		printk("[MP1ERROR] : %s: retry over msgid=0x%X, arg=0x%08X\n", __func__, msgid, msg->arg);
		return -EBUSY;
	}
	u32 resp = pcirc_smn_read(MP1_C2PMSG_96);
	u32 resp_val = pcirc_smn_read(MP1_C2PMSG_98);
	if ((msgid != 0x75 && resp != 1) || (msgid == 0x75 && resp != 1 && resp != 0xf8)) {
		printk("[MP1ERROR] : %s: invalid response msgid=0x%X, resp=0x%08X\n", __func__, msgid, resp);
		return -EINVAL;
	}

	msg->resp = resp;
	msg->resp_val = resp_val;

	return 0;
}

static int mp1_set_wc_cpu(int mode)
{
	struct mp1_msg msg = {};
	msg.arg = mode;
	return mp1fw_test_sendmsg(&msg, 0x9b);
}

static int mp1_get_wc_cpu(int *mode)
{
	struct mp1_msg msg = {};
	int ret;
	ret = mp1fw_test_sendmsg(&msg, 0x9c);
	*mode = msg.resp_val;
	return ret;
}

static int mp1_configure_s3_pwr_off_reg_addr_high(u64 addr)
{
	struct mp1_msg msg = {};
	msg.arg = addr >> 32;
	return mp1fw_sendmsg(&msg, PPSMC_MSG_ConfigureS3PwrOffRegisterAddressHigh);
}

static int mp1_configure_s3_pwr_off_reg_addr_low(u64 addr)
{
	struct mp1_msg msg = {};
	msg.arg = addr & 0xffffffff;
	return mp1fw_sendmsg(&msg, PPSMC_MSG_ConfigureS3PwrOffRegisterAddressLow);
}

void mp1_set_pm1_addr(u64 addr)
{
	mp1_configure_s3_pwr_off_reg_addr_high(addr);
	mp1_configure_s3_pwr_off_reg_addr_low(addr);
}
EXPORT_SYMBOL(mp1_set_pm1_addr);

int mp1_set_sleep_entry(void)
{
	struct mp1_msg msg = {};
	msg.arg = 3; /* S3 */
	return mp1fw_sendmsg(&msg, PPSMC_MSG_SleepEntry);
}
EXPORT_SYMBOL(mp1_set_sleep_entry);

static int mp1_universal_mode_enter(u32 *params)
{
	struct mp1_msg msg = {};

	pcirc_smn_write(MP1_C2PMSG_56, params[1]);
	pcirc_smn_write(MP1_C2PMSG_57, params[2]);
	pcirc_smn_write(MP1_C2PMSG_58, params[3]);
	pcirc_smn_write(MP1_C2PMSG_59, params[4]);

	msg.arg = params[0];
	return mp1fw_sendmsg(&msg, PPSMC_MSG_UniversalModeEntry);
}

static int mp1_universal_mode_exit(void)
{
	struct mp1_msg msg = {};
	return mp1fw_sendmsg(&msg, PPSMC_MSG_UniversalModeExit);
}

static int mp1_bapm_set_gfx_cacw(int index, int weight)
{
	struct mp1_msg msg = {};
	msg.arg = index | 0x20000;
	msg.extra_arg = weight;
	msg.extra = 1;
	return mp1fw_sendmsg(&msg, PPSMC_MSG_GfxCacWeightOperation);
}

static int mp1_bapm_set_l3_cacw(int index, int weight)
{
	struct mp1_msg msg = {};
	msg.arg = index | 0x20000;
	msg.extra_arg = weight;
	msg.extra = 1;
	return mp1fw_sendmsg(&msg, PPSMC_MSG_L3CacWeightOperation);
}

static int mp1_bapm_write_param(int index, int param)
{
	struct mp1_msg msg = {};
	msg.arg = index;
	msg.extra_arg = param;
	msg.extra = 1;
	return mp1fw_sendmsg(&msg, 0x33);
}

/* Set by ps5_mp1_viola_init(): amdgpu runs the Viola GPU firmware. */
static bool mp1_viola;

static void update_bapm_weights_smp(void *info)
{
	const struct bapm_param_set *set = info;
	u64 msr_dpm_cfg;
	int i;

	rdmsrq(MSR_DPM_CFG, msr_dpm_cfg);
	wrmsrq(MSR_DPM_CFG, msr_dpm_cfg & ~MSR_ACCESS_DIS);

	for (i = 0; i < 21; i++) {
		wrmsrq(MSR_DPM_WAC_ACC_INDEX, i);
		wrmsrq(MSR_DPM_WAC_DATA, set->dpm_wac[i]);
	}

	wrmsrq(MSR_DPM_CFG, msr_dpm_cfg);
}

static int ps5_bapm_set;
module_param(ps5_bapm_set, int, 0444);
MODULE_PARM_DESC(ps5_bapm_set, "PS5 Pro with Viola GPU firmware: BAPM parameter set (0=auto, 1..3)");

static const struct bapm_param_set *mp1_viola_bapm_param_set(void)
{
	switch (ps5_bapm_set) {
	case 1:
		return &bapm_param_set_1;
	case 2:
		return &bapm_param_set_2;
	case 3:
		return &bapm_param_set_3;
	}

	/* Viola (PS5 Pro) uses the third BAPM tuning table. */
	return &bapm_param_set_3;
}

static void mp1_set_bapm_param_set_all(const struct bapm_param_set *set)
{
	int i;

	on_each_cpu(update_bapm_weights_smp, (void *)set, 1);

	for (i = 0; i < 80; i++)
		mp1_bapm_set_l3_cacw(i, set->l3_cacw[i]);

	for (i = 0; i < set->gfx_cacw_len && i < ARRAY_SIZE(set->gfx_cacw); i++)
		mp1_bapm_set_gfx_cacw(i, set->gfx_cacw[i]);

	for (i = 0; i < 176; i++) {
		if (set->bapm_param[i][0])
			mp1_bapm_write_param(i, set->bapm_param[i][1]);
	}
}

void mp1_viola_enable_wgps(void)
{
	struct mp1_msg msg = {};
	u32 before;
	int ret;

	ret = mp1fw_sendmsg(&msg, PPSMC_MSG_QueryActiveWgp);
	if (ret) {
		pr_warn("Viola: QueryActiveWgp failed: %d\n", ret);
		return;
	}

	before = msg.resp_val;
	if (before == PS5PRO_ACTIVE_WGP_COUNT) {
		pr_info("Viola: %u WGPs active\n", before);
		return;
	}

	memset(&msg, 0, sizeof(msg));
	msg.arg = PS5PRO_ACTIVE_WGP_COUNT;
	ret = mp1fw_sendmsg(&msg, PPSMC_MSG_RequestActiveWgp);
	if (ret)
		pr_warn("Viola: RequestActiveWgp(%u) failed: %d\n",
			PS5PRO_ACTIVE_WGP_COUNT, ret);
	else
		pr_info("Viola: enabled %u WGPs (was %u)\n",
			PS5PRO_ACTIVE_WGP_COUNT, before);
}
EXPORT_SYMBOL(mp1_viola_enable_wgps);

int ps5_mp1_query_gfxclk(u32 *mhz)
{
	struct mp1_msg msg = {};
	int ret;

	ret = mp1fw_sendmsg(&msg, PPSMC_MSG_QueryGfxclk);
	if (!ret)
		*mhz = msg.resp_val;
	return ret;
}
EXPORT_SYMBOL(ps5_mp1_query_gfxclk);

/* -EINVAL if the SMU rejects it. */
int ps5_mp1_request_gfxclk(u32 mhz)
{
	struct mp1_msg msg = { .arg = mhz };

	return mp1fw_sendmsg(&msg, PPSMC_MSG_RequestGfxclk);
}

static long mp1_query(unsigned long arg, u8 msgid)
{
	struct mp1_query __user *uq = (struct mp1_query __user *)arg;
	struct mp1_query q;
	struct mp1_msg msg = {};
	int ret;

	if (!mp1_viola)
		return -ENOTTY;

	if (copy_from_user(&q, uq, sizeof(q)))
		return -EFAULT;

	msg.arg = q.arg;
	ret = mp1fw_sendmsg(&msg, msgid);
	if (ret)
		return ret;

	q.val = msg.resp_val;
	if (copy_to_user(uq, &q, sizeof(q)))
		return -EFAULT;

	return 0;
}

/*
 * Called by amdgpu once it runs the PS5 Pro (Viola) GPU firmware.  Set 3
 * overwrites everything set 2 wrote in mp1_init().
 */
void ps5_mp1_viola_init(void)
{
	if (mp1_viola)
		return;
	mp1_viola = true;

	pr_info("Set BAPM params (Viola)\n");
	mp1_set_bapm_param_set_all(mp1_viola_bapm_param_set());
}
EXPORT_SYMBOL(ps5_mp1_viola_init);

/* Boost moves the GPU clock behind ps5-gpufreq. */
static atomic_t mp1_gfxclk_seq;

unsigned int ps5_mp1_gfxclk_seq(void)
{
	return atomic_read(&mp1_gfxclk_seq);
}

/*
 * CPU core P-states (P0 3200 .. P7 800 MHz), for ps5-cpufreq.  core_mask has
 * one bit per physical core (0..7).  Message 0x0B as found by MassZero0
 * (ps5-linux-cpuclock).
 */
int ps5_mp1_request_core_pstate(u8 core_mask, u8 pstate)
{
	struct mp1_msg msg = { .arg = core_mask | ((u32)(pstate & 0xf) << 16) };

	if (!core_mask || pstate > 7)
		return -EINVAL;
	return mp1fw_sendmsg(&msg, PPSMC_MSG_RequestCorePstate);
}
EXPORT_SYMBOL_GPL(ps5_mp1_request_core_pstate);

int ps5_mp1_query_core_pstate(u8 core, u32 *pstate)
{
	struct mp1_msg msg = { .arg = core };
	int ret;

	ret = mp1fw_sendmsg(&msg, PPSMC_MSG_QueryCorePstate);
	if (!ret)
		*pstate = msg.resp_val;
	return ret;
}
EXPORT_SYMBOL_GPL(ps5_mp1_query_core_pstate);

/* Boost (universal mode): CPU 3.2-3.5 GHz, GPU 2.0-2.23 GHz. */
static bool mp1_boost_on;

int ps5_mp1_set_boost(bool on)
{
	int ret;

	if (on) {
		u32 params[5];
		params[0] = 0x0;
		params[1] = 0x449cd;
		params[2] = (GPU_MHZ_MIN << 16) | CPU_MHZ_MIN;
		params[3] = (GPU_MHZ_MAX << 16) | CPU_MHZ_MAX;
		params[4] = 0x25c6a3c8;
		ret = mp1_universal_mode_enter(params);
	} else {
		ret = mp1_universal_mode_exit();
	}
	atomic_inc(&mp1_gfxclk_seq);
	if (!ret)
		WRITE_ONCE(mp1_boost_on, on);
	return ret;
}
EXPORT_SYMBOL_GPL(ps5_mp1_set_boost);

bool ps5_mp1_boost_enabled(void)
{
	return READ_ONCE(mp1_boost_on);
}
EXPORT_SYMBOL_GPL(ps5_mp1_boost_enabled);

static long mp1_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	switch (cmd) {
	case MP1_BOOST_ENTER:
		return ps5_mp1_set_boost(true);

	case MP1_BOOST_EXIT:
		return ps5_mp1_set_boost(false);

	case MP1_GET_SMU_VERSION:
		return mp1_query(arg, PPSMC_MSG_GetSmuVersion);

	case MP1_QUERY_CORE_PSTATE:
		return mp1_query(arg, PPSMC_MSG_QueryCorePstate);

	case MP1_QUERY_ACTIVE_WGP:
		return mp1_query(arg, PPSMC_MSG_QueryActiveWgp);

	case MP1_GET_GFX_FREQ:
		return mp1_query(arg, PPSMC_MSG_GetGfxFrequency);

	case MP1_QUERY_VDDCR_SOC_CLOCK:
		return mp1_query(arg, PPSMC_MSG_QueryVddcrSocClock);

	default:
		return -ENOTTY;
	}
}

static const struct file_operations mp1_fops = {
	.owner = THIS_MODULE,
	.unlocked_ioctl = mp1_ioctl,
};

static struct miscdevice mp1_misc_device = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "mp1",
	.fops = &mp1_fops,
};

static int __init mp1_init(void)
{
	int ret;
	int mode = 0;

	mp1_universal_mode_exit();

	pr_info("Set BAPM params\n");
	mp1_get_wc_cpu(&mode);
	if (mode != 1) {
		mp1_set_wc_cpu(1);
	}
	mp1_set_bapm_param_set_all(&bapm_param_set_2);

	ret = misc_register(&mp1_misc_device);
	if (ret)
		return ret;

	return 0;
}

static void __exit mp1_exit(void)
{
	misc_deregister(&mp1_misc_device);
	mp1_universal_mode_exit();
}

module_init(mp1_init);
module_exit(mp1_exit);

MODULE_AUTHOR("Andy Nguyen");
MODULE_DESCRIPTION("PlayStation 5 MP1 SMU driver");
MODULE_LICENSE("GPL");
