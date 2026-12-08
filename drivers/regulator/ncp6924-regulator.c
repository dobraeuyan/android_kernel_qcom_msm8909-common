/* drivers/regulator/ncp6924.c
 *
 * Copyright (C) 2013 HTC Corporation.
 *
 * This software is licensed under the terms of the GNU General Public
 * License version 2, as published by the Free Software Foundation, and
 * may be copied, distributed, and modified under those terms.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 */

#include <linux/slab.h>
#include <linux/gpio.h>
#include <linux/module.h>
#include <linux/err.h>
#include <linux/kernel.h>
#include <linux/of_gpio.h>
#include <linux/regulator/driver.h>
#include <linux/regulator/machine.h>
#include <linux/regulator/of_regulator.h>
#include <linux/i2c.h>
#include <linux/regulator/ncp6924-regulator.h>

#ifdef CONFIG_TI_TCA6418
#include <linux/i2c/tca6418_ioexpander.h>
#endif

enum {
	VREG_TYPE_DCDC,
	VREG_TYPE_LDO,
	VREG_TYPE_MAX
};

struct vreg_type_lookup_table {
	uint32_t type;
	const char *type_name;
};

struct ncp6924_vreg {
	struct device *dev;
	struct list_head reg_list;
	struct regulator_desc rdesc;
	struct regulator_dev *rdev;
	struct regulator_init_data *init_data;
	const char *regulator_name;
	u32 resource_id;
	int regulator_type;
	u32 enable_addr;
	u32 enable_bit;
	u32 mode_bit;
	u32 mode;
	u32 base_addr;
	u32 use_count;
	struct mutex mlock;
	u32 inited;
	bool always_on;
};

struct ncp6924_regulator {
	struct device *dev;
	struct ncp6924_vreg *ncp6924_vregs;
	int en_gpio;
	int total_vregs;
	bool is_enable;
};

#define LDO_UV_VMIN             1000000
#define LDO_UV_STEP             50000
#define DCDC_UV_VMIN            600000
#define DCDC_UV_STEP            12500


static const u32 INVALID_MODE_BIT = 0xff;
static const u32 INVALID_MODE     = 0xff;

static int use_ioexpander = 0;

static int ncp6924_enable(struct ncp6924_regulator *reg, bool enable)
{
	int ret = 0;
	if(use_ioexpander == 0){
		gpio_direction_output(reg->en_gpio, 1);
		if (enable) {
			gpio_set_value(reg->en_gpio, 1);
			reg->is_enable = true;
			pr_info("%s : enable gpio %d.\n", __func__, reg->en_gpio);
		} else {
			/*
			 * Ignore set NCP6924_EN pull down by HW request
			 *
			 * gpio_set_value(reg->en_gpio, 0);
			 * reg->is_enable = false;
			 * pr_info("%s : disable gpio %d.\n", __func__, reg->en_gpio);
			 */
		}
	}
	else {
#ifdef CONFIG_TI_TCA6418
		if (enable) {
			ioexp_gpio_set_value(reg->en_gpio, 1);
			reg->is_enable = true;
		} else {
			ioexp_gpio_set_value(reg->en_gpio, 0);
			reg->is_enable = false;
		}
#endif
	}
	return ret;
}

static bool ncp6924_is_enable(struct ncp6924_regulator *reg)
{
	return reg->is_enable;
}

static int ncp6924_i2c_write(struct device *dev, u8 reg_addr, u8 data)
{
	int res;
	int orig_state;
	struct i2c_client *client = to_i2c_client(dev);
	struct ncp6924_regulator *reg = i2c_get_clientdata(client);
	u8 values[] = {reg_addr, data};

	struct i2c_msg msg[] = {
		{
			.addr	= client->addr,
			.flags	= 0,
			.len	= 2,
			.buf	= values,
		},
	};

	//mutex_lock(&ncp6924_mutex);
	orig_state = ncp6924_is_enable(reg);
	if (orig_state == false)
		ncp6924_enable(reg, true);
	res = i2c_transfer(client->adapter, msg, 1);
	/* Set back to original gpio state */
	/* If original enable and doesn't request enable -> Back to enable */
	/* If original enable and request disable -> Set to disable */
	if ((orig_state == false && !(reg_addr == NCP6924_ENABLE && data != 0x00)) ||
	    (reg_addr == NCP6924_ENABLE && data == 0x00)) {
		ncp6924_enable(reg, false);
	}
	//mutex_unlock(&ncp6924_mutex);
	if (res > 0)
		res = 0;

	return res;
}

