// SPDX-License-Identifier: GPL-2.0
/*
 * Read-only fuel gauge driver for CellWise CW2217/CW221X.
 * Never writes to profile, reset, or sleep registers so stock charging
 * and gauge calibration remain untouched.
 */

#include <linux/i2c.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/power_supply.h>

#define CW2217_REG_CHIP_ID	0x00
#define CW2217_REG_VCELL_H	0x02
#define CW2217_REG_VCELL_L	0x03
#define CW2217_REG_SOC_INT	0x04
#define CW2217_REG_SOC_DEC	0x05
#define CW2217_REG_TEMP		0x06
#define CW2217_REG_CURRENT_H	0x0E
#define CW2217_REG_CURRENT_L	0x0F

/*
 * What the gauge calls 86 % is as full as the battery gets at the charge limit of 4.2 to 4.272 V. Samsung's driver
 * shows it as 100 % (CW_UI_FULL_999_CX25890), and so does this one. 100 shows the number of the gauge itself.
 */
static unsigned int full_at = 86;
module_param(full_at, uint, 0644);
MODULE_PARM_DESC(full_at, "Percentage of the gauge that is shown as 100");

/* One step of the current register with the 10 mOhm resistor, in uA. From Samsung's driver: raw * 1600 / 10000 mA. */
#define CW2217_UA_PER_STEP	160

/*
 * The cell is a 7040 mAh one (P86801 ... 4v4_7040mah) with about 3.87 V on average. In uWh. Only the part up to full_at
 * is used, so that is what counts as full. The gauge does not measure this, so the time remaining is an estimate.
 */
#define CW2217_CELL_UWH		27245000u

/* On the charger but not charging, the battery only covers small peaks: about 180 mA, in steps of the register. */
#define CW2217_IDLE_RAW		(-1145)

/* The current is an average, so it still has the old sign for a while after a plug. Until then the charger is believed. */
#define CW2217_SETTLE		(20 * HZ)

struct cw2217_data {
	struct i2c_client *client;
	struct power_supply *psy;
	unsigned long plugged;		/* jiffies of the last change at the charger */
	bool plug_seen;
};

static int cw2217_read_u8(struct i2c_client *client, u8 reg, u8 *val)
{
	int ret = i2c_smbus_read_byte_data(client, reg);

	if (ret < 0)
		return ret;
	*val = (u8)ret;
	return 0;
}

static int cw2217_read_u16_be(struct i2c_client *client, u8 reg_h, u16 *val)
{
	u8 hi, lo;
	int ret;

	ret = cw2217_read_u8(client, reg_h, &hi);
	if (ret < 0)
		return ret;
	ret = cw2217_read_u8(client, reg_h + 1, &lo);
	if (ret < 0)
		return ret;

	*val = ((u16)hi << 8) | lo;
	return 0;
}

/* The percentage to show, from the gauge's own in 1/256 %. */
static int cw2217_read_capacity(struct i2c_client *client, int *capacity)
{
	unsigned int full = clamp_t(unsigned int, READ_ONCE(full_at), 50, 100);
	u16 raw;
	int ret = cw2217_read_u16_be(client, CW2217_REG_SOC_INT, &raw);

	if (ret < 0)
		return ret;
	*capacity = min_t(unsigned int, raw * 100u / (full * 256u), 100);
	return 0;
}

static int cw2217_energy_full(void)
{
	return CW2217_CELL_UWH / 100 * clamp_t(unsigned int, READ_ONCE(full_at), 50, 100);
}

static enum power_supply_property cw2217_props[] = {
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_PRESENT,
	POWER_SUPPLY_PROP_TECHNOLOGY,
	POWER_SUPPLY_PROP_CAPACITY,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_CURRENT_NOW,
	POWER_SUPPLY_PROP_ENERGY_FULL_DESIGN,
	POWER_SUPPLY_PROP_ENERGY_FULL,
	POWER_SUPPLY_PROP_ENERGY_NOW,
	POWER_SUPPLY_PROP_TEMP,
};

static int cw2217_get_property(struct power_supply *psy,
			       enum power_supply_property psp,
			       union power_supply_propval *val)
{
	struct cw2217_data *cw = power_supply_get_drvdata(psy);
	u16 raw16;
	u8 raw8;
	s16 raw_cur;
	int capacity, supplied;
	bool fresh;
	int ret;

