// SPDX-License-Identifier: GPL-2.0
/*
 * Headphone jack of the Galaxy Tab A9+ (SM-X210), without a new boot image.
 *
 * gta9pwifi_mics already describes the codec, the RX macro and the RX SoundWire bus, and the codec driver already runs
 * jack detection. This module adds what is missing:
 *  - the headphone link of the sound card (tab-jack.dtso). The card is stopped and started again for that. If it does
 *    not come back, the change is undone, so that speakers and microphones return;
 *  - a volume ceiling, because the codec starts at full level;
 *  - the wake line of the SoundWire bus. The bus stops its clock after 3 s, and then plug events do not get through.
 *
 * It does not access audio registers itself. Bus access goes through the runtime power management of its driver.
 */
#include <linux/delay.h>
#include <linux/interrupt.h>
#include <linux/irqdomain.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/slab.h>
#include <linux/workqueue.h>
#include <sound/control.h>
#include <sound/core.h>
#include <sound/soc.h>

#undef pr_fmt
#define pr_fmt(fmt) "jack: " fmt

extern const u8 __dtbo_tab_jack_begin[], __dtbo_tab_jack_end[];

#define WAKE_GPIO	128	/* "swr_wake_irq" of the stock device tree */
#define BOOT_TIMEOUT_MS	60000
#define LOAD_TIMEOUT_MS	15000
#define STUCK_LIMIT	10

enum { WAKE_OFF, WAKE_IRQ, WAKE_HOLD };

static int wake = WAKE_IRQ;
module_param(wake, int, 0444);
MODULE_PARM_DESC(wake, "Plug detection while idle: 0 = none, 1 = wake line, 2 = keep the bus running (costs battery)");

static struct platform_device *sound, *bus;
static int overlay_id;
static bool have_overlay, bus_held, given_up;
static struct snd_card *prepared;	/* only compared, never followed */
static unsigned long deadline;
static int wake_irq, stuck;
static bool wake_off = true;
static unsigned long wake_armed;

static void supervise(struct work_struct *work);
static void rearm(struct work_struct *work);
static DECLARE_DEFERRABLE_WORK(supervise_work, supervise);
static DECLARE_DELAYED_WORK(rearm_work, rearm);

/* Volume ceilings */

static unsigned int hph_gain = 8, digital_gain = 72;
static bool started;

static int gain_set(const char *val, const struct kernel_param *kp)
{
	unsigned int max = kp->arg == &hph_gain ? 20 : 84;
	int ret = param_set_uint_minmax(val, kp, 1, max);

	if (!ret && READ_ONCE(started)) {
		WRITE_ONCE(prepared, NULL);
		mod_delayed_work(system_percpu_wq, &supervise_work, 0);
	}
	return ret;
}

static const struct kernel_param_ops gain_ops = { .set = gain_set, .get = param_get_uint };
module_param_cb(hph_gain, &gain_ops, &hph_gain, 0644);
MODULE_PARM_DESC(hph_gain, "Codec headphone gain and its ceiling, 1 to 20 (full level). Default 8");
module_param_cb(digital_gain, &gain_ops, &digital_gain, 0644);
MODULE_PARM_DESC(digital_gain, "Digital gain and its ceiling, 1 to 84 (0 dB), 1 dB per step. Default 72");

/* Sets a control to a value and refuses anything higher from then on. */
static int set_ceiling(struct snd_soc_card *card, const char *name, unsigned int value)
{
	struct snd_kcontrol *kctl = snd_soc_card_get_kcontrol(card, name);
	struct snd_ctl_elem_value *v;
	int ret;

	if (!kctl)
		return -ENOENT;
	ret = snd_soc_limit_volume(card, name, value);
	if (ret < 0)
		return ret;
	v = kzalloc(sizeof(*v), GFP_KERNEL);
	if (!v)
		return -ENOMEM;
	v->value.integer.value[0] = value;
	ret = kctl->put(kctl, v);
	if (ret >= 0)
		ret = kctl->get(kctl, v);
	if (ret >= 0 && v->value.integer.value[0] != value)
		ret = -EIO;
	kfree(v);
	return ret < 0 ? ret : 0;
}

/* Tells the ALSA use case file that the headphone output exists and that its volume is limited. */
static int ready_get(struct snd_kcontrol *kctl, struct snd_ctl_elem_value *v)
{
	v->value.integer.value[0] = 1;
	return 0;
}

static const struct snd_kcontrol_new ready_control = {
	.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
	.name = "Tablet Headphone Output",
	.access = SNDRV_CTL_ELEM_ACCESS_READ,
	.info = snd_ctl_boolean_mono_info,
	.get = ready_get,
};