static int ncp6924_i2c_read(struct device *dev, u8 reg_addr, u8 *data)
{
	int res;
	int curr_state;
	struct i2c_client *client = to_i2c_client(dev);
	struct ncp6924_regulator *reg = i2c_get_clientdata(client);

	struct i2c_msg msg[] = {
		{
			.addr	= client->addr,
			.flags	= 0,
			.len	= 1,
			.buf	= &reg_addr,
		},
		{
			.addr	= client->addr,
			.flags	= I2C_M_RD,
			.len	= 1,
			.buf	= data,
		},
	};

	//mutex_lock(&ncp6924_mutex);
	curr_state = ncp6924_is_enable(reg);
	if (curr_state == 0)
		ncp6924_enable(reg, true);
	res = i2c_transfer(client->adapter, msg, 2);
	/* Set back to original gpio state */
	if (curr_state == 0)
		ncp6924_enable(reg, false);
	//mutex_unlock(&ncp6924_mutex);
	if (res >= 0)
		res = 0;

	return res;
}

static int ncp6924_vreg_is_enabled(struct regulator_dev *rdev)
{
	struct ncp6924_vreg *vreg = rdev_get_drvdata(rdev);
	struct device *dev = vreg->dev;
	uint8_t val = 0;
	int rc = 0;

	if (vreg->inited != 1) {
		pr_info("%s: vreg not inited ready\n", __func__);
		return -1;
	}
	mutex_lock(&vreg->mlock);
	rc = ncp6924_i2c_read(dev, vreg->enable_addr, &val);
	mutex_unlock(&vreg->mlock);

	return ((val & (1 << vreg->enable_bit))? 1: 0);
}

static int ncp6924_vreg_enable(struct regulator_dev *rdev)
{
	struct ncp6924_vreg *vreg = rdev_get_drvdata(rdev);
	struct ncp6924_vreg *ncp6924_dcdc2_list = NULL;
	struct device *dev = vreg->dev;
	struct i2c_client *client = to_i2c_client(dev);
	struct ncp6924_regulator *reg = i2c_get_clientdata(client);
	uint8_t val = 0;
	int rc = 0;

	mutex_lock(&vreg->mlock);
	rc = ncp6924_i2c_read(dev, vreg->enable_addr, &val);
	val |= (1 << vreg->enable_bit);
	ncp6924_dcdc2_list = &reg->ncp6924_vregs[1];
#if defined (CONFIG_MACH_A32E)
	if(vreg->resource_id >= 2 && ncp6924_dcdc2_list->rdev->use_count == 2)
#elif defined (CONFIG_MACH_A13) || defined(CONFIG_MACH_A12)
	if(vreg->resource_id >= 2 && ncp6924_dcdc2_list->rdev->use_count == 0)
#endif
		val |= 0x4;
	rc = ncp6924_i2c_write(dev, vreg->enable_addr, val);
	mutex_unlock(&vreg->mlock);

	return rc;
}

static int ncp6924_vreg_disable(struct regulator_dev *rdev)
{
	struct ncp6924_vreg *vreg = rdev_get_drvdata(rdev);
	struct ncp6924_vreg *ncp6924_dcdc2_list = NULL;
	struct device *dev = vreg->dev;
	struct i2c_client *client = to_i2c_client(dev);
	struct ncp6924_regulator *reg = i2c_get_clientdata(client);
	uint8_t val = 0;
	int rc = 0;

	mutex_lock(&vreg->mlock);
	rc = ncp6924_i2c_read(dev, vreg->enable_addr, &val);
	val &= ~(1 << vreg->enable_bit);
	ncp6924_dcdc2_list = &reg->ncp6924_vregs[1];
#if defined (CONFIG_MACH_A32E)
	if(vreg->resource_id >= 2 && ncp6924_dcdc2_list->rdev->use_count == 2)
#elif defined(CONFIG_MACH_A13) || defined(CONFIG_MACH_A12)
	if(vreg->resource_id >= 2 && ncp6924_dcdc2_list->rdev->use_count == 1)
#endif
		val &= ~0x4;
	rc = ncp6924_i2c_write(dev, vreg->enable_addr, val);
	mutex_unlock(&vreg->mlock);

	return rc;
}

