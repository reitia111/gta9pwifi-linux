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
 * With fast=1 it asks a wall charger for 9 V and raises the currents as far as the heat allows. That part is written in Rust,
 * see fc.rs, and this file only calls the kernel for it. By default (fast=0) it does not, and then sets no currents. It never
 * touches USB power output.
 */

#include <linux/backlight.h>
#include <linux/bitfield.h>
#include <linux/gpio/consumer.h>
#include <linux/gpio/machine.h>
#include <linux/i2c.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/pinctrl/consumer.h>
#include <linux/pinctrl/machine.h>
#include <linux/pinctrl/pinconf-generic.h>
#include <linux/platform_device.h>
#include <linux/pm.h>
#include <linux/power_supply.h>
#include <linux/regmap.h>
#include <linux/thermal.h>
#include <linux/timekeeping.h>
#include <linux/unaligned.h>
#include <linux/usb/gadget.h>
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
#define REG_DPDM		0x15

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

static bool fast;
module_param(fast, bool, 0644);
MODULE_PARM_DESC(fast, "1 = ask wall chargers for 9 V and charge faster, 0 = never (default)");

static int fast_s;
module_param(fast_s, int, 0644);
MODULE_PARM_DESC(fast_s, "end fast charging after this many seconds, 0 = no limit (default)");

static bool fast_look;
module_param(fast_look, bool, 0644);
MODULE_PARM_DESC(fast_look, "1 = with fast=1, only list what the charger offers by USB PD and stay at 5 V");

static bool fast_qc;
module_param(fast_qc, bool, 0644);
MODULE_PARM_DESC(fast_qc, "1 = with fast=1, use Quick Charge 2.0 instead of USB PD");

#include "fc.h"

/* What fast charging needs from the kernel. The decisions and their state are in struct cx_fast. */
struct cx_pd_hw {
	struct i2c_client *client;
	struct gpio_desc *gpio;
	struct pinctrl *pins;
	int irq;
	struct delayed_work poll;
	struct mutex lock;	/* the PD chip and struct fc_pd */
};

