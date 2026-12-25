// SPDX-License-Identifier: GPL-2.0-only
/*
 * Experiment for the Galaxy Tab A9+ Wi-Fi (SM6375): hand the sleep over to the
 * RPM the way Samsung's kernel does.
 *
 * Mainline's irq-qcom-mpm rings the RPM through IPCC and never writes the two
 * wake-up timer words of the vMPM. Samsung writes the timer and then writes
 * BIT(1) to the APCS IPC register at 0xf40000c. This module adds both steps
 * when the last processor goes down, and only between suspend_noirq and
 * resume_noirq. The mainline driver keeps doing its own part.
 *
 * The vMPM words are written, never read. They are in the same slice that
 * irq-qcom-mpm already uses. The vote history is read from the RPM statistics,
 * from the same words that qcom_stats reads.
 *
 * Nothing is permanent: rmmod or a restart removes it.
 */
#include <linux/clocksource.h>
#include <linux/cpu_pm.h>
#include <linux/cpumask.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/platform_device.h>
#include <linux/pm.h>
#include <clocksource/arm_arch_timer.h>

#define VMPM_PHYS		0x045f01b8
#define VMPM_TIMER_LO		0x0
#define VMPM_TIMER_HI		0x4
#define APCS_IPC_PHYS		0x0f40000c
#define APCS_IPC_MPM		BIT(1)

#define STATS_PHYS		0x04690000
#define STATS_SIZE		0x400
#define STATS_OFFSET		0x14	/* bits 15:0: offset of the first record */
#define STATS_RECORD		48	/* record 0 is vlow, record 1 is vmin */
#define STATS_COUNT		0x4
#define STATS_VOTES		0x20	/* newest four states, newest in bits 7:0 */
#define STATS_VOTES_OLD		0x24	/* the four states before those */

static unsigned int timer_s = 15;
module_param(timer_s, uint, 0644);
MODULE_PARM_DESC(timer_s, "RPM wake-up time in seconds after the last processor stops, 0 for none (default 15)");

static bool timer = true;
module_param(timer, bool, 0644);
MODULE_PARM_DESC(timer, "write the vMPM timer words");

static bool doorbell = true;
module_param(doorbell, bool, 0644);
MODULE_PARM_DESC(doorbell, "ring the RPM through the APCS IPC register");

static void __iomem *vmpm, *ipc, *stats;
static struct platform_device *pdev;
static struct cpumask cpus_down;
static atomic_t handovers;
static bool armed;

static void write_timer(u64 when)
{
	writel_relaxed(lower_32_bits(when), vmpm + VMPM_TIMER_LO);
	writel_relaxed(upper_32_bits(when), vmpm + VMPM_TIMER_HI);
	/* The RPM must see the time before the doorbell or the power collapse. */
	wmb();
}

/* Runs with interrupts off on the processor that goes down or comes up. */
static int cpu_pm_event(struct notifier_block *nb, unsigned long action, void *data)
{
	unsigned int seconds;

	switch (action) {
	case CPU_PM_ENTER:
		cpumask_set_cpu(smp_processor_id(), &cpus_down);
		smp_mb__after_atomic();
		if (!READ_ONCE(armed) || !cpumask_subset(cpu_online_mask, &cpus_down))
			break;
		seconds = READ_ONCE(timer_s);
		if (READ_ONCE(timer))
			write_timer(seconds ? arch_timer_read_counter() +
				    (u64)seconds * arch_timer_get_cntfrq() : U64_MAX);
		if (READ_ONCE(doorbell))
			writel(APCS_IPC_MPM, ipc);
		atomic_inc(&handovers);
		break;
	case CPU_PM_ENTER_FAILED:
	case CPU_PM_EXIT:
		cpumask_clear_cpu(smp_processor_id(), &cpus_down);
		break;
	}
	return NOTIFY_OK;
}

static struct notifier_block cpu_pm_nb = { .notifier_call = cpu_pm_event };