static int ncp6924_vreg_set_voltage(struct regulator_dev *rdev, int min_uV, int max_uV,
			    unsigned *selector)
{
	struct ncp6924_vreg *vreg = rdev_get_drvdata(rdev);
	struct device *dev = vreg->dev;
	uint8_t uv_step = 0;
	int rc = 0;

	mutex_lock(&vreg->mlock);
	if (vreg->regulator_type == VREG_TYPE_LDO) {
		uv_step = (max_uV - LDO_UV_VMIN) / LDO_UV_STEP;
		ncp6924_i2c_write(dev, vreg->base_addr, uv_step);
	} else if (vreg->regulator_type == VREG_TYPE_DCDC) {
	        uv_step = (max_uV - DCDC_UV_VMIN) / DCDC_UV_STEP;
	        ncp6924_i2c_write(dev, vreg->base_addr, uv_step);
	} else
		pr_err("%s: non support vreg type %d\n", __func__, vreg->regulator_type);
	mutex_unlock(&vreg->mlock);

	return rc;
}

static int ncp6924_set_mode(struct ncp6924_vreg *vreg, u32 mode)
{
        struct device *dev = vreg->dev;
        uint8_t val = 0;
        int rc = 0;

	mutex_lock(&vreg->mlock);
        rc = ncp6924_i2c_read(dev, vreg->enable_addr, &val);
	if (rc) {
		pr_err("%s: read vreg enable status failed\n", __func__);
		goto fail_set_mode;
	}
	if (mode)
		val |= (1 << vreg->mode_bit);
	else
		val = val & ~(1 << vreg->mode_bit);
        rc = ncp6924_i2c_write(dev, vreg->enable_addr, val);
	if (rc) {
		pr_err("%s: write vreg mode failed\n", __func__);
		goto fail_set_mode;
	}
fail_set_mode:
	mutex_unlock(&vreg->mlock);;
	return rc;
}

static int ncp6924_vreg_get_voltage(struct regulator_dev *rdev)
{
	struct ncp6924_vreg *vreg = rdev_get_drvdata(rdev);
	struct device *dev = vreg->dev;
	uint8_t val = 0;
	uint32_t vol = 0;

	if (vreg->inited != 1) {
		pr_info("%s: vreg not inited ready\n", __func__);
		return -1;
	}

	mutex_lock(&vreg->mlock);
	ncp6924_i2c_read(dev, vreg->base_addr, &val);
	if (vreg->regulator_type == VREG_TYPE_LDO)
		vol = val * LDO_UV_STEP + LDO_UV_VMIN;
	else if (vreg->regulator_type == VREG_TYPE_DCDC)
		vol = val * DCDC_UV_STEP + DCDC_UV_VMIN;
	else
		pr_err("%s: non support vreg type %d\n", __func__, vreg->regulator_type);
	mutex_unlock(&vreg->mlock);

	return vol;
}

static struct regulator_ops ncp6924_vreg_ops = {
	.enable		= ncp6924_vreg_enable,
	.disable	= ncp6924_vreg_disable,
	.is_enabled	= ncp6924_vreg_is_enabled,
	.set_voltage	= ncp6924_vreg_set_voltage,
	.get_voltage	= ncp6924_vreg_get_voltage,
};

static struct regulator_ops *vreg_ops[] = {
	[VREG_TYPE_DCDC]	= &ncp6924_vreg_ops,
	[VREG_TYPE_LDO]		= &ncp6924_vreg_ops,
};

