// SPDX-License-Identifier: GPL-2.0
/*
 * Charge voltage control for the SUNCORE CX25890H on the Galaxy Tab A9+ (SM-X210).
 *
 * The chip charges on its own. The code can raise the charge voltage limit from about 4.2 V to 4.272 V at a normal battery
 * temperature, but that is switched off in this version, see "arm" below. The driver then only reads the limit, and at most
 * lowers one that the bootloader left too high.
 *
 * It stops charging while the battery is below 1 C or at 52 C and above, as Samsung's kernel does, or while
 * its temperature is unknown for a minute. This is on by default (guard=1) and only ever changes the charge enable bit.
 *
 * It also tells the rest of the system at once when power is plugged in or removed. The chip pulls its interrupt line for
 * that. This part only reads.
 *
 * The driver does not set currents and does not touch USB power output.
 */

#include <linux/bitfield.h>
#include <linux/gpio/consumer.h>
#include <linux/gpio/machine.h>
#include <linux/i2c.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/pm.h>
#include <linux/power_supply.h>
#include <linux/regmap.h>
#include <linux/timekeeping.h>
#include <linux/workqueue.h>

#define REG_WD_RST		0x03
#define   WD_RST		BIT(6)
#define   CHG_ENABLE		BIT(4)
#define REG_VREG		0x06
#define   VREG_MASK		GENMASK(7, 2)
#define REG_TIMER		0x07
#define   WATCHDOG_MASK		GENMASK(5, 4)
#define   WATCHDOG_160S		3
#define REG_STATUS		0x0b
#define   POWER_GOOD		BIT(2)
#define REG_FAULT		0x0c
#define   FAULT_CHRG_BAT_NTC	GENMASK(5, 0)
#define REG_ID			0x14
#define   ID_PN_MASK		GENMASK(5, 3)
#define   ID_PN_CX25890H	3
#define REG_LAST		REG_ID

/* Limit in mV = 3840 + 16 * code. These are the only two values the driver can write. */
#define VREG_MV(code)		(3840 + 16 * (code))
#define VREG_SAFE		22	/* 4192 mV */
#define VREG_RAISED		27	/* 4272 mV */

#define POLL_S			10
#define SETTLE_MS		150	/* look again this long after the last interrupt */
#define LATE_S			60	/* a longer gap between two checks means the readings are old */
#define FROZEN_S		300	/* a live gauge does not repeat the same three values this long */
#define GOOD_READINGS		3

/* Tenths of a degree. Samsung's normal zone is 12 to 45 degrees. Enter it later than Samsung, leave it at its edge. */
#define TEMP_ENTER_MIN		150
#define TEMP_ENTER_MAX		420
#define TEMP_STAY_MIN		120
#define TEMP_STAY_MAX		450

/* Samsung stops below 1 C and from 52 C, and starts again 2 C further inside. */
#define TEMP_STOP_COLD		10
#define TEMP_STOP_HOT		520
#define TEMP_STOP_HYST		20
/* Nobody watches during sleep, so do not go to sleep charging close to an edge. */
#define TEMP_SLEEP_MIN		50
#define TEMP_SLEEP_MAX		450
#define NO_READING_MAX		6	/* checks in a row, one minute */

#define VBAT_TRIP_UV		((VREG_MV(VREG_RAISED) + 30) * 1000)

/*
 * Raising the limit was tried on one tablet only. It is switched off here and there is no option for it: nobody should turn
 * on a higher charge voltage for a battery without testing that battery.
 */
static const bool arm;

static bool guard = true;
module_param(guard, bool, 0444);
MODULE_PARM_DESC(guard, "1 = stop charging when the battery is too cold or too hot (default)");

/* Checked in addition to the real temperature, so it can cause a stop but can never hide one. */
static int test_temp = 250;
module_param(test_temp, int, 0644);
MODULE_PARM_DESC(test_temp, "second temperature in 0.1 C, to test the stop without heating the battery (default 250)");

struct cx25890h {
	struct device *dev;
	struct regmap *map;
	struct delayed_work work;
	struct delayed_work settle;
	struct power_supply *charger;
	int irq;
	bool online;
	unsigned int old_watchdog;
	bool raised;
	bool tripped;		/* something was wrong: stay at the safe limit until the module is loaded again */
	bool stopped;		/* charging is switched off by the guard */
	int no_reading;
	int good;
	int temp, uv, ua;	/* last gauge readings */
	time64_t polled, changed;
};

