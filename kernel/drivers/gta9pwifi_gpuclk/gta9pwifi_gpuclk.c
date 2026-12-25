// SPDX-License-Identifier: GPL-2.0-only
/*
 * Galaxy Tab A9+ (SM6375): let the graphics clock run at the rate the kernel believes it has.
 *
 * The port's gpucc patch enables the clock ramp controller (CRC) of the GFX3D root clock and
 * models a divide by two as the PLL's "even" post divider. The CRC divides by two itself, as on
 * SM6350, so the clock was divided by four: 900 MHz were 450 MHz, at the voltage of 900 MHz.
 *
 * This keeps the model (PLL = 2 * rate) and programs the post divider to one, so that the only
 * divide by two is the one of the CRC. Unloading restores the old state.
 *
 * At its real rate the clock must respect the speed grade of the chip, which the port's device
 * tree ignores. Samsung's tables: grade 0 and 190 up to 900 MHz, 177 up to 840, 148 up to 700.
 * Rates above the grade are disabled first, and grades that are not known are refused. The driver
 * wakes the graphics at its "fast rate", the highest of the table, so that is lowered as well.
 *
 * Samsung's clock driver also raises VDD_CX together with VDD_GX for every rate. The device tree
 * only names VDD_GX, so at the real rate the chip reset itself whenever nothing else kept CX up.
 * A small device votes for CX here: before the rate goes up, after it has gone down, and through
 * a device link only while the graphics are awake.
 */
#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/bitfield.h>
#include <linux/clk.h>
#include <linux/clk-provider.h>
#include <linux/device.h>
#include <linux/delay.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_clk.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/pm_domain.h>
#include <linux/pm_opp.h>
#include <linux/pm_runtime.h>
#include <linux/regmap.h>

#include <dt-bindings/power/qcom-rpmpd.h>

#include "clk-alpha-pll.h"
#include "msm_gpu.h"

#define PLL0_USER_CTL	0x0c
#define POST_DIV_EVEN	GENMASK(11, 8)
#define CRC_CTL		0x1028
#define CRC_ON		0x00015011
#define OUT_EVEN_INDEX	15	/* GPU_CC_SLEEP_CLK + 1 in the patched driver */

#define FUSE_WORD	0x1b46014	/* speed grade in the second byte */

static const unsigned long rates[] = { 700000000, 770000000, 840000000, 900000000 };

static const struct clk_div_table by_crc[] = {
	{ .val = 0, .div = 2 },
	{ }
};

static const struct clk_div_table *original;
static struct clk_alpha_pll_postdiv *postdiv;
static struct platform_device *gpucc;
static struct clk *even;
static struct platform_device *gpu;
static unsigned long limit, fast_rate;

static struct platform_device *cx;
static struct device_link *link;

static unsigned int cx_level(unsigned long rate)
{
	if (rate <= 266000000)
		return RPM_SMD_LEVEL_LOW_SVS;
	if (rate <= 390000000)
		return RPM_SMD_LEVEL_SVS;
	if (rate <= 490000000)
		return RPM_SMD_LEVEL_SVS_PLUS;
	if (rate <= 650000000)
		return RPM_SMD_LEVEL_NOM;
	if (rate <= 770000000)
		return RPM_SMD_LEVEL_NOM_PLUS;
	return RPM_SMD_LEVEL_TURBO;
}

static int rate_changes(struct notifier_block *nb, unsigned long event, void *data)
{
	struct clk_notifier_data *d = data;
	int ret = 0;

	if (event == PRE_RATE_CHANGE && d->new_rate > d->old_rate)
		ret = dev_pm_genpd_set_performance_state(&cx->dev, cx_level(d->new_rate));
	else if (event == POST_RATE_CHANGE && d->new_rate < d->old_rate)
		ret = dev_pm_genpd_set_performance_state(&cx->dev, cx_level(d->new_rate));
	else if (event == ABORT_RATE_CHANGE)
		ret = dev_pm_genpd_set_performance_state(&cx->dev, cx_level(d->old_rate));
	if (ret)
		pr_err("no power level for %lu Hz: %d\n", d->new_rate, ret);
	return notifier_from_errno(event == PRE_RATE_CHANGE ? ret : 0);
}