static int ncp6924_probe(struct i2c_client *client, const struct i2c_device_id *id)
{
	struct device *dev = &client->dev;
	struct device_node *node = dev->of_node;
	struct device_node *child = NULL;
	struct ncp6924_vreg *ncp6924_vreg = NULL;
	struct ncp6924_regulator *reg;
	struct regulator_init_data *init_data;
	struct regulator_config reg_config = {};
	int en_gpio = 0;
	int num_vregs = 0;
	int vreg_idx = 0;
	int ret = 0;

	pr_info("%s.\n", __func__);
	if (!dev->of_node) {
		dev_err(dev, "%s: device tree information missing\n", __func__);
		return -ENODEV;
	}

	reg = kzalloc(sizeof(struct ncp6924_regulator), GFP_KERNEL);
	if (reg == NULL) {
		dev_err(dev, "%s: could not allocate memory for reg.\n", __func__);
		return -ENOMEM;
	}

	reg->dev = dev;

	ret = of_property_read_u32(node, "ncp,use-ioexpander", &use_ioexpander);
	pr_info("use-ioexpander = %d \n", use_ioexpander);
	if(use_ioexpander == 1) {
#ifdef CONFIG_TI_TCA6418
		ret = of_property_read_u32(node, "ncp,enable-ioexp",
		&en_gpio);
		pr_info("enable-ioexp = %d \n", en_gpio);
		reg->en_gpio = en_gpio;
#else
		pr_info("No valid expander lib\n");
		goto fail_free_regulator;
#endif
	}
	else {
		en_gpio = of_get_named_gpio(node, "ncp,enable-gpio", 0);
		if (gpio_is_valid(en_gpio)) {
			pr_info("%s: Read NCP6924_enable gpio: %d\n", __func__, en_gpio);
			reg->en_gpio = en_gpio;
			gpio_request(reg->en_gpio, "NCP6924_EN_GPIO");
		} else {
			pr_err("%s: Fail to read NCP6924_enable gpio: %d\n", __func__, en_gpio);
			goto fail_free_regulator;
		}
	}
	/* Calculate number of regulators */
	for_each_child_of_node(node, child)
		num_vregs++;
	reg->total_vregs = num_vregs;

	reg->ncp6924_vregs = kzalloc(sizeof(struct ncp6924_vreg) * num_vregs, GFP_KERNEL);
	if (reg->ncp6924_vregs == NULL) {
		dev_err(dev, "%s: could not allocate memory for ncp6924_vreg\n", __func__);
		return -ENOMEM;
	}

	/*
	 * ☠️ 3.10 -> 4.9 DRIFT (bug real, medido en HW en el a16 el 20260725):
	 * el i2c_set_clientdata() estaba DESPUÉS del bucle de hijos, y
	 * vreg->inited pasaba a 1 DESPUÉS de regulator_register().  En 3.10
	 * eso daba igual porque machine_constraints_voltage() sólo llamaba a
	 * ->get_voltage() cuando (apply_uV && min_uV == max_uV); en 4.9 la
	 * condición se relajó a (apply_uV && min_uV && max_uV) — o sea, para
	 * CUALQUIER regulador de DT con rango — así que el core llama a
	 * ncp6924_vreg_get_voltage() DENTRO de regulator_register().  Con
	 * inited == 0 devolvía -1 y el registro fallaba en seco:
	 *
	 *   ncp6924_vreg_get_voltage: vreg not inited ready
	 *   ncp6924_dcdc1: failed to get the current voltage(-1)
	 *   ncp6924_probe: regulator register failed: ncp6924_dcdc1, ret = -1
	 *   ncp6924: probe of 4-0010 failed with error -1
	 *
	 * ...y el driver NO reintenta (no usa EPROBE_DEFER en ningún sitio), así
	 * que TODOS los rieles de cámara (cam_vdig/vio/vana/vaf) y el CM36686
	 * (prox/luz) se quedaban sin alimentación para siempre.
	 *
	 * Fix en dos mitades, las dos obligatorias:
	 *  (1) i2c_set_clientdata() AQUÍ, antes del bucle: ncp6924_i2c_read()
	 *      hace i2c_get_clientdata(client) y desreferencia ->is_enable, así
	 *      que dejar inited=1 sin esto sería un NULL deref en el probe.
	 *  (2) inited = 1 ANTES de regulator_register() (se revierte si falla).
	 */
	i2c_set_clientdata(client, reg);

	/* Get device tree properties */
	for_each_child_of_node(node, child) {
		ncp6924_vreg = &reg->ncp6924_vregs[vreg_idx++];
		ret = of_property_read_string(child, "regulator-name",
				&ncp6924_vreg->regulator_name);
		if (ret) {
			dev_err(dev, "%s: regulator-name missing in DT node\n", __func__);
			goto fail_free_vreg;
		}

		ret = of_property_read_u32(child, "ncp,resource-id",
				&ncp6924_vreg->resource_id);
		if (ret) {
			dev_err(dev, "%s: ncp,resource-id missing in DT node\n", __func__);
			goto fail_free_vreg;
		}

		ret = of_property_read_u32(child, "ncp,regulator-type",
				&ncp6924_vreg->regulator_type);
		if (ret) {
			dev_err(dev, "%s: ncp,regulator-type missing in DT node\n", __func__);
			goto fail_free_vreg;
		}

		if ((ncp6924_vreg->regulator_type < 0)
		    || (ncp6924_vreg->regulator_type >= VREG_TYPE_MAX)) {
			dev_err(dev, "%s: invalid regulator type: %d\n", __func__, ncp6924_vreg->regulator_type);
			ret = -EINVAL;
			goto fail_free_vreg;
		}
		ncp6924_vreg->rdesc.ops = vreg_ops[ncp6924_vreg->regulator_type];

		ret = of_property_read_u32(child, "ncp,enable-addr",
				&ncp6924_vreg->enable_addr);
		if (ret) {
			dev_err(dev, "%s: Fail to get vreg enable address.\n", __func__);
			goto fail_free_vreg;
		}

		ret = of_property_read_u32(child, "ncp,enable-bit",
				&ncp6924_vreg->enable_bit);
		if (ret) {
			dev_err(dev, "%s: Fail to get vreg enable bit.\n", __func__);
			goto fail_free_vreg;
		}

		ret = of_property_read_u32(child, "ncp,mode-bit",
                                &ncp6924_vreg->mode_bit);
		if (ret)
			ncp6924_vreg->mode_bit = INVALID_MODE_BIT;

		ret = of_property_read_u32(child, "ncp,mode",
                                &ncp6924_vreg->mode);
		if (ret)
			ncp6924_vreg->mode = INVALID_MODE;

		ret = of_property_read_u32(child, "ncp,base-addr",
				&ncp6924_vreg->base_addr);
		if (ret) {
			dev_err(dev, "%s: Fail to get vreg base address.\n", __func__);
			goto fail_free_vreg;
		}

		if (of_property_read_bool(child, "ldo-always-on") ||
		    of_property_read_bool(child, "regulator-always-on"))
			ncp6924_vreg->always_on = true;
		else
			ncp6924_vreg->always_on = false;

		/*
		 * 4.9 drift: of_get_regulator_init_data() gained a 3rd arg
		 * (const struct regulator_desc *) vs the 3.10 two-arg form.
		 * rdesc has .ops set (above) and is otherwise zeroed, so
		 * of_map_mode is NULL and the desc is only used for parsing.
		 */
		init_data = of_get_regulator_init_data(dev, child,
						       &ncp6924_vreg->rdesc);
		if (init_data == NULL) {
			dev_err(dev, "%s: unable to allocate memory\n", __func__);
			ret = -ENOMEM;
			goto fail_free_vreg;
		}

		if (init_data->constraints.always_on)
			ncp6924_vreg->always_on = true;

		if (init_data->constraints.name == NULL) {
			dev_err(dev, "%s: regulator name not specified\n", __func__);
			ret = -EINVAL;
			goto fail_free_vreg;
		}

		if (of_property_read_bool(child, "parent-supply"))
			init_data->supply_regulator = "ncp6924_ldo";

		ncp6924_vreg->rdesc.name 	= init_data->constraints.name;
		ncp6924_vreg->dev		= dev;
		init_data->constraints.valid_ops_mask |= REGULATOR_CHANGE_STATUS | REGULATOR_CHANGE_VOLTAGE;

		if (ncp6924_vreg->regulator_type == VREG_TYPE_DCDC)
			ncp6924_vreg->rdesc.n_voltages 	= 217;
		else if (ncp6924_vreg->regulator_type == VREG_TYPE_LDO)
			ncp6924_vreg->rdesc.n_voltages 	= 47;

		INIT_LIST_HEAD(&ncp6924_vreg->reg_list);
		mutex_init(&ncp6924_vreg->mlock);
		reg_config.dev = dev;
		reg_config.init_data = init_data;
		reg_config.driver_data = ncp6924_vreg;
		reg_config.of_node = child;
		/*
		 * Ver la nota de arriba: regulator_register() llama a
		 * ->get_voltage() (y a ->is_enabled()) por dentro, y ambos
		 * cortocircuitan a -1 mientras inited != 1.
		 */
		ncp6924_vreg->inited = 1;
		ncp6924_vreg->rdev = regulator_register(&ncp6924_vreg->rdesc, &reg_config);
		if (IS_ERR(ncp6924_vreg->rdev)) {
			ret = PTR_ERR(ncp6924_vreg->rdev);
			ncp6924_vreg->rdev = NULL;
			ncp6924_vreg->inited = 0;
			pr_err("%s: regulator register failed: %s, ret = %d\n", __func__, ncp6924_vreg->rdesc.name, ret);
			goto fail_free_vreg;
		}
	}
	ret = ncp6924_enable(reg, true);
	for (vreg_idx = 0; vreg_idx < reg->total_vregs;) {
		ncp6924_vreg = &reg->ncp6924_vregs[vreg_idx++];
		if (ncp6924_vreg->mode_bit != INVALID_MODE_BIT &&
			ncp6924_vreg->mode != INVALID_MODE) {
			ncp6924_set_mode(ncp6924_vreg, ncp6924_vreg->mode);
		}
	}

#if defined(CONFIG_MACH_A13) || defined(CONFIG_MACH_A12)
	/* Workaround: default voltage set to 3.1v for ncp_dcdc2 */
	ncp6924_i2c_write(dev, 0x22, 0xC8);
#endif
	return ret;

fail_free_vreg:
	kfree(reg->ncp6924_vregs);

fail_free_regulator:
	/* clientdata ahora se pone ANTES del bucle: no dejar puntero colgando */
	i2c_set_clientdata(client, NULL);
	kfree(reg);
	return ret;
}