static int cx_write_vreg(struct cx25890h *cx, unsigned int code)
{
	unsigned int val;
	int ret, i;

	for (i = 0; i < 3; i++) {
		ret = regmap_update_bits(cx->map, REG_VREG, VREG_MASK, FIELD_PREP(VREG_MASK, code));
		if (!ret)
			ret = regmap_read(cx->map, REG_VREG, &val);
		if (!ret && FIELD_GET(VREG_MASK, val) == code)
			return 0;
	}
	dev_err(cx->dev, "could not set the limit to %u mV (%d)\n", VREG_MV(code), ret);
	return ret ?: -EIO;
}

static int cx_feed_watchdog(struct cx25890h *cx)
{
	return regmap_write_bits(cx->map, REG_WD_RST, WD_RST, WD_RST);
}

/*
 * When its watchdog runs out, the chip goes back to its built-in settings, which also switches charging on again. So the
 * watchdog is off while the guard has stopped charging. Seen on the tablet: the bootloader leaves a limit of 4448 mV and a
 * 40 s watchdog behind, and the limit falls back to 4208 mV by itself.
 */
static int cx_idle_watchdog(struct cx25890h *cx)
{
	return regmap_update_bits(cx->map, REG_TIMER, WATCHDOG_MASK,
				  FIELD_PREP(WATCHDOG_MASK, cx->stopped ? 0 : cx->old_watchdog));
}

static int cx_lower(struct cx25890h *cx)
{
	int ret;

	cx->good = 0;
	if (!arm) {
		cx->raised = false;
		return 0;
	}

	/* If this fails, the watchdog stays on and is not fed any more, so the chip should reset itself. */
	ret = cx_write_vreg(cx, VREG_SAFE);
	if (ret) {
		cx->tripped = true;
		return ret;
	}
	cx->raised = false;
	return cx_idle_watchdog(cx);
}

static int cx_raise(struct cx25890h *cx)
{
	unsigned int val;
	int ret;

	/* Set first: if a later step fails, cx_lower() must still run. */
	cx->raised = true;
	if (!arm)
		return 0;

	ret = regmap_update_bits(cx->map, REG_TIMER, WATCHDOG_MASK, FIELD_PREP(WATCHDOG_MASK, WATCHDOG_160S));
	if (!ret)
		ret = regmap_read(cx->map, REG_TIMER, &val);
	if (!ret && FIELD_GET(WATCHDOG_MASK, val) != WATCHDOG_160S)
		ret = -EIO;
	if (!ret)
		ret = cx_feed_watchdog(cx);
	if (!ret)
		ret = cx_write_vreg(cx, VREG_RAISED);
	return ret;
}

/* Returns NULL if the raised limit is still in place, or what is wrong. */
static const char *cx_check_raised(struct cx25890h *cx)
{
	unsigned int val;

	if (!arm)
		return NULL;
	if (regmap_read(cx->map, REG_VREG, &val))
		return "charger does not answer";
	if (FIELD_GET(VREG_MASK, val) != VREG_RAISED)
		return "the chip changed the limit by itself";
	if (cx_feed_watchdog(cx))
		return "watchdog could not be fed";
	return NULL;
}

static int cx_read_gauge(int *temp, int *uv, int *ua)
{
	union power_supply_propval t, v, c;
	struct power_supply *psy;
	int ret = -ENODEV;

	/* Looked up every time, so that a removed gauge counts as a missing temperature. */
	psy = power_supply_get_by_name("battery");
	if (!psy)
		return ret;
	if (psy->desc->type == POWER_SUPPLY_TYPE_BATTERY) {
		ret = power_supply_get_property(psy, POWER_SUPPLY_PROP_TEMP, &t);
		if (!ret)
			ret = power_supply_get_property(psy, POWER_SUPPLY_PROP_VOLTAGE_NOW, &v);
		if (!ret)
			ret = power_supply_get_property(psy, POWER_SUPPLY_PROP_CURRENT_NOW, &c);
	}
	power_supply_put(psy);
	if (ret)
		return ret;

	*temp = t.intval;
	*uv = v.intval;
	*ua = c.intval;
	return 0;
}

static bool cx_temp_bad(int temp, bool stopped)
{
	int margin = stopped ? TEMP_STOP_HYST : 0;

	return temp < TEMP_STOP_COLD + margin || temp >= TEMP_STOP_HOT - margin;
}