struct cx25890h {
	struct device *dev;
	struct regmap *map;
	struct delayed_work work;
	struct delayed_work settle;
	struct delayed_work fast_work;
	struct mutex lock;	/* the check and fast charging */
	struct cx_fast fast;
	struct fc_ops ops;
	struct cx_pd_hw pd;
	struct usb_gadget *gadget;	/* set while the USB port is detached */
	enum usb_device_speed old_speed;	/* left over from an earlier connection */
	char trace[320];	/* what the chip reported during an attempt, for one line in the log */
	int trace_len;
	ktime_t trace_start;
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
	/* Fast charging relies on the watchdog and calls this when it is done. */
	if (cx->fast.active)
		return 0;
	return regmap_update_bits(cx->map, REG_TIMER, WATCHDOG_MASK,
				  FIELD_PREP(WATCHDOG_MASK, cx->stopped || cx->fast.no_watchdog ? 0 : cx->old_watchdog));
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

/* The kernel for fast charging, one function for each entry in struct fc_ops. */

static int cx_op_read(void *ctx, u32 reg)
{
	struct cx25890h *cx = ctx;
	unsigned int val;

	return regmap_read(cx->map, reg, &val) ?: (int)val;
}

static int cx_op_update(void *ctx, u32 reg, u32 mask, u32 bits)
{
	struct cx25890h *cx = ctx;

	return regmap_update_bits(cx->map, reg, mask, bits);
}

static int cx_op_feed(void *ctx)
{
	return cx_feed_watchdog(ctx);
}

static int cx_op_idle_watchdog(void *ctx)
{
	return cx_idle_watchdog(ctx);
}

static int cx_op_pd_read(void *ctx, u32 reg, u32 size)
{
	struct cx25890h *cx = ctx;

	return size == 2 ? i2c_smbus_read_word_data(cx->pd.client, reg) : i2c_smbus_read_byte_data(cx->pd.client, reg);
}

static int cx_op_pd_write(void *ctx, u32 reg, u32 val, u32 size)
{
	struct cx25890h *cx = ctx;

	return size == 2 ? i2c_smbus_write_word_data(cx->pd.client, reg, val) :
			   i2c_smbus_write_byte_data(cx->pd.client, reg, val);
}

static int cx_op_pd_read_block(void *ctx, u32 reg, u8 *buf, u32 len)
{
	struct cx25890h *cx = ctx;

	return i2c_smbus_read_i2c_block_data(cx->pd.client, reg, len, buf);
}

static int cx_op_pd_write_block(void *ctx, u32 reg, const u8 *buf, u32 len)
{
	struct cx25890h *cx = ctx;

	return i2c_smbus_write_i2c_block_data(cx->pd.client, reg, len, buf);
}

static void cx_op_pd_lock(void *ctx)
{
	struct cx25890h *cx = ctx;

	mutex_lock(&cx->pd.lock);
}

static void cx_op_pd_unlock(void *ctx)
{
	struct cx25890h *cx = ctx;

	mutex_unlock(&cx->pd.lock);
}

#define PD_POLL_MS		8	/* a charger waits 24 ms for an answer, and a timer tick comes on top */

static void cx_pd_poll(struct work_struct *work)
{
	struct cx25890h *cx = container_of(work, struct cx25890h, pd.poll.work);

	fc_pd_poll(&cx->fast, &cx->ops);
	mod_delayed_work(system_highpri_wq, &cx->pd.poll, msecs_to_jiffies(PD_POLL_MS));
}

static irqreturn_t cx_pd_interrupt(int irq, void *arg)
{
	struct cx25890h *cx = arg;

	if (fc_pd_interrupt(&cx->fast, &cx->ops))
		disable_irq_nosync(irq);
	return IRQ_HANDLED;
}

/* The pin controller ignores a pull-up that is asked for together with the GPIO. So it is set through a pin state. */
static int cx_pd_pull(struct cx_pd_hw *pd, const char *name)
{
	struct pinctrl_state *state = pinctrl_lookup_state(pd->pins, name);

	return IS_ERR(state) ? PTR_ERR(state) : pinctrl_select_state(pd->pins, state);
}

/* Returns 1 if the line is low although the chip has nothing to say. */
static int cx_pd_line(struct cx25890h *cx)
{
	struct cx_pd_hw *pd = &cx->pd;
	int ret;

	pd->gpio = gpiod_get(cx->dev, "pd", GPIOD_IN);
	if (IS_ERR(pd->gpio)) {
		ret = PTR_ERR(pd->gpio);
		pd->gpio = NULL;
		return ret;
	}
	pd->pins = pinctrl_get(cx->dev);
	if (IS_ERR(pd->pins))
		pd->pins = NULL;
	ret = pd->pins ? cx_pd_pull(pd, "pd-on") : -ENODEV;
	if (ret)
		dev_warn(cx->dev, "USB PD chip: no pull-up on the interrupt line (%d)\n", ret);
	usleep_range(1000, 2000);
	if (!gpiod_get_value_cansleep(pd->gpio))
		return 1;
	ret = gpiod_to_irq(pd->gpio);
	if (ret <= 0)
		return ret ?: -ENXIO;
	pd->irq = ret;
	ret = request_threaded_irq(pd->irq, NULL, cx_pd_interrupt, IRQF_TRIGGER_LOW | IRQF_ONESHOT, "cps8851", cx);
	if (ret)
		pd->irq = 0;
	return ret;
}

static int cx_op_pd_hw(void *ctx, enum fc_pd_hw what)
{
	struct cx25890h *cx = ctx;
	struct cx_pd_hw *pd = &cx->pd;
	struct i2c_client *client;

	switch (what) {
	case FC_PD_OPEN:
		client = i2c_new_dummy_device(to_i2c_client(cx->dev)->adapter, 0x4e);
		if (IS_ERR(client))
			return PTR_ERR(client);
		pd->client = client;
		return 0;
	case FC_PD_LINE:
		return cx_pd_line(cx);
	case FC_PD_STUCK:
		dev_warn(cx->dev, "USB PD chip: interrupt line stuck (pin %d, alert %04x mask %04x power %02x fault %02x, maker's %02x %02x %02x), asking every %d ms\n",
			 gpiod_get_value_cansleep(pd->gpio), cx_op_pd_read(cx, 0x10, 2), cx_op_pd_read(cx, 0x12, 2),
			 cx_op_pd_read(cx, 0x1e, 1), cx_op_pd_read(cx, 0x1f, 1), cx_op_pd_read(cx, 0x97, 1),
			 cx_op_pd_read(cx, 0x98, 1), cx_op_pd_read(cx, 0x99, 1), PD_POLL_MS);
		return 0;
	case FC_PD_POLL:
		mod_delayed_work(system_highpri_wq, &pd->poll, 0);
		return 0;
	case FC_PD_QUIET:
		if (pd->irq)
			free_irq(pd->irq, cx);
		pd->irq = 0;
		cancel_delayed_work_sync(&pd->poll);
		return 0;
	case FC_PD_CLOSE:
		if (pd->pins) {
			cx_pd_pull(pd, "pd-off");
			pinctrl_put(pd->pins);
		}
		pd->pins = NULL;
		if (pd->gpio)
			gpiod_put(pd->gpio);
		pd->gpio = NULL;
		i2c_unregister_device(pd->client);
		pd->client = NULL;
		return 0;
	}
	return -EINVAL;
}

static struct usb_gadget *cx_gadget_get(void)
{
	struct device *udc = bus_find_device_by_name(&platform_bus_type, NULL, "4e00000.usb");
	struct device *dev;

