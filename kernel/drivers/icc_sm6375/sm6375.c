// SPDX-License-Identifier: GPL-2.0-only
/*
 * Qualcomm SM6375 interconnect provider with adjustable floors
 *
 * The rate calculation and the provider setup follow drivers/interconnect/qcom/icc-rpm.c
 * (Copyright (C) 2020 Linaro Ltd). The topology is in sm6375-nodes.h.
 *
 * clk-smd-rpm requests INT_MAX for every bus and for the memory and leaves lowering that to an interconnect
 * driver. This one starts with a floor of INT_MAX on every bus, so loading it sends nothing at all. The rate of a
 * bus is the larger of its floor and what the consumers ask for:
 *
 *	rate = max(floor, votes)		in the active and the sleep set
 *
 * Floors are module parameters in kHz that can be written at any time. A lowered floor is a trial: it goes back to
 * the maximum after trial_s seconds unless keep=1 is written. The maximum is also restored when a request to the
 * RPM fails, at shutdown and when the module is unloaded.
 *
 * No register is mapped or written here, so the QoS settings stay as the boot loader left them. The bandwidth
 * messages for the RPM master and slave IDs are not sent either, because nothing sends them today.
 */
#include <linux/debugfs.h>
#include <linux/interconnect-provider.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/pm.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/workqueue.h>

#include "icc-common.h"
#include "icc-rpm.h"
#include "qcom,sm6375.h"
#include "sm6375-nodes.h"

#undef pr_fmt
#define pr_fmt(fmt) "icc-sm6375: " fmt

#define NUM_CTX			QCOM_SMD_RPM_STATE_NUM
#define RATE_MAX		((u32)INT_MAX)	/* what clk-smd-rpm requests; the RPM clamps it */
#define RATE_UNKNOWN		U32_MAX		/* never a target, so it always leads to a request */
#define RATE_KEEP_ALIVE		19200U		/* kHz, RPM_CLK_MIN_LEVEL of the vendor driver */
/* The memory level the vendor display driver keeps while the screen is on: 2500000 kB/s, 681 MHz level. */
#define BIMC_GUARD		681000U
#define TRIAL_MAX_S		3600U

enum { BUS_BIMC, BUS_SNOC, BUS_CNOC, BUS_MMRT, BUS_MMNRT, BUS_QUP, NUM_BUSES };

struct sm6375_bus_desc {
	const char *name;
	unsigned int index;
	const struct rpm_clk_resource *clk;
	struct qcom_icc_node * const *nodes;
	size_t num_nodes;
	u16 ab_coeff;
};

struct sm6375_bus {
	struct icc_provider provider;
	const struct sm6375_bus_desc *desc;
	/* All below: protected by bus_lock */
	u32 vote[NUM_CTX];	/* what the consumers need */
	u32 sent[NUM_CTX];	/* what the RPM last accepted */
	bool suspended;
};

static DEFINE_MUTEX(bus_lock);			/* taken inside icc_bw_lock, never around framework calls */
static struct sm6375_bus *buses[NUM_BUSES];	/* set while a provider is registered */
static unsigned int num_buses;
static bool live;				/* all providers are there and the driver may lower rates */
static bool fault;				/* the RPM refused a request: maximum until the next load */
static bool trial;				/* the current floors are not confirmed */
static unsigned int trials_expired;
static struct dentry *debug_dir;

static u32 floors[NUM_BUSES] = { [0 ... NUM_BUSES - 1] = RATE_MAX };
static bool low_ok;
static bool sleep_follow;
static unsigned int trial_s = 30;

static void trial_expired(struct work_struct *work);
static DECLARE_DELAYED_WORK(trial_work, trial_expired);

static u32 bus_target(const struct sm6375_bus *bus, int ctx)
{
	u32 rate;

	if (!live || fault)
		return RATE_MAX;

	/* While the system sleeps, the sleep set may follow the votes alone. */
	if (ctx == QCOM_SMD_RPM_SLEEP_STATE && bus->suspended && sleep_follow)
		return bus->vote[ctx];

	rate = max(bus->vote[ctx], floors[bus->desc->index]);

	return clamp(rate, RATE_KEEP_ALIVE, RATE_MAX);
}