static int __maybe_unused ncp6924_suspend(struct device *dev)
{
	struct i2c_client *client = to_i2c_client(dev);
	struct ncp6924_regulator *reg;
	int total_vreg_num = 0, on_vreg_num = 0;
	int idx = 0;

	reg = i2c_get_clientdata(client);
	total_vreg_num = reg->total_vregs;

	pr_debug("%s\n", __func__);
	for (idx = 0; idx < total_vreg_num; idx++) {
		if (reg->ncp6924_vregs[idx].always_on)
			on_vreg_num++;
		else
			ncp6924_vreg_disable(reg->ncp6924_vregs[idx].rdev);
	}

	if (on_vreg_num == 0)
		ncp6924_enable(reg, false);

	return 0;
}

static int __maybe_unused ncp6924_resume(struct device *dev)
{
	struct i2c_client *client = to_i2c_client(dev);
	struct ncp6924_regulator *reg;
	int idx = 0;

	pr_debug("%s\n", __func__);
	reg = i2c_get_clientdata(client);
	if (ncp6924_is_enable(reg) == false)
		ncp6924_enable(reg, true);

	for (idx = 0; idx < reg->total_vregs; idx++) {
		if (reg->ncp6924_vregs[idx].always_on && reg->ncp6924_vregs[idx].rdev)
			ncp6924_vreg_enable(reg->ncp6924_vregs[idx].rdev);
	}

	return 0;
}