	if (!udc)
		return NULL;
	dev = device_find_child_by_name(udc, "gadget.0");
	put_device(udc);
	return dev ? dev_to_usb_gadget(dev) : NULL;
}

/*
 * A computer has talked to the tablet. On a first connection the speed is known before the state changes, so both count.
 * But the controller keeps the speed when the port is reset after an unplug: a speed left over from an earlier connection
 * says nothing. With such a speed the bus reset of a new computer changes the state at once, so nothing is missed.
 */
static int cx_gadget_host(struct cx25890h *cx, struct usb_gadget *gadget)
{
	enum usb_device_speed speed = READ_ONCE(gadget->speed);

	if (speed == USB_SPEED_UNKNOWN)
		WRITE_ONCE(cx->old_speed, speed);
	return READ_ONCE(gadget->state) != USB_STATE_NOTATTACHED || speed != READ_ONCE(cx->old_speed);
}

/* From now on, the speed that is known at this moment belongs to an earlier connection. */
static void cx_gadget_forget(struct cx25890h *cx)
{
	struct usb_gadget *gadget = cx_gadget_get();

	WRITE_ONCE(cx->old_speed, gadget ? READ_ONCE(gadget->speed) : USB_SPEED_UNKNOWN);
	if (gadget)
		put_device(&gadget->dev);
}

static int cx_op_usb(void *ctx, enum fc_usb what)
{
	struct cx25890h *cx = ctx;
	struct usb_gadget *gadget;
	int host;

	switch (what) {
	case FC_USB_HOST:
		gadget = cx_gadget_get();
		if (!gadget)
			return -ENODEV;
		host = cx_gadget_host(cx, gadget);
		put_device(&gadget->dev);
		return host;
	case FC_USB_DETACH:
		if (!cx->gadget)
			cx->gadget = cx_gadget_get();
		if (!cx->gadget)
			return -ENODEV;
		/* Detaching clears the state, so this is the last moment to see a computer that has just come. */
		if (cx_gadget_host(cx, cx->gadget)) {
			put_device(&cx->gadget->dev);
			cx->gadget = NULL;
			return -EBUSY;
		}
		return usb_gadget_disconnect(cx->gadget);
	case FC_USB_DETACHED_HOST:
		return cx->gadget ? cx_gadget_host(cx, cx->gadget) : -ENODEV;
	case FC_USB_ATTACH:
		if (!cx->gadget)
			return 0;
		usb_gadget_connect(cx->gadget);
		put_device(&cx->gadget->dev);
		cx->gadget = NULL;
		return 0;
	}
	return -EINVAL;
}

static void cx_op_sleep(void *ctx, u32 ms)
{
	msleep(ms);
}

static s64 cx_op_now_ms(void *ctx)
{
	return ktime_to_ms(ktime_get());
}

static s64 cx_op_boot_s(void *ctx)
{
	return ktime_get_boottime_seconds();
}

static int cx_op_gauge(void *ctx, struct fc_gauge *gauge)
{
	return cx_read_gauge(&gauge->temp, &gauge->uv, &gauge->ua);
}

/* The other power chip's zone, pmr735a-thermal, always says 37 C and is of no use. */
static const char * const cx_zones[] = {
	"pm6125-thermal", "mdm-core0-thermal",
	"cluster0-thermal", "cluster1-thermal", "cpu6-thermal", "cpu7-thermal", "gpuss0-thermal", "gpuss1-thermal",
};

static int cx_op_zone(void *ctx, u32 which, int *mc)
{
	struct thermal_zone_device *tz;

	if (which >= ARRAY_SIZE(cx_zones))
		return -EINVAL;
	tz = thermal_zone_get_zone_by_name(cx_zones[which]);
	return IS_ERR(tz) ? PTR_ERR(tz) : thermal_zone_get_temp(tz, mc);
}

static bool cx_screen_on(void)
{
	struct backlight_device *bl = backlight_device_get_by_name("gta9p-backlight");
	bool on;

	if (!bl)
		return true;
	on = backlight_get_brightness(bl) > 0;
	put_device(&bl->dev);
	return on;
}

static int cx_op_param(void *ctx, enum fc_param what)
{
	struct cx25890h *cx = ctx;

	switch (what) {
	case FC_FAST:
		return READ_ONCE(fast);
	case FC_FAST_S:
		return READ_ONCE(fast_s);
	case FC_LOOK:
		return READ_ONCE(fast_look);
	case FC_QC:
		return READ_ONCE(fast_qc);
	case FC_TEST_TEMP:
		return READ_ONCE(test_temp);
	case FC_ARM:
		return arm;
	case FC_STOPPED:
		return cx->stopped;
	case FC_ONLINE:
		return READ_ONCE(cx->online);
	case FC_SCREEN:
		return cx_screen_on();
	}
	return 0;
}

static void cx_check_power(struct cx25890h *cx);

static void cx_op_check_power(void *ctx)
{
	cx_check_power(ctx);
}

/* One line with everything the charger offers. "*" is anything but a fixed voltage. */
static void cx_log_offers(struct cx25890h *cx)
{
	struct fc_pd *pd = &cx->fast.pd;
	char text[160] = "";
	int i, len = 0;

	mutex_lock(&cx->pd.lock);
	for (i = 0; i < min_t(int, pd->offers, ARRAY_SIZE(pd->offer)); i++) {
		u32 offer = pd->offer[i];

		if (offer >> 30)
			len += scnprintf(text + len, sizeof(text) - len, " *%08x", offer);
		else
			len += scnprintf(text + len, sizeof(text) - len, " %u mV %u mA;", ((offer >> 10) & 0x3ff) * 50,
					 (offer & 0x3ff) * 10);
	}
	mutex_unlock(&cx->pd.lock);
	dev_info(cx->dev, "USB PD offers (pull-up %d):%s\n", pd->rp, text);
}

/* What an end means for the next attempt, in the order of enum End in fc_charge.rs. */
static const char * const cx_end_text[] = {
	"", ", not again before the next plug", ", not again for an hour", ", not again before the module is reloaded"
};

static void cx_op_log(void *ctx, enum fc_log what, int val)
{
	struct cx25890h *cx = ctx;
	struct cx_fast *f = &cx->fast;

	switch (what) {
	case FC_LOG_LOOKING:
		dev_info(cx->dev, "fast charging: looking at the charger\n");
		break;
	case FC_LOG_DETECTED:
		dev_info(cx->dev, "fast charging: detection says type %d\n", val);
		break;
	case FC_LOG_TRACE:
		dev_info(cx->dev, "fast charging trace (ms, status):%s\n", cx->trace);
		break;
	case FC_LOG_ON:
		dev_info(cx->dev, "fast charging on: %d mV\n", val);
		break;
	case FC_LOG_ENDED:
		dev_info(cx->dev, "fast charging ended at step \"%s\": %s%s\n", f->step, f->why, cx_end_text[val & 3]);
		break;
	case FC_LOG_STUCK_5V:
		dev_err(cx->dev, "fast charging: could not go back to 5 V (%d), trying again\n", val);
		break;
	case FC_LOG_BACK:
		dev_info(cx->dev, "fast charging: back at 5 V\n");
		break;
	case FC_LOG_HARD_RESET:
		dev_info(cx->dev, "fast charging: hard reset, the charger did not go back to 5 V\n");
		break;
	case FC_LOG_CUT:
		dev_warn(cx->dev, "fast charging: cutting the CC line, the charger ignored the hard reset\n");
		break;
	case FC_LOG_NO_LIMIT:
		dev_warn(cx->dev, "input limit could not be put back\n");
		break;
	case FC_LOG_OFFERS:
		cx_log_offers(cx);
		break;
	}
}

static void cx_op_trace(void *ctx, enum fc_trace what, int val)
{
	struct cx25890h *cx = ctx;
	int room = sizeof(cx->trace) - cx->trace_len;
	char text[24] = "";

	switch (what) {
	case FC_TRACE_BEGIN:
		cx->trace_len = 0;
		cx->trace[0] = 0;
		cx->trace_start = ktime_get();
		return;
	case FC_TRACE_STATUS:
		/* "!" is no voltage at the plug. */
		scnprintf(text, sizeof(text), "%02x%s", val & 0xff, val >> 8 ? "" : "!");
		break;
	case FC_TRACE_MV:
		scnprintf(text, sizeof(text), "%dmV", val);
		break;
	case FC_TRACE_LIMIT:
		scnprintf(text, sizeof(text), "limit %d", val);
		break;
	case FC_TRACE_DETECT:
		strscpy(text, "detect");
		break;
	case FC_TRACE_GREETING:
		strscpy(text, "greeting");
		break;
	case FC_TRACE_RESET:
		strscpy(text, "reset");
		break;
	case FC_TRACE_ASK:
		strscpy(text, "9V?");
		break;
	}
	/* Leave out what does not fit as a whole. */
	if (room >= 24)
		cx->trace_len += scnprintf(cx->trace + cx->trace_len, room, " +%lld %s",
					   ktime_ms_delta(ktime_get(), cx->trace_start), text);
}

static const struct fc_ops cx_fc_ops = {
	.read = cx_op_read,
	.update = cx_op_update,
	.feed = cx_op_feed,
	.idle_watchdog = cx_op_idle_watchdog,
	.pd_read = cx_op_pd_read,
	.pd_write = cx_op_pd_write,
	.pd_read_block = cx_op_pd_read_block,
	.pd_write_block = cx_op_pd_write_block,
	.pd_lock = cx_op_pd_lock,
	.pd_unlock = cx_op_pd_unlock,
	.pd_hw = cx_op_pd_hw,
	.usb = cx_op_usb,
	.sleep = cx_op_sleep,
	.now_ms = cx_op_now_ms,
	.boot_s = cx_op_boot_s,
	.gauge = cx_op_gauge,
	.zone = cx_op_zone,
	.param = cx_op_param,
	.check_power = cx_op_check_power,
	.log = cx_op_log,
	.trace = cx_op_trace,
};

static void cx_fast_work(struct work_struct *work)
{
	struct cx25890h *cx = container_of(work, struct cx25890h, fast_work.work);

	mutex_lock(&cx->lock);
	if (fc_work(&cx->fast, &cx->ops))
		schedule_delayed_work(&cx->fast_work, msecs_to_jiffies(1000));
	mutex_unlock(&cx->lock);
}

/* For sleep and unloading. Returns 0 if the charger is back at 5 V. */
static int cx_fast_stop(struct cx25890h *cx, bool last)
{
	int ret;

	WRITE_ONCE(cx->fast.abort, true);
	cancel_delayed_work_sync(&cx->fast_work);
	mutex_lock(&cx->lock);
	ret = fc_stop(&cx->fast, &cx->ops, last);
	mutex_unlock(&cx->lock);
	WRITE_ONCE(cx->fast.abort, false);
	return ret;
}

static ssize_t fast_status_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct cx25890h *cx = dev_get_drvdata(dev);
	struct cx_fast *f = &cx->fast;