static int bus_send(struct sm6375_bus *bus)
{
	int ctx, ret, err = 0;
	u32 rate;

	lockdep_assert_held(&bus_lock);

	for (ctx = 0; ctx < NUM_CTX; ctx++) {
		rate = bus_target(bus, ctx);
		if (rate == bus->sent[ctx])
			continue;

		ret = qcom_icc_rpm_set_bus_rate(bus->desc->clk, ctx, rate);
		if (ret) {
			pr_err("%s: %s request of %u kHz failed: %d\n", bus->desc->name,
			       ctx == QCOM_SMD_RPM_ACTIVE_STATE ? "active" : "sleep", rate, ret);
			/* It may have arrived all the same, so the next pass must send again. */
			bus->sent[ctx] = RATE_UNKNOWN;
			err = err ?: ret;
			continue;
		}
		bus->sent[ctx] = rate;
	}

	return err;
}

/* Returns 0 as long as the RPM holds at least what was asked for. */
static int bus_apply(struct sm6375_bus *bus)
{
	int i, ret;

	lockdep_assert_held(&bus_lock);

	ret = bus_send(bus);
	if (!ret)
		return 0;
	if (fault)
		return ret;

	fault = true;
	pr_err("following the load is off until the module is loaded again, restoring the maximum\n");
	ret = 0;
	for (i = 0; i < NUM_BUSES; i++)
		if (buses[i])
			ret = bus_send(buses[i]) ?: ret;

	return ret;
}

static int apply_all(void)
{
	int i, ret = 0;

	lockdep_assert_held(&bus_lock);

	for (i = 0; i < NUM_BUSES; i++)
		if (buses[i])
			ret = bus_apply(buses[i]) ?: ret;

	return ret;
}

static bool floors_lowered(void)
{
	int i;

	for (i = 0; i < NUM_BUSES; i++)
		if (floors[i] != RATE_MAX)
			return true;

	return false;
}

static int floor_check(unsigned int index, u32 khz)
{
	if (khz < RATE_KEEP_ALIVE || khz > RATE_MAX)
		return -EINVAL;
	if (khz == RATE_MAX || low_ok)
		return 0;

	/* Only the memory is safe to lower without knowing the consumers, and not below the display level. */
	return index == BUS_BIMC && khz >= BIMC_GUARD ? 0 : -EPERM;
}

static void trial_arm(void)
{
	lockdep_assert_held(&bus_lock);

	trial = live && trial_s && floors_lowered();
	if (trial)
		mod_delayed_work(system_percpu_wq, &trial_work, secs_to_jiffies(trial_s));
	else
		cancel_delayed_work(&trial_work);
}

static void trial_expired(struct work_struct *work)
{
	int i;

	guard(mutex)(&bus_lock);

	/* keep=1 or a new floor may have come in while this was waiting for the lock. */
	if (!live || !trial || delayed_work_pending(&trial_work))
		return;

	trial = false;
	for (i = 0; i < NUM_BUSES; i++)
		floors[i] = RATE_MAX;
	trials_expired++;
	pr_info("trial over without keep=1, floors are back at the maximum\n");
	apply_all();
}

static int floor_set(const char *val, const struct kernel_param *kp)
{
	u32 *floor = kp->arg;
	unsigned int index = floor - floors;
	u32 khz, old;
	int ret;

	if (index >= NUM_BUSES)
		return -EINVAL;

	if (sysfs_streq(val, "max"))
		khz = RATE_MAX;
	else if (kstrtou32(val, 0, &khz))
		return -EINVAL;

	guard(mutex)(&bus_lock);

	/* Before the providers are up this only stores the value. sm6375_init() checks it. */
	if (!live) {
		*floor = khz;
		return 0;
	}

	if (fault && khz != RATE_MAX)
		return -EIO;
	ret = floor_check(index, khz);
	if (ret)
		return ret;

	old = *floor;
	*floor = khz;
	ret = bus_apply(buses[index]);
	/* An unchanged floor does not restart the trial, a confirmed one stays confirmed. */
	if (khz != old)
		trial_arm();

	return ret;
}