static struct notifier_block rate_nb = { .notifier_call = rate_changes };

static void stop_cx(void)
{
	clk_notifier_unregister(even, &rate_nb);
	device_link_del(link);
	pm_runtime_disable(&cx->dev);
	pm_genpd_remove_device(&cx->dev);
	platform_device_unregister(cx);
}

static int start_cx(void)
{
	struct of_phandle_args spec = { .args_count = 1, .args = { SM6375_VDDCX } };
	bool awake;
	int ret;

	spec.np = of_find_compatible_node(NULL, NULL, "qcom,sm6375-rpmpd");
	if (!spec.np)
		return -ENODEV;
	cx = platform_device_register_simple("gta9pwifi-gpu-cx", PLATFORM_DEVID_NONE, NULL, 0);
	if (IS_ERR(cx)) {
		of_node_put(spec.np);
		return PTR_ERR(cx);
	}
	ret = of_genpd_add_device(&spec, &cx->dev);
	of_node_put(spec.np);
	if (ret)
		goto unregister;
	pm_runtime_enable(&cx->dev);

	/* Before the first use of the graphics, runtime PM is still off and the chip asleep. */
	ret = pm_runtime_resume_and_get(&gpu->dev);
	awake = !ret;
	if (ret && ret != -EACCES)
		goto remove;
	link = device_link_add(&gpu->dev, &cx->dev, DL_FLAG_STATELESS | DL_FLAG_PM_RUNTIME |
			       (awake ? DL_FLAG_RPM_ACTIVE : 0));
	ret = link ? 0 : -EINVAL;
	if (!ret)
		ret = dev_pm_genpd_set_performance_state(&cx->dev, RPM_SMD_LEVEL_TURBO);
	if (!ret)
		ret = clk_notifier_register(even, &rate_nb);
	if (!ret)
		ret = dev_pm_genpd_set_performance_state(&cx->dev, cx_level(clk_get_rate(even)));
	if (awake)
		pm_runtime_put_autosuspend(&gpu->dev);
	if (!ret)
		return 0;
	if (link)
		device_link_del(link);
remove:
	pm_runtime_disable(&cx->dev);
	pm_genpd_remove_device(&cx->dev);
unregister:
	platform_device_unregister(cx);
	return ret;
}

static unsigned long grade_limit(void)
{
	void __iomem *fuse = ioremap(FUSE_WORD, 4);
	u32 grade;

	if (!fuse)
		return 0;
	grade = (readl(fuse) >> 8) & 0xff;
	iounmap(fuse);
	pr_info("speed grade %u\n", grade);
	switch (grade) {
	case 0:
	case 190:
		return 900000000;
	case 177:
		return 840000000;
	case 148:
		return 700000000;
	}
	return 0;
}

static void allow_above_limit(bool allow)
{
	struct msm_gpu *msm = dev_to_gpu(&gpu->dev);
	int i;

	/* The wake-up rate always has to be one that is enabled. */
	if (!allow)
		WRITE_ONCE(msm->fast_rate, limit);

	for (i = 0; i < ARRAY_SIZE(rates); i++) {
		if (rates[i] <= limit)
			continue;
		if (allow)
			dev_pm_opp_enable(&gpu->dev, rates[i]);
		else
			dev_pm_opp_disable(&gpu->dev, rates[i]);
	}
	if (allow)
		WRITE_ONCE(msm->fast_rate, fast_rate);
}