	return sysfs_emit(buf, "%s vbus=%d iin_limit=%d ichg_limit=%d chip_ichg=%d dpm=%02x batt=%d temp=%d board=%d type=%u pd=%d/%d%s heat=%d+%d/%d soc=%d screen=%d level=%d why=%s\n",
			  f->on ? "on" : f->active ? "busy" : f->tried || f->tripped ? "ended" : "off", f->vbus, f->iin, f->ichg, f->ichgr, f->dpm, f->ua / 1000,
			  f->temp, f->board, f->type, f->pd.mv, f->pd.ma, f->pd.polling ? "(polled)" : "",
			  f->avg, f->avg - f->slow, f->target, f->soc, f->screen, f->set, f->why ?: "-");
}
static DEVICE_ATTR_RO(fast_status);

static struct attribute *cx_attrs[] = {
	&dev_attr_fast_status.attr,
	NULL
};
ATTRIBUTE_GROUPS(cx);

/* Tells the battery driver and user space when power was plugged in or removed. */
static void cx_check_power(struct cx25890h *cx)
{
	struct cx_fast *f = &cx->fast;
	unsigned int val;
	bool online;

	/* The chip reports no power while fast charging makes it look at the charger again. That is checked there. */
	if (READ_ONCE(f->quiet) || regmap_read(cx->map, REG_STATUS, &val))
		return;
	online = val & POWER_GOOD;
	if (xchg(&cx->online, online) == online)
		return;
	/* Not when power comes: a computer may be connecting already. */
	if (!online)
		cx_gadget_forget(cx);
	fc_new_plug(f, &cx->ops);
	if (READ_ONCE(f->on))
		mod_delayed_work(system_percpu_wq, &cx->fast_work, 0);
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

	mutex_lock(&cx->lock);
	cx_check_power(cx);
	if (!cx->online && cx->fast.no_watchdog) {
		cx->fast.no_watchdog = false;
		cx_idle_watchdog(cx);
	}
	cx_guard(cx);
	if (arm)
		cx_poll(cx);
	if (fc_poll(&cx->fast, &cx->ops))
		mod_delayed_work(system_percpu_wq, &cx->fast_work, 0);
	mutex_unlock(&cx->lock);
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
	.max_register = REG_DPDM,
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
	cx->fast.plugged = cx->polled;
	cx_gadget_forget(cx);
	mutex_init(&cx->lock);
	mutex_init(&cx->pd.lock);
	cx->ops = cx_fc_ops;
	cx->ops.ctx = cx;
	INIT_DELAYED_WORK(&cx->work, cx_work);
	INIT_DELAYED_WORK(&cx->fast_work, cx_fast_work);
	i2c_set_clientdata(client, cx);

	/* The bootloader leaves a limit behind that is higher than any that Samsung's kernel uses. Do not wait for the watchdog. */
	if (guard && FIELD_GET(VREG_MASK, regs[REG_VREG]) > VREG_RAISED)
		cx_write_vreg(cx, VREG_SAFE);

	/* Fast charging may have been cut off by a crash. Never start with something on the data lines. */
	if (!regmap_read(cx->map, REG_DPDM, &val) && val & 0xfc)
		regmap_update_bits(cx->map, REG_DPDM, 0xfc, 0);

	/* A crash may have left charging switched off, so set the bit either way. */
	cx_guard(cx);

	/* Start from a known limit: Android may have left a higher one behind. */
	ret = cx_lower(cx);
	if (ret)
		return ret;

	cx->online = regs[REG_STATUS] & POWER_GOOD;
	INIT_DELAYED_WORK(&cx->settle, cx_settle);
	INIT_DELAYED_WORK(&cx->pd.poll, cx_pd_poll);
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
	cancel_delayed_work_sync(&cx->work);
	/* If this fails, the watchdog is left running and is not fed any more. The USB port comes back in any case. */
	cx_fast_stop(cx, true);
	fc_close(&cx->fast, &cx->ops);
	cx->fast.no_watchdog = false;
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
	cancel_delayed_work_sync(&cx->work);
	ret = cx_fast_stop(cx, false);
	if (!ret)
		ret = cx_stop(cx);

	/* Nobody watches the temperature during sleep, so do not sleep with a raised limit or at 9 V. */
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
	/* It may be another charger now. The USB port was detached during sleep. */
	cx_gadget_forget(cx);
	fc_new_plug(&cx->fast, &cx->ops);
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
		.dev_groups = cx_groups,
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
		GPIO_LOOKUP("500000.pinctrl", 11, "pd", GPIO_ACTIVE_HIGH),
		{ }
	},
};