static int cx_charge_enable(struct cx25890h *cx, bool on)
{
	unsigned int val;
	int ret, i;

	for (i = 0; i < 3; i++) {
		ret = regmap_update_bits(cx->map, REG_WD_RST, CHG_ENABLE, on ? CHG_ENABLE : 0);
		if (!ret)
			ret = regmap_read(cx->map, REG_WD_RST, &val);
		if (!ret && !!(val & CHG_ENABLE) == on)
			return 0;
	}
	dev_err(cx->dev, "could not switch charging %s (%d)\n", on ? "on" : "off", ret);
	return ret ?: -EIO;
}

/* Runs at every check and writes the bit only if the chip disagrees, so a failed write is tried again. */
static void cx_guard(struct cx25890h *cx)
{
	int temp = 0, uv, ua;
	bool stop;

	if (!guard)
		return;

	if (cx_read_gauge(&temp, &uv, &ua)) {
		if (cx->no_reading < NO_READING_MAX)
			cx->no_reading++;
		stop = cx->stopped || cx->no_reading >= NO_READING_MAX;
	} else {
		cx->no_reading = 0;
		stop = cx_temp_bad(temp, cx->stopped) || cx_temp_bad(READ_ONCE(test_temp), cx->stopped);
	}

	if (cx_charge_enable(cx, !stop) || stop == cx->stopped)
		return;
	cx->stopped = stop;
	if (cx_idle_watchdog(cx))
		dev_err(cx->dev, "could not set the watchdog\n");
	if (cx->no_reading)
		dev_warn(cx->dev, "charging stopped: no battery temperature\n");
	else
		dev_warn(cx->dev, "charging %s (battery %d, test %d, in 0.1 C)\n", stop ? "stopped" : "allowed again",
			 temp, test_temp);
}

/* Returns NULL if this reading allows the raised limit, or the reason why not. */
static const char *cx_objection(struct cx25890h *cx)
{
	time64_t now = ktime_get_boottime_seconds();
	bool late = now - cx->polled > LATE_S;
	int temp, uv, ua;
	unsigned int fault;

	cx->polled = now;

	if (cx_read_gauge(&temp, &uv, &ua))
		return "no battery temperature";
	if (temp != cx->temp || uv != cx->uv || ua != cx->ua) {
		cx->temp = temp;
		cx->uv = uv;
		cx->ua = ua;
		cx->changed = now;
	}

	if (uv > VBAT_TRIP_UV) {
		cx->tripped = true;
		return "battery voltage too high";
	}
	if (cx->tripped)
		return "stopped after an error";
	if (late)
		return "last check too long ago";
	if (now - cx->changed > FROZEN_S)
		return "gauge readings do not change";
	if (temp < (cx->raised ? TEMP_STAY_MIN : TEMP_ENTER_MIN))
		return "battery too cold";
	if (temp >= (cx->raised ? TEMP_STAY_MAX : TEMP_ENTER_MAX))
		return "battery too warm";
	if (regmap_read(cx->map, REG_FAULT, &fault))
		return "charger does not answer";
	if (fault & FAULT_CHRG_BAT_NTC)
		return "charger reports a fault";
	return NULL;
}

static void cx_poll(struct cx25890h *cx)
{
	const char *why = cx_objection(cx);

	if (!why && cx->raised) {
		why = cx_check_raised(cx);
		if (why)
			cx->tripped = true;
	}

	if (why) {
		cx->good = 0;
		if (cx->raised) {
			dev_info(cx->dev, "%slimit back to %d mV: %s (%d.%d C)\n", arm ? "" : "dry run: ",
				 VREG_MV(VREG_SAFE), why, cx->temp / 10, abs(cx->temp % 10));
			cx_lower(cx);
		}
		return;
	}

	if (cx->raised || ++cx->good < GOOD_READINGS)
		return;

	if (cx_raise(cx)) {
		cx->tripped = true;
		cx_lower(cx);
		return;
	}
	dev_info(cx->dev, "%slimit raised to %d mV (%d.%d C)\n", arm ? "" : "dry run: ", VREG_MV(VREG_RAISED),
		 cx->temp / 10, abs(cx->temp % 10));
}

/* Tells the battery driver and user space when power was plugged in or removed. */
static void cx_check_power(struct cx25890h *cx)
{
	unsigned int val;
	bool online;

	if (regmap_read(cx->map, REG_STATUS, &val))
		return;
	online = val & POWER_GOOD;
	if (xchg(&cx->online, online) != online)
		power_supply_changed(cx->charger);
}