static int floor_get(char *buf, const struct kernel_param *kp)
{
	u32 khz = READ_ONCE(*(u32 *)kp->arg);

	return khz == RATE_MAX ? sysfs_emit(buf, "max\n") : sysfs_emit(buf, "%u\n", khz);
}

static const struct kernel_param_ops floor_ops = { .set = floor_set, .get = floor_get };

module_param_cb(floor_bimc, &floor_ops, &floors[BUS_BIMC], 0644);
MODULE_PARM_DESC(floor_bimc, "Lowest memory clock in kHz or 'max' (default)");
module_param_cb(floor_snoc, &floor_ops, &floors[BUS_SNOC], 0644);
MODULE_PARM_DESC(floor_snoc, "Lowest system bus clock in kHz or 'max' (default), needs low_ok=1");
module_param_cb(floor_cnoc, &floor_ops, &floors[BUS_CNOC], 0644);
MODULE_PARM_DESC(floor_cnoc, "Lowest configuration bus clock in kHz or 'max' (default), needs low_ok=1");
module_param_cb(floor_mmrt, &floor_ops, &floors[BUS_MMRT], 0644);
MODULE_PARM_DESC(floor_mmrt, "Lowest real-time multimedia bus clock in kHz or 'max' (default), needs low_ok=1");
module_param_cb(floor_mmnrt, &floor_ops, &floors[BUS_MMNRT], 0644);
MODULE_PARM_DESC(floor_mmnrt, "Lowest other multimedia bus clock in kHz or 'max' (default), needs low_ok=1");
module_param_cb(floor_qup, &floor_ops, &floors[BUS_QUP], 0644);
MODULE_PARM_DESC(floor_qup, "Lowest serial engine core clock in kHz or 'max' (default), needs low_ok=1");

static int keep_set(const char *val, const struct kernel_param *kp)
{
	bool keep;
	int ret;

	ret = kstrtobool(val, &keep);
	if (ret)
		return ret;

	guard(mutex)(&bus_lock);
	if (keep) {
		trial = false;
		cancel_delayed_work(&trial_work);
	} else {
		trial_arm();
	}

	return 0;
}

static int keep_get(char *buf, const struct kernel_param *kp)
{
	return sysfs_emit(buf, "%d\n", !READ_ONCE(trial));
}

static const struct kernel_param_ops keep_ops = { .set = keep_set, .get = keep_get };

module_param_cb(keep, &keep_ops, NULL, 0644);
MODULE_PARM_DESC(keep, "Write 1 to confirm the current floors, 0 to start the trial again");

static int trial_set(const char *val, const struct kernel_param *kp)
{
	return param_set_uint_minmax(val, kp, 0, TRIAL_MAX_S);
}

static const struct kernel_param_ops trial_ops = { .set = trial_set, .get = param_get_uint };

module_param_cb(trial_s, &trial_ops, &trial_s, 0644);
MODULE_PARM_DESC(trial_s, "Seconds until an unconfirmed lower floor is taken back, 0 = never (default 30)");
module_param(low_ok, bool, 0644);
MODULE_PARM_DESC(low_ok, "Allow a memory floor below 681000 kHz and floors on the other buses");
module_param(sleep_follow, bool, 0644);
MODULE_PARM_DESC(sleep_follow, "During system sleep, request only what the consumers vote for in the sleep set");

static const struct sm6375_bus_desc sm6375_bimc = {
	.name = "bimc",
	.index = BUS_BIMC,
	.clk = &bimc_clk,
	.nodes = sm6375_bimc_nodes,
	.num_nodes = ARRAY_SIZE(sm6375_bimc_nodes),
	.ab_coeff = 151,
};

static const struct sm6375_bus_desc sm6375_snoc = {
	.name = "snoc",
	.index = BUS_SNOC,
	.clk = &bus_2_clk,
	.nodes = sm6375_snoc_nodes,
	.num_nodes = ARRAY_SIZE(sm6375_snoc_nodes),
};