static int prepare_card(struct snd_soc_card *card)
{
	static const struct { const char *name; unsigned int *value; } gains[] = {
		{ "HPHL Volume", &hph_gain },
		{ "HPHR Volume", &hph_gain },
		{ "RX_RX0 Digital Volume", &digital_gain },
		{ "RX_RX1 Digital Volume", &digital_gain },
	};
	int i, ret;

	for (i = 0; i < ARRAY_SIZE(gains); i++) {
		ret = set_ceiling(card, gains[i].name, *gains[i].value);
		if (ret) {
			pr_err("cannot limit %s: %d\n", gains[i].name, ret);
			return ret;
		}
	}
	if (!snd_soc_card_get_kcontrol(card, ready_control.name)) {
		ret = snd_soc_add_card_controls(card, &ready_control, 1);
		if (ret)
			return ret;
	}
	pr_info("headphone output ready, gain %u/20, digital %u/84\n", hph_gain, digital_gain);
	return 0;
}

/* Returns 0 once the card runs and its volume is limited, -EAGAIN while it is not there. */
static int check_card(void)
{
	struct device *dev = &sound->dev;
	struct snd_soc_card *card;
	int ret = -EAGAIN;

	device_lock(dev);
	card = dev->driver ? dev_get_drvdata(dev) : NULL;
	if (card && snd_soc_card_is_instantiated(card)) {
		ret = 0;
		if (READ_ONCE(prepared) != card->snd_card) {
			/* First, so that a new gain written meanwhile is not lost. */
			WRITE_ONCE(prepared, card->snd_card);
			ret = prepare_card(card);
			if (ret)
				WRITE_ONCE(prepared, NULL);
		}
	}
	device_unlock(dev);
	return ret;
}

static bool card_runs(void)
{
	struct device *dev = &sound->dev;
	struct snd_soc_card *card;
	bool runs;

	device_lock(dev);
	card = dev->driver ? dev_get_drvdata(dev) : NULL;
	runs = card && snd_soc_card_is_instantiated(card);
	device_unlock(dev);
	return runs;
}

static bool card_in_use(void)
{
	struct device *dev = &sound->dev;
	struct snd_soc_card *card;
	bool used = false;

	device_lock(dev);
	card = dev->driver ? dev_get_drvdata(dev) : NULL;
	if (card && snd_soc_card_is_instantiated(card)) {
		spin_lock(&card->snd_card->files_lock);
		used = !list_empty(&card->snd_card->files_list);
		spin_unlock(&card->snd_card->files_lock);
	}
	device_unlock(dev);
	return used;
}

static int remove_link(void)
{
	int ret;

	if (!have_overlay)
		return 0;
	device_release_driver(&sound->dev);
	WRITE_ONCE(prepared, NULL);
	ret = of_overlay_remove(&overlay_id);
	if (ret)
		pr_err("cannot undo the device tree change: %d. Restart the tablet\n", ret);
	have_overlay = false;
	ret = device_attach(&sound->dev);
	if (ret < 0)
		pr_err("sound card did not restart: %d. Restart the tablet\n", ret);
	return ret;
}

/* Wake line. Its level only means something while the bus clock is stopped, so it is off while the bus runs. */

static irqreturn_t wake_handler(int irq, void *data)
{
	disable_irq_nosync(irq);
	WRITE_ONCE(wake_off, true);
	stuck = time_before(jiffies, wake_armed + HZ / 2) ? stuck + 1 : 0;

	/* The bus driver then sees the pending codec interrupt and handles it. */
	if (pm_runtime_get_sync(&bus->dev) < 0) {
		pm_runtime_put_noidle(&bus->dev);
		pr_warn_ratelimited("cannot wake the SoundWire bus\n");
	} else {
		pm_runtime_mark_last_busy(&bus->dev);
		pm_runtime_put_autosuspend(&bus->dev);
	}
	if (stuck >= STUCK_LIMIT) {
		pr_warn("wake line is stuck, plug detection now only works while sound is recorded or on headphones. Try wake=2\n");
		return IRQ_HANDLED;
	}
	mod_delayed_work(system_percpu_wq, &rearm_work, HZ);
	return IRQ_HANDLED;
}

static void rearm(struct work_struct *work)
{
	if (!READ_ONCE(wake_off))
		return;
	if (!pm_runtime_status_suspended(&bus->dev)) {
		mod_delayed_work(system_percpu_wq, &rearm_work, HZ);
		return;
	}
	wake_armed = jiffies;
	WRITE_ONCE(wake_off, false);
	enable_irq(wake_irq);
}

static void start_wake(void)
{
	struct device_node *np;
	struct irq_fwspec spec = { .param_count = 2, .param = { WAKE_GPIO, IRQ_TYPE_LEVEL_HIGH } };
	int ret;

	if (bus || wake == WAKE_OFF)
		return;
	np = of_find_node_by_path("/soc@0/soundwire@a740000");
	bus = np ? of_find_device_by_node(np) : NULL;
	of_node_put(np);
	if (!bus) {
		pr_warn("no TX SoundWire bus, plug detection may not work\n");
		return;
	}
	if (wake == WAKE_HOLD) {
		ret = pm_runtime_resume_and_get(&bus->dev);
		bus_held = !ret;
		pr_info("keeping the SoundWire bus running: %d\n", ret);
		return;
	}

	np = of_find_compatible_node(NULL, NULL, "qcom,sm6375-tlmm");
	if (!np) {
		pr_warn("no pin controller for the wake line\n");
		return;
	}
	spec.fwnode = of_fwnode_handle(np);
	ret = irq_create_fwspec_mapping(&spec);
	of_node_put(np);
	if (ret <= 0) {
		pr_warn("no interrupt for the wake line: %d\n", ret);
		return;
	}
	wake_irq = ret;
	ret = request_threaded_irq(wake_irq, NULL, wake_handler, IRQF_TRIGGER_HIGH | IRQF_ONESHOT | IRQF_NO_AUTOEN,
				   "headphone jack wake", &wake_irq);
	if (ret) {
		pr_warn("cannot use the wake line: %d\n", ret);
		wake_irq = 0;
		return;
	}
	pr_info("wake line armed when the bus is idle, interrupt %d\n", wake_irq);
	mod_delayed_work(system_percpu_wq, &rearm_work, HZ);
}