static irqreturn_t cx_interrupt(int irq, void *data)
{
	struct cx25890h *cx = data;

	cx_check_power(cx);
	mod_delayed_work(system_wq, &cx->settle, msecs_to_jiffies(SETTLE_MS));
	return IRQ_HANDLED;
}

static void cx_settle(struct work_struct *work)
{
	cx_check_power(container_of(work, struct cx25890h, settle.work));
}

static enum power_supply_property cx_charger_props[] = {
	POWER_SUPPLY_PROP_ONLINE,
};

static int cx_charger_get(struct power_supply *psy, enum power_supply_property psp, union power_supply_propval *val)
{
	struct cx25890h *cx = power_supply_get_drvdata(psy);

	if (psp != POWER_SUPPLY_PROP_ONLINE)
		return -EINVAL;
	val->intval = READ_ONCE(cx->online);
	return 0;
}

static const struct power_supply_desc cx_charger_desc = {
	.name = "charger",
	.type = POWER_SUPPLY_TYPE_MAINS,
	.properties = cx_charger_props,
	.num_properties = ARRAY_SIZE(cx_charger_props),
	.get_property = cx_charger_get,
};

static char *cx_supplied_to[] = { "battery" };

/* Without the interrupt, the check every POLL_S seconds still notices a change. */
static void cx_setup_irq(struct cx25890h *cx)
{
	struct gpio_desc *gpio = devm_gpiod_get(cx->dev, "irq", GPIOD_IN);
	int ret = PTR_ERR_OR_ZERO(gpio);

	if (!ret)
		ret = gpiod_to_irq(gpio);
	if (ret > 0) {
		cx->irq = ret;
		ret = devm_request_threaded_irq(cx->dev, cx->irq, NULL, cx_interrupt,
						IRQF_TRIGGER_FALLING | IRQF_ONESHOT, "cx25890h", cx);
	}
	if (ret) {
		cx->irq = 0;
		dev_warn(cx->dev, "no interrupt (%d), a plug is noticed within %d s\n", ret, POLL_S);
	}
}

static void cx_work(struct work_struct *work)
{
	struct cx25890h *cx = container_of(work, struct cx25890h, work.work);

	cx_check_power(cx);
	cx_guard(cx);
	if (arm)
		cx_poll(cx);
	schedule_delayed_work(&cx->work, POLL_S * HZ);
}

static int cx_stop(struct cx25890h *cx)
{
	cancel_delayed_work_sync(&cx->work);
	return cx_lower(cx);
}

static const struct regmap_config cx_regmap = {
	.reg_bits = 8,
	.val_bits = 8,
	.max_register = REG_LAST,
};

static int cx_probe(struct i2c_client *client)
{
	struct power_supply_config charger = {
		.supplied_to = cx_supplied_to,
		.num_supplicants = ARRAY_SIZE(cx_supplied_to),
	};
	struct device *dev = &client->dev;
	struct cx25890h *cx;
	unsigned int val;
	u8 regs[REG_LAST + 1];
	int ret, i;

	cx = devm_kzalloc(dev, sizeof(*cx), GFP_KERNEL);
	if (!cx)
		return -ENOMEM;
	cx->dev = dev;
	cx->map = devm_regmap_init_i2c(client, &cx_regmap);
	if (IS_ERR(cx->map))
		return PTR_ERR(cx->map);

	ret = regmap_read(cx->map, REG_ID, &val);
	if (ret)
		return dev_err_probe(dev, ret, "no answer\n");
	if (FIELD_GET(ID_PN_MASK, val) != ID_PN_CX25890H)
		return dev_err_probe(dev, -ENODEV, "part number %lu is not a CX25890H\n", FIELD_GET(ID_PN_MASK, val));

	for (i = 0; i <= REG_LAST; i++) {
		ret = regmap_read(cx->map, i, &val);
		if (ret)
			return ret;
		regs[i] = val;
	}
	dev_info(dev, "registers 00-14: %*ph\n", (int)sizeof(regs), regs);
	dev_info(dev, "limit was %lu mV, %s\n", VREG_MV(FIELD_GET(VREG_MASK, regs[REG_VREG])),
		 arm ? "armed" : "the limit will not be changed");

	cx->old_watchdog = FIELD_GET(WATCHDOG_MASK, regs[REG_TIMER]);
	cx->polled = cx->changed = ktime_get_boottime_seconds();
	INIT_DELAYED_WORK(&cx->work, cx_work);
	i2c_set_clientdata(client, cx);

	/* The bootloader leaves a limit behind that is higher than any that Samsung's kernel uses. Do not wait for the watchdog. */
	if (guard && FIELD_GET(VREG_MASK, regs[REG_VREG]) > VREG_RAISED)
		cx_write_vreg(cx, VREG_SAFE);

	/* A crash may have left charging switched off, so set the bit either way. */
	cx_guard(cx);

	/* Start from a known limit: Android may have left a higher one behind. */
	ret = cx_lower(cx);
	if (ret)
		return ret;

	cx->online = regs[REG_STATUS] & POWER_GOOD;
	INIT_DELAYED_WORK(&cx->settle, cx_settle);
	charger.drv_data = cx;
	cx->charger = devm_power_supply_register(dev, &cx_charger_desc, &charger);
	if (IS_ERR(cx->charger))
		return PTR_ERR(cx->charger);
	cx_setup_irq(cx);

	schedule_delayed_work(&cx->work, POLL_S * HZ);
	return 0;
}