	switch (psp) {
	case POWER_SUPPLY_PROP_PRESENT:
		val->intval = 1;
		return 0;
	case POWER_SUPPLY_PROP_TECHNOLOGY:
		val->intval = POWER_SUPPLY_TECHNOLOGY_LION;
		return 0;
	case POWER_SUPPLY_PROP_CAPACITY:
		return cw2217_read_capacity(cw->client, &val->intval);
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		ret = cw2217_read_u16_be(cw->client, CW2217_REG_VCELL_H, &raw16);
		if (ret < 0)
			return ret;
		val->intval = (int)raw16 * 3125 / 10;
		return 0;
	case POWER_SUPPLY_PROP_CURRENT_NOW:
		ret = cw2217_read_u16_be(cw->client, CW2217_REG_CURRENT_H, &raw16);
		if (ret < 0)
			return ret;
		raw_cur = (s16)raw16;
		val->intval = (int)raw_cur * CW2217_UA_PER_STEP;
		return 0;
	case POWER_SUPPLY_PROP_ENERGY_FULL_DESIGN:
	case POWER_SUPPLY_PROP_ENERGY_FULL:
		val->intval = cw2217_energy_full();
		return 0;
	case POWER_SUPPLY_PROP_ENERGY_NOW:
		ret = cw2217_read_u16_be(cw->client, CW2217_REG_SOC_INT, &raw16);
		if (ret < 0)
			return ret;
		val->intval = min_t(u64, div_u64((u64)CW2217_CELL_UWH * raw16, 100 * 256), cw2217_energy_full());
		return 0;
	case POWER_SUPPLY_PROP_TEMP:
		ret = cw2217_read_u8(cw->client, CW2217_REG_TEMP, &raw8);
		if (ret < 0)
			return ret;
		val->intval = ((int)raw8 * 5) - 400;
		return 0;
	case POWER_SUPPLY_PROP_STATUS:
		ret = cw2217_read_capacity(cw->client, &capacity);
		if (ret < 0)
			return ret;
		ret = cw2217_read_u16_be(cw->client, CW2217_REG_CURRENT_H, &raw16);
		if (ret < 0)
			return ret;
		raw_cur = (s16)raw16;
		/* Negative while no charger driver is there: then only the current counts. */
		supplied = power_supply_am_i_supplied(psy);
		fresh = supplied > 0 && READ_ONCE(cw->plug_seen) &&
			time_before(jiffies, READ_ONCE(cw->plugged) + CW2217_SETTLE);
		if (!supplied)
			val->intval = POWER_SUPPLY_STATUS_DISCHARGING;
		else if (capacity >= 98 && raw_cur > CW2217_IDLE_RAW && raw_cur < 1000)
			val->intval = POWER_SUPPLY_STATUS_FULL;
		else if (fresh || raw_cur > 0)
			val->intval = POWER_SUPPLY_STATUS_CHARGING;
		else if (raw_cur < 0)
			val->intval = POWER_SUPPLY_STATUS_DISCHARGING;
		else
			val->intval = POWER_SUPPLY_STATUS_NOT_CHARGING;
		return 0;
	default:
		return -EINVAL;
	}
}

static void cw2217_external_power_changed(struct power_supply *psy)
{
	struct cw2217_data *cw = power_supply_get_drvdata(psy);

	WRITE_ONCE(cw->plugged, jiffies);
	WRITE_ONCE(cw->plug_seen, true);
	power_supply_changed(psy);
}

static const struct power_supply_desc cw2217_psy_desc = {
	.name		= "battery",
	.type		= POWER_SUPPLY_TYPE_BATTERY,
	.properties	= cw2217_props,
	.num_properties	= ARRAY_SIZE(cw2217_props),
	.get_property	= cw2217_get_property,
	.external_power_changed = cw2217_external_power_changed,
};

static int cw2217_probe(struct i2c_client *client)
{
	struct power_supply_config psy_cfg = {};
	struct cw2217_data *cw;
	u8 chip_id, soc, temp;
	u16 vcell, cur;
	int ret;

	ret = cw2217_read_u8(client, CW2217_REG_CHIP_ID, &chip_id);
	if (ret < 0)
		return dev_err_probe(&client->dev, ret,
				     "failed to read CW2217 chip id\n");

	cw = devm_kzalloc(&client->dev, sizeof(*cw), GFP_KERNEL);
	if (!cw)
		return -ENOMEM;

	cw->client = client;
	psy_cfg.drv_data = cw;
	psy_cfg.fwnode = dev_fwnode(&client->dev);

	cw->psy = devm_power_supply_register(&client->dev, &cw2217_psy_desc,
					     &psy_cfg);
	if (IS_ERR(cw->psy))
		return dev_err_probe(&client->dev, PTR_ERR(cw->psy),
				     "failed to register battery power_supply\n");

	if (!cw2217_read_u8(client, CW2217_REG_SOC_INT, &soc) &&
	    !cw2217_read_u16_be(client, CW2217_REG_VCELL_H, &vcell) &&
	    !cw2217_read_u8(client, CW2217_REG_TEMP, &temp) &&
	    !cw2217_read_u16_be(client, CW2217_REG_CURRENT_H, &cur)) {
		dev_info(&client->dev,
			 "CW2217 id=0x%02x soc=%u%% vcell=%dmV temp=%d(0.1C) raw_cur=%d\n",
			 chip_id, soc, (int)vcell * 3125 / 10000,
			 ((int)temp * 5) - 400, (s16)cur);
	}

	return 0;
}

static const struct i2c_device_id cw2217_id[] = {
	{ "cw2217" },
	{ "cw221X" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, cw2217_id);

static const struct of_device_id cw2217_of_match[] = {
	{ .compatible = "cellwise,cw2217" },
	{ .compatible = "cellwise,cw221X" },
	{ }
};
MODULE_DEVICE_TABLE(of, cw2217_of_match);

static struct i2c_driver cw2217_driver = {
	.driver = {
		.name = "cw2217-battery",
		.of_match_table = cw2217_of_match,
	},
	.probe = cw2217_probe,
	.id_table = cw2217_id,
};
module_i2c_driver(cw2217_driver);

MODULE_DESCRIPTION("Read-only CellWise CW2217/CW221X fuel gauge driver");
MODULE_LICENSE("GPL");