static const struct sm6375_bus_desc sm6375_cnoc = {
	.name = "cnoc",
	.index = BUS_CNOC,
	.clk = &bus_1_clk,
	.nodes = sm6375_cnoc_nodes,
	.num_nodes = ARRAY_SIZE(sm6375_cnoc_nodes),
};

static const struct sm6375_bus_desc sm6375_mmrt_virt = {
	.name = "mmrt",
	.index = BUS_MMRT,
	.clk = &mmaxi_1_clk,
	.nodes = sm6375_mmrt_virt_nodes,
	.num_nodes = ARRAY_SIZE(sm6375_mmrt_virt_nodes),
	.ab_coeff = 142,
};

static const struct sm6375_bus_desc sm6375_mmnrt_virt = {
	.name = "mmnrt",
	.index = BUS_MMNRT,
	.clk = &mmaxi_0_clk,
	.nodes = sm6375_mmnrt_virt_nodes,
	.num_nodes = ARRAY_SIZE(sm6375_mmnrt_virt_nodes),
	.ab_coeff = 142,
};

static const struct sm6375_bus_desc sm6375_clk_virt = {
	.name = "qup",
	.index = BUS_QUP,
	.clk = &qup_clk,
	.nodes = sm6375_clk_virt_nodes,
	.num_nodes = ARRAY_SIZE(sm6375_clk_virt_nodes),
};

/* Every index of the binding has a node. */
static_assert(ARRAY_SIZE(sm6375_bimc_nodes) == SLAVE_BIMC_SNOC + 1);
static_assert(ARRAY_SIZE(sm6375_snoc_nodes) == SLAVE_SNOC_NRT + 1);
static_assert(ARRAY_SIZE(sm6375_cnoc_nodes) == SLAVE_VSENSE_CTRL_CFG + 1);
static_assert(ARRAY_SIZE(sm6375_mmrt_virt_nodes) == SLAVE_MDP_PORT0_SNOC + 1);
static_assert(ARRAY_SIZE(sm6375_mmnrt_virt_nodes) == SLAVE_VIDEO_PROC_SNOC + 1);
static_assert(ARRAY_SIZE(sm6375_clk_virt_nodes) == SLAVE_QUP_CORE_1 + 1);

static struct sm6375_bus *to_bus(struct icc_provider *provider)
{
	return container_of(provider, struct sm6375_bus, provider);
}

static void sm6375_pre_aggregate(struct icc_node *node)
{
	struct qcom_icc_node *qn = node->data;
	int ctx;

	for (ctx = 0; ctx < NUM_CTX; ctx++) {
		qn->sum_avg[ctx] = 0;
		qn->max_peak[ctx] = 0;
	}
}

static int sm6375_aggregate(struct icc_node *node, u32 tag, u32 avg_bw, u32 peak_bw, u32 *agg_avg, u32 *agg_peak)
{
	struct qcom_icc_node *qn = node->data;
	int ctx;

	if (!tag)
		tag = RPM_ALWAYS_TAG;

	for (ctx = 0; ctx < NUM_CTX; ctx++) {
		if (tag & BIT(ctx)) {
			qn->sum_avg[ctx] += avg_bw;
			qn->max_peak[ctx] = max_t(u64, qn->max_peak[ctx], peak_bw);
		}
	}

	*agg_avg += avg_bw;
	*agg_peak = max(*agg_peak, peak_bw);

	return 0;
}

static u32 sm6375_node_rate(const struct sm6375_bus_desc *desc, const struct qcom_icc_node *qn, int ctx)
{
	u64 avg = qcom_bw_div(qn->sum_avg[ctx], qn->channels);

	if (desc->ab_coeff)
		avg = qcom_bw_div(avg * desc->ab_coeff, 100);

	return min_t(u64, qcom_bw_div(max(avg, qn->max_peak[ctx]), qn->buswidth), RATE_MAX);
}