static void cx_remove(struct i2c_client *client)
{
	struct cx25890h *cx = i2c_get_clientdata(client);

	if (cx->irq)
		disable_irq(cx->irq);
	cancel_delayed_work_sync(&cx->settle);
	cx_stop(cx);
	/* The chip keeps the bit without Linux. Left off, a tablet that is switched off would never charge again. */
	if (guard) {
		cx_charge_enable(cx, true);
		cx->stopped = false;
		cx_idle_watchdog(cx);
	}
}

static int cx_suspend(struct device *dev)
{
	struct cx25890h *cx = dev_get_drvdata(dev);
	int ret;

	cancel_delayed_work_sync(&cx->settle);
	ret = cx_stop(cx);

	/* Nobody watches the temperature during sleep, so do not sleep with a raised limit. */
	if (ret) {
		schedule_delayed_work(&cx->work, POLL_S * HZ);
		return ret;
	}
	if (guard && !cx->stopped) {
		int temp, uv, ua;

		if (cx_read_gauge(&temp, &uv, &ua) || temp < TEMP_SLEEP_MIN || temp >= TEMP_SLEEP_MAX) {
			if (!cx_charge_enable(cx, false)) {
				cx->stopped = true;
				cx_idle_watchdog(cx);
			}
		}
	}
	return 0;
}

static int cx_resume(struct device *dev)
{
	struct cx25890h *cx = dev_get_drvdata(dev);

	cx->polled = cx->changed = ktime_get_boottime_seconds();
	schedule_delayed_work(&cx->work, HZ);
	/* The interrupt is off during sleep. */
	schedule_delayed_work(&cx->settle, 0);
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(cx_pm_ops, cx_suspend, cx_resume);

static const struct i2c_device_id cx_id[] = {
	{ "cx25890h" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, cx_id);

static const struct of_device_id cx_of_match[] = {
	{ .compatible = "suncore,cx25890h" },
	{ }
};
MODULE_DEVICE_TABLE(of, cx_of_match);

static struct i2c_driver cx_driver = {
	.driver = {
		.name = "cx25890h-charger",
		.of_match_table = cx_of_match,
		.pm = pm_sleep_ptr(&cx_pm_ops),
	},
	.probe = cx_probe,
	.remove = cx_remove,
	.shutdown = cx_remove,
	.id_table = cx_id,
};

/* The charger is added by hand and not in the device tree, so its interrupt line is named here. From Samsung's tree. */
static struct gpiod_lookup_table cx_gpios = {
	.dev_id = "0-006a",
	.table = {
		GPIO_LOOKUP("500000.pinctrl", 12, "irq", GPIO_ACTIVE_HIGH),
		{ }
	},
};

static int __init cx_init(void)
{
	int ret;

	gpiod_add_lookup_table(&cx_gpios);
	ret = i2c_add_driver(&cx_driver);
	if (ret)
		gpiod_remove_lookup_table(&cx_gpios);
	return ret;
}
module_init(cx_init);

static void __exit cx_exit(void)
{
	i2c_del_driver(&cx_driver);
	gpiod_remove_lookup_table(&cx_gpios);
}
module_exit(cx_exit);

MODULE_DESCRIPTION("Charge voltage control for the SUNCORE CX25890H on the Galaxy Tab A9+");
MODULE_LICENSE("GPL");
