// SPDX-License-Identifier: GPL-2.0
/*
 * Qualcomm MSM Camera Subsystem - TPG (Test Pattern Generator) version 1.0.1
 *
 * Found on SM6375. The register layout is unrelated to the generation 2
 * generator in camss-tpg-gen1.c. Offsets and defaults follow the vendor
 * kernel's cam_top_tpg101.h and cam_top_tpg_ver1.c (GPL-2.0-only).
 */
#include <linux/bitfield.h>
#include <linux/io.h>
#include <linux/kernel.h>

#include "camss-tpg.h"
#include "camss.h"

#define TPG_HW_VERSION			0x00
#define TPG_CTRL			0x60
# define TPG_CTRL_TEST_EN		BIT(0)
# define TPG_CTRL_FS_PKT_EN		BIT(1)
# define TPG_CTRL_FE_PKT_EN		BIT(2)
# define TPG_CTRL_NUM_ACTIVE_LANES	GENMASK(5, 4)
#define TPG_VC_CFG0			0x64	/* one data type, VC 0, endless */
#define TPG_VC_CFG1			0x68
# define TPG_VC_CFG1_H_BLANK		GENMASK(11, 0)
# define TPG_VC_CFG1_V_BLANK		GENMASK(31, 12)
#define TPG_LFSR_SEED			0x6c
#define TPG_DT_0_CFG_0			0x70
# define TPG_DT_CFG_0_HEIGHT		GENMASK(13, 0)
# define TPG_DT_CFG_0_WIDTH		GENMASK(31, 16)
#define TPG_DT_0_CFG_1			0x80
#define TPG_DT_0_CFG_2			0x90
# define TPG_DT_CFG_2_PAYLOAD_MODE	GENMASK(3, 0)
# define TPG_DT_CFG_2_ENCODE_FORMAT	GENMASK(19, 16)
#define TPG_COLOR_BAR_CFG		0xa0
# define TPG_COLOR_BAR_CFG_SPLIT_EN	BIT(5)
#define TPG_COMMON_GEN_CFG		0xa4
#define TPG_VBI_CFG			0xa8

/* In the TOP block: one bit per generator, set to replace CSIPHYn */
#define TOP_TPG_MUX			0x1c

#define TPG_H_BLANK_DEFAULT		500
#define TPG_V_BLANK_DEFAULT		600
#define TPG_VBI_DEFAULT			0xafff
#define TPG_LFSR_SEED_DEFAULT		0x12345678

static const char * const testgen_payload_modes[] = {
	[TPG_PAYLOAD_MODE_DISABLED]		= "Disabled",
	[TPG_PAYLOAD_MODE_INCREMENTING]		= "Incrementing",
	[TPG_PAYLOAD_MODE_ALTERNATING_55_AA]	= "Alternating 0x55/0xAA",
	[TPG_PAYLOAD_MODE_RANDOM]		= "Pseudo-random Data",
	[TPG_PAYLOAD_MODE_USER_SPECIFIED]	= "User Specified",
	[TPG_PAYLOAD_MODE_COLOR_BARS]		= "Color bars",
};

static void tpg_set_mux(struct tpg_device *tpg, bool enable)
{
	void __iomem *reg = tpg->camss->top_base + TOP_TPG_MUX;
	u32 val = readl(reg);

	if (enable)
		val |= BIT(tpg->id);
	else
		val &= ~BIT(tpg->id);

	writel(val, reg);
}

static int tpg_reset(struct tpg_device *tpg)
{
	writel(0, tpg->base + TPG_CTRL);
	tpg_set_mux(tpg, false);

	return 0;
}

static int tpg_stream_on(struct tpg_device *tpg)
{
	const struct v4l2_mbus_framefmt *fmt = &tpg->fmt;
	const struct tpg_format_info *format;
	u8 payload_mode = tpg->testgen.mode > TPG_PAYLOAD_MODE_DISABLED ?
			  tpg->testgen.mode - 1 : 0;

	format = tpg_get_fmt_entry(tpg->res->formats->formats,
				   tpg->res->formats->nformats, fmt->code);
	if (IS_ERR(format))
		return PTR_ERR(format);

	writel(TPG_LFSR_SEED_DEFAULT, tpg->base + TPG_LFSR_SEED);
	writel(FIELD_PREP(TPG_DT_CFG_0_WIDTH, fmt->width) |
	       FIELD_PREP(TPG_DT_CFG_0_HEIGHT, fmt->height),
	       tpg->base + TPG_DT_0_CFG_0);
	writel(format->data_type, tpg->base + TPG_DT_0_CFG_1);
	writel(FIELD_PREP(TPG_DT_CFG_2_PAYLOAD_MODE, payload_mode) |
	       FIELD_PREP(TPG_DT_CFG_2_ENCODE_FORMAT, format->encode_format),
	       tpg->base + TPG_DT_0_CFG_2);

	writel(0, tpg->base + TPG_VC_CFG0);
	writel(FIELD_PREP(TPG_VC_CFG1_H_BLANK, TPG_H_BLANK_DEFAULT) |
	       FIELD_PREP(TPG_VC_CFG1_V_BLANK, TPG_V_BLANK_DEFAULT),
	       tpg->base + TPG_VC_CFG1);
	writel(TPG_COLOR_BAR_CFG_SPLIT_EN, tpg->base + TPG_COLOR_BAR_CFG);
	writel(0, tpg->base + TPG_COMMON_GEN_CFG);
	writel(TPG_VBI_DEFAULT, tpg->base + TPG_VBI_CFG);

	tpg_set_mux(tpg, true);

	writel(TPG_CTRL_TEST_EN | TPG_CTRL_FS_PKT_EN | TPG_CTRL_FE_PKT_EN |
	       FIELD_PREP(TPG_CTRL_NUM_ACTIVE_LANES, tpg->res->lane_cnt - 1),
	       tpg->base + TPG_CTRL);

	return 0;
}

static int tpg_configure_stream(struct tpg_device *tpg, u8 enable)
{
	if (enable)
		return tpg_stream_on(tpg);

	return tpg_reset(tpg);
}

static int tpg_configure_testgen_pattern(struct tpg_device *tpg, s32 val)
{
	if (val >= 0 && val <= TPG_PAYLOAD_MODE_COLOR_BARS)
		tpg->testgen.mode = val;

	return 0;
}

static u32 tpg_hw_version(struct tpg_device *tpg)
{
	tpg->hw_version = readl(tpg->base + TPG_HW_VERSION);
	dev_dbg(tpg->camss->dev, "tpg HW Version = 0x%08x\n", tpg->hw_version);

	return tpg->hw_version;
}

static void tpg_subdev_init(struct tpg_device *tpg)
{
	tpg->testgen.modes = testgen_payload_modes;
	tpg->testgen.nmodes = TPG_PAYLOAD_MODE_NUM_SUPPORTED_GEN1;
}

const struct tpg_hw_ops tpg_ops_101 = {
	.configure_stream = tpg_configure_stream,
	.configure_testgen_pattern = tpg_configure_testgen_pattern,
	.hw_version = tpg_hw_version,
	.reset = tpg_reset,
	.subdev_init = tpg_subdev_init,
};