/* The USB PD chip can only pull its line low. Samsung's tree has a pull-up; as found, the pin pulls down. */
static unsigned long cx_pd_on[] = { PIN_CONF_PACKED(PIN_CONFIG_BIAS_PULL_UP, 1) };
static unsigned long cx_pd_off[] = { PIN_CONF_PACKED(PIN_CONFIG_BIAS_PULL_DOWN, 1) };

static const struct pinctrl_map cx_pins[] = {
	PIN_MAP_CONFIGS_GROUP("0-006a", "pd-on", "500000.pinctrl", "gpio11", cx_pd_on),
	PIN_MAP_CONFIGS_GROUP("0-006a", "pd-off", "500000.pinctrl", "gpio11", cx_pd_off),
};

static int __init cx_init(void)
{
	int ret;

	ret = pinctrl_register_mappings(cx_pins, ARRAY_SIZE(cx_pins));
	if (ret)
		return ret;
	gpiod_add_lookup_table(&cx_gpios);
	ret = i2c_add_driver(&cx_driver);
	if (ret) {
		gpiod_remove_lookup_table(&cx_gpios);
		pinctrl_unregister_mappings(cx_pins);
	}
	return ret;
}
module_init(cx_init);

static void __exit cx_exit(void)
{
	i2c_del_driver(&cx_driver);
	gpiod_remove_lookup_table(&cx_gpios);
	pinctrl_unregister_mappings(cx_pins);
}
module_exit(cx_exit);

MODULE_DESCRIPTION("Charge voltage control for the SUNCORE CX25890H on the Galaxy Tab A9+");
MODULE_LICENSE("GPL");
