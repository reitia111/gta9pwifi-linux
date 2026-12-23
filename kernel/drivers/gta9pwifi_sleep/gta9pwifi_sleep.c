// SPDX-License-Identifier: GPL-2.0
/*
 * Drop leftover power requests while the tablet sleeps.
 *
 * SM6375 has no interconnect driver, so clk-smd-rpm leaves every bus and the memory clock voted to the maximum in
 * both the active and the sleep set. The crystal oscillator also stays requested. With those votes the RPM can never
 * enter its low power states. The votes must stay while the tablet is awake, because the CPU cluster also idles with
 * the screen on, so they are only dropped between suspend_late and resume_early.
 *
 * level=0: do nothing. level=1: buses, memory and unused blocks. level=2: also the crystal oscillator.
 */
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/pm.h>
#include <linux/soc/qcom/smd-rpm.h>

static int level = 1;
module_param(level, int, 0644);
MODULE_PARM_DESC(level, "0 = off, 1 = buses and memory, 2 = also the crystal oscillator");

static const struct vote {
	const char *name;
	u32 type, id, key, awake;
	int level;
} votes[] = {
	{ "ce1", QCOM_SMD_RPM_CE_CLK, 0, QCOM_RPM_SMD_KEY_RATE, INT_MAX, 1 },
	{ "ipa", QCOM_SMD_RPM_IPA_CLK, 0, QCOM_RPM_SMD_KEY_RATE, INT_MAX, 1 },
	{ "hwkm", QCOM_SMD_RPM_HWKM_CLK, 0, QCOM_RPM_SMD_KEY_RATE, INT_MAX, 1 },
	{ "pka", QCOM_SMD_RPM_PKA_CLK, 0, QCOM_RPM_SMD_KEY_RATE, INT_MAX, 1 },
	{ "qdss", QCOM_SMD_RPM_MISC_CLK, 1, QCOM_RPM_SMD_KEY_ENABLE, 1, 1 },
	{ "bimc_freq_log", QCOM_SMD_RPM_MISC_CLK, 4, QCOM_RPM_SMD_KEY_ENABLE, 1, 1 },
	{ "mmnrt", QCOM_SMD_RPM_MMAXI_CLK, 0, QCOM_RPM_SMD_KEY_RATE, INT_MAX, 1 },
	{ "mmrt", QCOM_SMD_RPM_MMAXI_CLK, 1, QCOM_RPM_SMD_KEY_RATE, INT_MAX, 1 },
	{ "qup", QCOM_SMD_RPM_QUP_CLK, 0, QCOM_RPM_SMD_KEY_RATE, INT_MAX, 1 },
	{ "snoc_periph", QCOM_SMD_RPM_BUS_CLK, 0, QCOM_RPM_SMD_KEY_RATE, INT_MAX, 1 },
	{ "cnoc", QCOM_SMD_RPM_BUS_CLK, 1, QCOM_RPM_SMD_KEY_RATE, INT_MAX, 1 },
	{ "snoc", QCOM_SMD_RPM_BUS_CLK, 2, QCOM_RPM_SMD_KEY_RATE, INT_MAX, 1 },
	{ "snoc_lpass", QCOM_SMD_RPM_BUS_CLK, 5, QCOM_RPM_SMD_KEY_RATE, INT_MAX, 1 },
	{ "bimc", QCOM_SMD_RPM_MEM_CLK, 0, QCOM_RPM_SMD_KEY_RATE, INT_MAX, 1 },
	{ "xo", QCOM_SMD_RPM_MISC_CLK, 0, QCOM_RPM_SMD_KEY_ENABLE, 1, 2 },
};

static struct platform_device *pdev;
static struct device *rpmcc;
static struct qcom_smd_rpm *rpm;
static bool dropped[ARRAY_SIZE(votes)];

static int vote_sleep(const struct vote *v, u32 value)
{
	struct clk_smd_rpm_req req = {
		.key = cpu_to_le32(v->key),
		.nbytes = cpu_to_le32(sizeof(u32)),
		.value = cpu_to_le32(value),
	};

	/* Only the sleep set. The active set is never touched. */
	return qcom_rpm_smd_write(rpm, QCOM_SMD_RPM_SLEEP_STATE, v->type, v->id, &req, sizeof(req));
}

static int gta9p_sleep_enter(struct device *dev)
{
	int i, ret, n = 0, lvl = READ_ONCE(level);

	for (i = 0; i < ARRAY_SIZE(votes); i++) {
		if (votes[i].level > lvl)
			continue;
		ret = vote_sleep(&votes[i], 0);
		/* Restore it on wake even after an error: the request may have arrived. */
		dropped[i] = true;
		if (ret)
			dev_warn(dev, "%s: sleep request refused (%d)\n", votes[i].name, ret);
		else
			n++;
	}
	dev_info(dev, "dropped %d requests for sleep\n", n);
	return 0;
}

static int gta9p_sleep_exit(struct device *dev)
{
	int i, ret;

	for (i = ARRAY_SIZE(votes) - 1; i >= 0; i--) {
		if (!dropped[i])
			continue;
		ret = vote_sleep(&votes[i], votes[i].awake);
		if (ret)
			dev_err(dev, "%s: could not restore the request (%d)\n", votes[i].name, ret);
		else
			dropped[i] = false;
	}
	return 0;
}

static const struct dev_pm_ops gta9p_sleep_pm = {
	LATE_SYSTEM_SLEEP_PM_OPS(gta9p_sleep_enter, gta9p_sleep_exit)
};

static struct platform_driver gta9p_sleep_driver = {
	.driver = { .name = "gta9pwifi-sleep", .pm = pm_sleep_ptr(&gta9p_sleep_pm) },
};

static int __init gta9p_sleep_init(void)
{
	struct device_node *np;
	struct platform_device *cc;
	int ret = -ENODEV;

	if (!of_machine_is_compatible("samsung,gta9pwifi"))
		return -ENODEV;
	np = of_find_compatible_node(NULL, NULL, "qcom,rpmcc-sm6375");
	cc = np ? of_find_device_by_node(np) : NULL;
	of_node_put(np);
	if (!cc)
		return -EPROBE_DEFER;
	rpmcc = &cc->dev;
	rpm = dev_get_drvdata(rpmcc->parent);
	if (!rpm)
		goto put;
	ret = platform_driver_register(&gta9p_sleep_driver);
	if (ret)
		goto put;
	/* A child of the RPM link, so it sleeps before the link and wakes after it. */
	pdev = platform_device_register_data(rpmcc->parent, "gta9pwifi-sleep", -1, NULL, 0);
	if (IS_ERR(pdev)) {
		ret = PTR_ERR(pdev);
		platform_driver_unregister(&gta9p_sleep_driver);
		goto put;
	}
	return 0;
put:
	put_device(rpmcc);
	return ret;
}

static void __exit gta9p_sleep_unload(void)
{
	platform_device_unregister(pdev);
	platform_driver_unregister(&gta9p_sleep_driver);
	put_device(rpmcc);
}

module_init(gta9p_sleep_init);
module_exit(gta9p_sleep_unload);
MODULE_DESCRIPTION("Drop leftover RPM requests during sleep on the Galaxy Tab A9+ Wi-Fi");
MODULE_LICENSE("GPL");
