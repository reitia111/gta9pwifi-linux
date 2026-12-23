// SPDX-License-Identifier: GPL-2.0
/*
 * GPLL11 feeds the SM6375 video codec. It only locks when the "legacy FSM"
 * bit is set in its mode register. gcc-sm6375 asks for that with
 * SUPPORTS_FSM_LEGACY_MODE, but clk_trion_pll_configure() ignored the flag.
 * Kernels built with our patch set the bit themselves; on older boot images
 * this module sets it before the codec driver loads. It does nothing if the
 * bit is already set or the PLL is running.
 */
#include <linux/bits.h>
#include <linux/delay.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/of.h>

#define GPLL11_MODE		0x140b000
#define PLL_RESET_N		BIT(2)
#define PLL_FSM_LEGACY_MODE	BIT(24)
#define PLL_LOCK_DET		BIT(31)

static int __init sm6375_gpll11_init(void)
{
	void __iomem *mode;
	u32 val;

	if (!of_machine_is_compatible("qcom,sm6375"))
		return -ENODEV;

	mode = ioremap(GPLL11_MODE, 4);
	if (!mode)
		return -ENOMEM;

	val = readl(mode);
	if (!(val & (PLL_FSM_LEGACY_MODE | PLL_LOCK_DET))) {
		/* Change the mode while the PLL is held in reset. */
		writel(val & ~PLL_RESET_N, mode);
		readl(mode);
		udelay(10);
		val |= PLL_FSM_LEGACY_MODE;
		writel(val & ~PLL_RESET_N, mode);
		writel(val | PLL_RESET_N, mode);
		readl(mode);
		pr_info("sm6375_gpll11: legacy FSM mode enabled\n");
	}
	iounmap(mode);
	return 0;
}
module_init(sm6375_gpll11_init);

static void __exit sm6375_gpll11_exit(void)
{
}
module_exit(sm6375_gpll11_exit);

MODULE_DESCRIPTION("Let the SM6375 video codec clock lock on older boot images");
MODULE_LICENSE("GPL");