/* Change the divider only while the graphics clock is off. */
static int program(const struct clk_div_table *table)
{
	int i, ret;

	for (i = 0; i < 2000 && (__clk_is_enabled(even) || clk_get_rate(even) > limit); i++)
		usleep_range(2000, 3000);
	if (__clk_is_enabled(even) || clk_get_rate(even) > limit)
		return -EBUSY;

	ret = pm_runtime_resume_and_get(&gpucc->dev);
	if (ret)
		return ret;
	ret = regmap_update_bits(postdiv->clkr.regmap, PLL0_USER_CTL, POST_DIV_EVEN,
				 FIELD_PREP(POST_DIV_EVEN, table[0].val));
	if (!ret)
		postdiv->post_div_table = table;
	pm_runtime_put(&gpucc->dev);
	return ret;
}

static int __init gpuclk_init(void)
{
	struct of_phandle_args spec = { .args_count = 1, .args = { OUT_EVEN_INDEX } };
	struct device_node *node;
	struct clk_hw *hw;
	u32 crc = 0, user = 0;
	int ret;

	spec.np = of_find_compatible_node(NULL, NULL, "qcom,sm6375-gpucc");
	if (!spec.np)
		return -ENODEV;
	gpucc = of_find_device_by_node(spec.np);
	node = of_find_compatible_node(NULL, NULL, "qcom,adreno");
	gpu = node ? of_find_device_by_node(node) : NULL;
	of_node_put(node);
	even = of_clk_get_from_provider(&spec);
	of_node_put(spec.np);
	if (!gpucc || !gpu || IS_ERR(even)) {
		ret = IS_ERR(even) ? PTR_ERR(even) : -EPROBE_DEFER;
		if (IS_ERR(even))
			even = NULL;
		goto put;
	}

	ret = -EINVAL;
	hw = __clk_get_hw(even);
	if (strcmp(clk_hw_get_name(hw), "gpucc_pll0_out_even"))
		goto put;
	postdiv = container_of(to_clk_regmap(hw), struct clk_alpha_pll_postdiv, clkr);
	original = postdiv->post_div_table;
	if (postdiv->num_post_div != ARRAY_SIZE(by_crc) || original[0].val != 1 || original[0].div != 2)
		goto put;

	ret = pm_runtime_resume_and_get(&gpucc->dev);
	if (ret)
		goto put;
	regmap_read(postdiv->clkr.regmap, CRC_CTL, &crc);
	regmap_read(postdiv->clkr.regmap, PLL0_USER_CTL, &user);
	pm_runtime_put(&gpucc->dev);
	pr_info("ramp control %#x, pll user control %#x\n", crc, user);

	ret = -EINVAL;
	if ((crc & CRC_ON) != CRC_ON || FIELD_GET(POST_DIV_EVEN, user) != 1)
		goto put;
	limit = grade_limit();
	if (!limit || !dev_get_drvdata(&gpu->dev))
		goto put;
	fast_rate = dev_to_gpu(&gpu->dev)->fast_rate;
	if (fast_rate != 900000000)
		goto put;
	allow_above_limit(false);
	ret = start_cx();
	if (ret)
		goto allow;
	ret = program(by_crc);
	if (ret) {
		stop_cx();
		goto allow;
	}
	pr_info("graphics clock at its real rate, up to %lu MHz\n", limit / 1000000);
	return 0;
allow:
	allow_above_limit(true);
put:
	pr_err("not changed: %d\n", ret);
	clk_put(even);
	if (gpu)
		put_device(&gpu->dev);
	if (gpucc)
		put_device(&gpucc->dev);
	return ret;
}

static void __exit gpuclk_exit(void)
{
	if (program(original)) {
		pr_err("graphics clock busy, restart to undo\n");
		postdiv->post_div_table = original;
	}
	stop_cx();
	allow_above_limit(true);
	clk_put(even);
	put_device(&gpu->dev);
	put_device(&gpucc->dev);
}

module_init(gpuclk_init);
module_exit(gpuclk_exit);
MODULE_DESCRIPTION("Galaxy Tab A9+ graphics clock at its real rate");
MODULE_LICENSE("GPL");
MODULE_SOFTDEP("pre: gpucc_sm6375 msm");