/* Called with icc_bw_lock held, which keeps the sums of all nodes still. */
static int sm6375_set(struct icc_node *src, struct icc_node *dst)
{
	struct sm6375_bus *bus = to_bus(src->provider);
	u32 rate[NUM_CTX] = { 0 };
	struct icc_node *node;
	int ctx;

	list_for_each_entry(node, &src->provider->nodes, node_list)
		for (ctx = 0; ctx < NUM_CTX; ctx++)
			rate[ctx] = max(rate[ctx], sm6375_node_rate(bus->desc, node->data, ctx));

	guard(mutex)(&bus_lock);
	memcpy(bus->vote, rate, sizeof(rate));

	return bus_apply(bus);
}

/* Without this the framework would vote INT_MAX for each new node. The floor does that job here. */
static int sm6375_get_bw(struct icc_node *node, u32 *avg, u32 *peak)
{
	*avg = 0;
	*peak = 0;

	return 0;
}

static struct icc_node_data *sm6375_xlate(const struct of_phandle_args *spec, void *data)
{
	static atomic_t pinned = ATOMIC_INIT(0);
	struct icc_node_data *ndata;

	ndata = qcom_icc_xlate_extended(spec, data);
	/* The framework takes no module reference for a path, so stay loaded once a driver uses one. */
	if (!IS_ERR(ndata) && !atomic_xchg(&pinned, 1))
		__module_get(THIS_MODULE);

	return ndata;
}

static int sm6375_icc_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	const struct sm6375_bus_desc *desc;
	struct icc_onecell_data *data;
	struct sm6375_bus *bus;
	struct icc_node *node;
	size_t i, j;
	int ret;

	if (!qcom_icc_rpm_smd_available())
		return -EPROBE_DEFER;

	desc = device_get_match_data(dev);
	if (!desc || desc->index >= NUM_BUSES)
		return -EINVAL;

	bus = devm_kzalloc(dev, sizeof(*bus), GFP_KERNEL);
	data = devm_kzalloc(dev, struct_size(data, nodes, desc->num_nodes), GFP_KERNEL);
	if (!bus || !data)
		return -ENOMEM;

	data->num_nodes = desc->num_nodes;
	bus->desc = desc;
	/* clk-smd-rpm requested this in both sets when it probed, and nothing has changed it since. */
	bus->sent[QCOM_SMD_RPM_ACTIVE_STATE] = RATE_MAX;
	bus->sent[QCOM_SMD_RPM_SLEEP_STATE] = RATE_MAX;

	bus->provider.dev = dev;
	bus->provider.set = sm6375_set;
	bus->provider.pre_aggregate = sm6375_pre_aggregate;
	bus->provider.aggregate = sm6375_aggregate;
	bus->provider.get_bw = sm6375_get_bw;
	bus->provider.xlate_extended = sm6375_xlate;
	bus->provider.data = data;
	icc_provider_init(&bus->provider);

	for (i = 0; i < desc->num_nodes; i++) {
		struct qcom_icc_node *qn = desc->nodes[i];

		if (WARN_ON(!qn || !qn->buswidth || !qn->channels)) {
			ret = -EINVAL;
			goto err_nodes;
		}

		node = icc_node_create(qn->id);
		if (IS_ERR(node)) {
			ret = PTR_ERR(node);
			goto err_nodes;
		}

		node->name = qn->name;
		node->data = qn;
		sm6375_pre_aggregate(node);
		icc_node_add(node, &bus->provider);
		data->nodes[i] = node;

		for (j = 0; j < qn->num_links; j++) {
			ret = icc_link_create(node, qn->links[j]);
			if (ret)
				goto err_nodes;
		}
	}

	scoped_guard(mutex, &bus_lock) {
		if (buses[desc->index]) {
			ret = -EBUSY;
			goto err_nodes;
		}
		buses[desc->index] = bus;
	}

	ret = icc_provider_register(&bus->provider);
	if (ret)
		goto err_bus;

	platform_set_drvdata(pdev, bus);

	scoped_guard(mutex, &bus_lock) {
		if (++num_buses == NUM_BUSES) {
			live = true;
			apply_all();
			trial_arm();
			pr_info("%d buses, floors %s\n", NUM_BUSES, floors_lowered() ? "lowered" : "at the maximum");
		}
	}

	return 0;

err_bus:
	scoped_guard(mutex, &bus_lock)
		buses[desc->index] = NULL;
err_nodes:
	icc_nodes_remove(&bus->provider);

	return ret;
}