static void show_stats(struct device *dev, const char *when)
{
	u32 first = readl(stats + STATS_OFFSET) & 0xffff;
	void __iomem *vlow, *vmin;

	if (!IS_ALIGNED(first, 4) || first + 2 * STATS_RECORD > STATS_SIZE) {
		dev_warn(dev, "unexpected statistics offset %#x\n", first);
		return;
	}
	vlow = stats + first;
	vmin = vlow + STATS_RECORD;
	/* Each byte is one state: 1 APSS, 2 modem, 4 ADSP, 8 CDSP, 10 TZ, 80 RPM clocks. */
	dev_info(dev, "%s: vlow %u, vmin %u, XO votes old to new %08x %08x\n", when,
		 readl(vlow + STATS_COUNT), readl(vmin + STATS_COUNT),
		 readl(vlow + STATS_VOTES_OLD), readl(vlow + STATS_VOTES));
}

static int gta9p_mpm_suspend(struct device *dev)
{
	show_stats(dev, "before sleep");
	atomic_set(&handovers, 0);
	WRITE_ONCE(armed, true);
	return 0;
}

static int gta9p_mpm_resume(struct device *dev)
{
	WRITE_ONCE(armed, false);
	if (READ_ONCE(timer))
		write_timer(U64_MAX);	/* "no timer", as in Samsung's kernel */
	dev_info(dev, "handed over to the RPM %d times\n", atomic_read(&handovers));
	show_stats(dev, "after sleep");
	return 0;
}

static const struct dev_pm_ops gta9p_mpm_pm = {
	NOIRQ_SYSTEM_SLEEP_PM_OPS(gta9p_mpm_suspend, gta9p_mpm_resume)
};

static struct platform_driver gta9p_mpm_driver = {
	.driver = { .name = "gta9pwifi-mpm", .pm = pm_sleep_ptr(&gta9p_mpm_pm) },
};

static int __init check_address(const char *compatible, const char *phandle, resource_size_t want)
{
	struct device_node *np, *target;
	struct resource res;
	int ret;

	np = of_find_compatible_node(NULL, NULL, compatible);
	if (!np)
		return -ENODEV;
	target = phandle ? of_parse_phandle(np, phandle, 0) : of_node_get(np);
	of_node_put(np);
	if (!target)
		return -ENODEV;
	ret = of_address_to_resource(target, 0, &res);
	of_node_put(target);
	if (ret)
		return ret;
	return res.start == want ? 0 : -EINVAL;
}

static int __init gta9p_mpm_init(void)
{
	int ret;

	if (!of_machine_is_compatible("samsung,gta9pwifi"))
		return -ENODEV;
	ret = check_address("qcom,mpm", "qcom,rpm-msg-ram", VMPM_PHYS);
	if (!ret)
		ret = check_address("qcom,rpm-stats", NULL, STATS_PHYS);
	if (ret)
		return ret;

	ret = -ENOMEM;
	vmpm = ioremap(VMPM_PHYS, 8);
	ipc = ioremap(APCS_IPC_PHYS, 4);
	stats = ioremap(STATS_PHYS, STATS_SIZE);
	if (!vmpm || !ipc || !stats)
		goto unmap;

	ret = platform_driver_register(&gta9p_mpm_driver);
	if (ret)
		goto unmap;
	pdev = platform_device_register_simple("gta9pwifi-mpm", -1, NULL, 0);
	if (IS_ERR(pdev)) {
		ret = PTR_ERR(pdev);
		goto unregister_driver;
	}
	ret = cpu_pm_register_notifier(&cpu_pm_nb);
	if (ret)
		goto unregister_device;
	return 0;

unregister_device:
	platform_device_unregister(pdev);
unregister_driver:
	platform_driver_unregister(&gta9p_mpm_driver);
unmap:
	if (stats)
		iounmap(stats);
	if (ipc)
		iounmap(ipc);
	if (vmpm)
		iounmap(vmpm);
	return ret;
}

static void __exit gta9p_mpm_exit(void)
{
	cpu_pm_unregister_notifier(&cpu_pm_nb);
	platform_device_unregister(pdev);
	platform_driver_unregister(&gta9p_mpm_driver);
	iounmap(stats);
	iounmap(ipc);
	iounmap(vmpm);
}

module_init(gta9p_mpm_init);
module_exit(gta9p_mpm_exit);
MODULE_DESCRIPTION("Samsung-style sleep handover to the RPM on the Galaxy Tab A9+ Wi-Fi");
MODULE_LICENSE("GPL");