static void stop_wake(void)
{
	if (wake_irq) {
		/* Either side can start the other, so stop the interrupt between two passes over the work. */
		cancel_delayed_work_sync(&rearm_work);
		disable_irq(wake_irq);
		cancel_delayed_work_sync(&rearm_work);
		free_irq(wake_irq, &wake_irq);
		wake_irq = 0;
	}
	if (bus_held)
		pm_runtime_put_autosuspend(&bus->dev);
	bus_held = false;
	if (bus)
		put_device(&bus->dev);
	bus = NULL;
}

/* At boot the card starts after this module. Later this notices a card that restarted, for example with the DSP. */
static void supervise(struct work_struct *work)
{
	static bool ran;
	int ret = check_card();

	if (!ret) {
		ran = true;
		start_wake();
	} else if (!ran && (ret != -EAGAIN || time_after(jiffies, deadline))) {
		pr_err("no working sound card with the headphone link (%d), going back\n", ret);
		given_up = true;
		remove_link();
		return;
	}
	schedule_delayed_work(&supervise_work, ran ? 10 * HZ : HZ);
}

static bool node_exists(const char *path)
{
	struct device_node *np = of_find_node_by_path(path);

	of_node_put(np);
	return np;
}

static int __init jack_init(void)
{
	struct device_node *np;
	bool was_running;
	int ret;

	if (!of_machine_is_compatible("samsung,gta9pwifi"))
		return -ENODEV;
	if (wake < WAKE_OFF || wake > WAKE_HOLD)
		return -EINVAL;
	if (!node_exists("/audio-codec") || !node_exists("/sound/tab-mic-dai-link") ||
	    !node_exists("/sound/tab-mm3-dai-link") || !node_exists("/sound/tab-mm1-dai-link")) {
		pr_err("gta9pwifi_mics has to be loaded first\n");
		return -ENODEV;
	}
	if (node_exists("/sound/jack-hph-dai-link")) {
		pr_err("the headphone link is already there. Restart the tablet\n");
		return -EEXIST;
	}
	np = of_find_node_by_path("/sound");
	sound = np ? of_find_device_by_node(np) : NULL;
	of_node_put(np);
	if (!sound)
		return -ENODEV;

	was_running = card_runs();
	if (card_in_use()) {
		pr_err("the sound card is in use. Stop PipeWire and WirePlumber first\n");
		ret = -EBUSY;
		goto put_sound;
	}

	device_release_driver(&sound->dev);
	ret = of_overlay_fdt_apply(__dtbo_tab_jack_begin, __dtbo_tab_jack_end - __dtbo_tab_jack_begin,
				   &overlay_id, NULL);
	pr_info("device tree update returned %d\n", ret);
	have_overlay = overlay_id != 0;
	if (ret)
		goto undo;

	ret = device_attach(&sound->dev);
	deadline = jiffies + msecs_to_jiffies(LOAD_TIMEOUT_MS);
	if (was_running) {
		while ((ret = check_card()) == -EAGAIN && time_before(jiffies, deadline))
			msleep(200);
		if (ret) {
			pr_err("the sound card did not start with the headphone link: %d\n", ret);
			goto undo;
		}
	}
	deadline = jiffies + msecs_to_jiffies(BOOT_TIMEOUT_MS);
	WRITE_ONCE(started, true);
	schedule_delayed_work(&supervise_work, 0);
	return 0;

undo:
	if (have_overlay)
		remove_link();
	else if (device_attach(&sound->dev) < 0)
		pr_err("sound card did not restart. Restart the tablet\n");
	if (was_running) {
		deadline = jiffies + msecs_to_jiffies(LOAD_TIMEOUT_MS);
		while (!card_runs() && time_before(jiffies, deadline))
			msleep(200);
		pr_info("sound card without headphones %s\n", card_runs() ? "runs again" : "did NOT come back");
	}
put_sound:
	put_device(&sound->dev);
	return ret;
}
module_init(jack_init);

static void __exit jack_exit(void)
{
	WRITE_ONCE(started, false);
	cancel_delayed_work_sync(&supervise_work);
	stop_wake();
	if (!given_up)
		remove_link();
	put_device(&sound->dev);
	pr_info("headphone output removed\n");
}
module_exit(jack_exit);

MODULE_SOFTDEP("pre: gta9pwifi_mics");
MODULE_DESCRIPTION("Headphone jack of the Galaxy Tab A9+");
MODULE_LICENSE("GPL");