/* Back to the state clk-smd-rpm left behind. */
static void sm6375_restore(void)
{
	scoped_guard(mutex, &bus_lock) {
		live = false;
		if (apply_all())
			pr_err("could not restore the maximum on every bus\n");
	}
	cancel_delayed_work_sync(&trial_work);
}

static void sm6375_icc_remove(struct platform_device *pdev)
{
	struct sm6375_bus *bus = platform_get_drvdata(pdev);

	sm6375_restore();
	scoped_guard(mutex, &bus_lock) {
		buses[bus->desc->index] = NULL;
		num_buses--;
	}
	icc_provider_deregister(&bus->provider);
	icc_nodes_remove(&bus->provider);
}

static void sm6375_icc_shutdown(struct platform_device *pdev)
{
	sm6375_restore();
}

static int sm6375_icc_suspend_late(struct device *dev)
{
	struct sm6375_bus *bus = dev_get_drvdata(dev);

	guard(mutex)(&bus_lock);
	bus->suspended = true;
	/* A failure has already put the maximum back. It is no reason to refuse to sleep. */
	bus_apply(bus);

	return 0;
}

static int sm6375_icc_resume_early(struct device *dev)
{
	struct sm6375_bus *bus = dev_get_drvdata(dev);

	guard(mutex)(&bus_lock);
	bus->suspended = false;
	bus_apply(bus);

	return 0;
}

static const struct dev_pm_ops sm6375_icc_pm = {
	LATE_SYSTEM_SLEEP_PM_OPS(sm6375_icc_suspend_late, sm6375_icc_resume_early)
};

static const struct of_device_id sm6375_icc_of_match[] = {
	{ .compatible = "qcom,sm6375-bimc", .data = &sm6375_bimc },
	{ .compatible = "qcom,sm6375-clk-virt", .data = &sm6375_clk_virt },
	{ .compatible = "qcom,sm6375-cnoc", .data = &sm6375_cnoc },
	{ .compatible = "qcom,sm6375-mmnrt-virt", .data = &sm6375_mmnrt_virt },
	{ .compatible = "qcom,sm6375-mmrt-virt", .data = &sm6375_mmrt_virt },
	{ .compatible = "qcom,sm6375-snoc", .data = &sm6375_snoc },
	{ }
};
/* No MODULE_DEVICE_TABLE: it must be loaded by hand, not by udev. */

static struct platform_driver sm6375_icc_driver = {
	.probe = sm6375_icc_probe,
	.remove = sm6375_icc_remove,
	.shutdown = sm6375_icc_shutdown,
	.driver = {
		.name = "icc-sm6375",
		.of_match_table = sm6375_icc_of_match,
		.pm = pm_sleep_ptr(&sm6375_icc_pm),
		.suppress_bind_attrs = true,
	},
};

static int state_show(struct seq_file *s, void *unused)
{
	int i;

	guard(mutex)(&bus_lock);

	seq_printf(s, "live %d  fault %d  low_ok %d  sleep_follow %d  trial %s  trials_expired %u\n", live, fault, low_ok,
		   sleep_follow, trial ? "running" : "off", trials_expired);
	seq_puts(s, "kHz         floor  vote_active   vote_sleep  sent_active   sent_sleep\n");
	for (i = 0; i < NUM_BUSES; i++) {
		if (!buses[i])
			continue;
		seq_printf(s, "%-6s %10u  %11u  %11u  %11u  %11u\n", buses[i]->desc->name, floors[i],
			   buses[i]->vote[QCOM_SMD_RPM_ACTIVE_STATE], buses[i]->vote[QCOM_SMD_RPM_SLEEP_STATE],
			   buses[i]->sent[QCOM_SMD_RPM_ACTIVE_STATE], buses[i]->sent[QCOM_SMD_RPM_SLEEP_STATE]);
	}

	return 0;
}
DEFINE_SHOW_ATTRIBUTE(state);

static int overlay_id;