static int ncp6924_remove(struct i2c_client *client)
{
	struct ncp6924_regulator *reg;

	reg = i2c_get_clientdata(client);
	kfree(reg->ncp6924_vregs);
	kfree(reg);

	return 0;
}

static struct of_device_id ncp6924_match_table[] = {
	{.compatible = "htc,ncp6924-regulator"},
	{},
};

static const struct i2c_device_id ncp6924_id[] = {
	{"ncp6924", 0},
	{},
};

static SIMPLE_DEV_PM_OPS(ncp6924_pm_ops, ncp6924_suspend, ncp6924_resume);

static struct i2c_driver ncp6924_driver = {
	.driver = {
		.name		= "ncp6924",
		.owner		= THIS_MODULE,
		.of_match_table	= ncp6924_match_table,
		.pm		= &ncp6924_pm_ops,
	},
	.probe		= ncp6924_probe,
	.remove		= ncp6924_remove,
	.id_table	= ncp6924_id,
};

int __init ncp6924_regulator_init(void)
{
	int ret = 0;

	ret = i2c_add_driver(&ncp6924_driver);
	if (ret)
		pr_err("%s: Driver registration failed\n", __func__);

	return ret;
}
EXPORT_SYMBOL(ncp6924_regulator_init);

static void __exit ncp6924_regulator_exit(void)
{
	i2c_del_driver(&ncp6924_driver);
}

MODULE_AUTHOR("Kenny Liu <kenny_liu@htc.com>");
MODULE_DESCRIPTION("NCP6924 regulator driver");
MODULE_LICENSE("GPL v2");

#ifdef CONFIG_ARCH_MSM8974
module_init(ncp6924_regulator_init);
#else
arch_initcall(ncp6924_regulator_init);
#endif
module_exit(ncp6924_regulator_exit);
