// SPDX-License-Identifier: GPL-2.0
/*
 * Adds the built-in microphones of the Galaxy Tab A9+ (SM-X210) to a device
 * tree that lacks them, so no boot image has to be written. Load it before
 * snd_soc_sm8250. The sources are overlays/tab-mics.dtso and tab-mics-card.dtso.
 * There is no unload: the added devices stay until the next restart.
 */
#include <linux/module.h>
#include <linux/of.h>
#include <linux/regulator/consumer.h>
#include "tab-mics.h"
#include "tab-mics-card.h"

static int __init mics_init(void)
{
	/* The stock kernel asks for 1.8 V on both rails. */
	static const char * const rails[] = { "l9", "l14" };
	int i, ret, id = 0;

	if (!of_machine_is_compatible("samsung,gta9pwifi"))
		return -ENODEV;
	if (of_find_node_by_path("/audio-codec"))
		return 0;

	for (i = 0; i < ARRAY_SIZE(rails); i++) {
		struct regulator *reg = regulator_get(NULL, rails[i]);

		if (IS_ERR(reg))
			return dev_err_probe(NULL, PTR_ERR(reg), "mics: no %s supply\n", rails[i]);
		/* Kept on purpose: releasing it would drop the voltage request. */
		ret = regulator_set_voltage(reg, 1800000, 1900000);
		if (ret) {
			pr_err("mics: cannot set %s: %d\n", rails[i], ret);
			return ret;
		}
	}

	ret = of_overlay_fdt_apply(tab_mics_dtbo, sizeof(tab_mics_dtbo), &id, NULL);
	if (!ret)
		ret = of_overlay_fdt_apply(tab_mics_card_dtbo, sizeof(tab_mics_card_dtbo), &id, NULL);
	pr_info("mics: device tree update returned %d\n", ret);
	return ret;
}
module_init(mics_init);

MODULE_DESCRIPTION("Built-in microphones of the Galaxy Tab A9+");
MODULE_LICENSE("GPL");