#ifdef MODULE
extern const u8 __dtbo_tab_icc_begin[], __dtbo_tab_icc_end[];
extern const u8 __dtbo_tab_icc_votes_begin[], __dtbo_tab_icc_votes_end[];
extern const u8 __dtbo_tab_icc_cpu_begin[], __dtbo_tab_icc_cpu_end[];
extern const u8 __dtbo_tab_icc_votes_cpu_begin[], __dtbo_tab_icc_votes_cpu_end[];

static bool votes;
module_param(votes, bool, 0444);
MODULE_PARM_DESC(votes, "Also give the display and the GPU their paths; load before msm.ko");
static bool cpu_monitor;
module_param(cpu_monitor, bool, 0444);
MODULE_PARM_DESC(cpu_monitor, "Also add the CPU bandwidth monitor (icc-bwmon.ko), which has never run on this tablet");

/* The display driver looks for its paths only once, when it binds. */
static bool display_is_bound(void)
{
	struct device_node *np = of_find_compatible_node(NULL, NULL, "qcom,sm6375-mdss");
	struct platform_device *pdev = np ? of_find_device_by_node(np) : NULL;
	bool bound = pdev && device_is_bound(&pdev->dev);

	of_node_put(np);
	if (pdev)
		put_device(&pdev->dev);

	return bound;
}

static int sm6375_add_nodes(void)
{
	static const struct {
		const u8 *begin, *end;
	} overlays[2][2] = {
		{
			{ __dtbo_tab_icc_begin, __dtbo_tab_icc_end },
			{ __dtbo_tab_icc_cpu_begin, __dtbo_tab_icc_cpu_end },
		}, {
			{ __dtbo_tab_icc_votes_begin, __dtbo_tab_icc_votes_end },
			{ __dtbo_tab_icc_votes_cpu_begin, __dtbo_tab_icc_votes_cpu_end },
		},
	};
	const u8 *begin = overlays[votes][cpu_monitor].begin;
	const u8 *end = overlays[votes][cpu_monitor].end;
	struct device_node *np;
	int ret;

	/* A device tree that already has the nodes needs no overlay. */
	np = of_find_compatible_node(NULL, NULL, "qcom,sm6375-bimc");
	if (np) {
		of_node_put(np);
		return 0;
	}

	if (votes && display_is_bound()) {
		pr_err("votes=1 comes too late, msm.ko is already running\n");
		return -EBUSY;
	}

	ret = of_overlay_fdt_apply(begin, end - begin, &overlay_id, NULL);
	if (ret) {
		pr_err("device tree update failed: %d\n", ret);
		return ret;
	}
	/* The probes ran inside the call above. */
	if (!live) {
		pr_err("only %u of %d buses came up\n", num_buses, NUM_BUSES);
		return -ENODEV;
	}

	return 0;
}
#else
/* Built in, the nodes have to be in the device tree of the boot image. */
static int sm6375_add_nodes(void)
{
	return 0;
}
#endif

static int __init sm6375_init(void)
{
	int i, ret;

	if (!of_machine_is_compatible("qcom,sm6375"))
		return -ENODEV;

	for (i = 0; i < NUM_BUSES; i++) {
		ret = floor_check(i, floors[i]);
		if (ret) {
			pr_err("floor %d of %u kHz refused\n", i, floors[i]);
			return ret;
		}
	}

	ret = platform_driver_register(&sm6375_icc_driver);
	if (ret)
		return ret;

	ret = sm6375_add_nodes();
	if (ret) {
		if (overlay_id)
			of_overlay_remove(&overlay_id);
		platform_driver_unregister(&sm6375_icc_driver);
		return ret;
	}

	debug_dir = debugfs_create_dir("icc_sm6375", NULL);
	debugfs_create_file("state", 0444, debug_dir, NULL, &state_fops);

	return 0;
}
module_init(sm6375_init);

static void __exit sm6375_exit(void)
{
	debugfs_remove_recursive(debug_dir);
	sm6375_restore();
	platform_driver_unregister(&sm6375_icc_driver);
	if (overlay_id)
		of_overlay_remove(&overlay_id);
}
module_exit(sm6375_exit);

MODULE_DESCRIPTION("Qualcomm SM6375 interconnect provider with adjustable floors");
MODULE_LICENSE("GPL");
