/*
 * Copyright (C) Fourier Semiconductor Inc. 2016-2020. All rights reserved.
 */
#include "fsm_public.h"
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/gpio.h>
#include <linux/i2c.h>
#include <linux/interrupt.h>
#include <linux/pm_runtime.h>
#include <linux/platform_device.h>
#ifdef CONFIG_OF
#include <linux/of.h>
#include <linux/of_gpio.h>
#endif
#if defined(CONFIG_REGULATOR)
#include <linux/regulator/consumer.h>
static struct regulator *g_fsm_vdd = NULL;
#endif

static DEFINE_MUTEX(g_fsm_mutex);
static struct device *g_fsm_pdev = NULL;
static fsm_dev_t *g_fsm_pending_devs[FSM_DEV_MAX];
static bool g_d42a_bus_power_enabled;
static int g_d42a_bus_power_gpios[2] = { -EINVAL, -EINVAL };

static bool fsm_is_d42a_machine(void)
{
	return of_machine_is_compatible("lenovo,p500-evt") ||
	       of_machine_is_compatible("lenovo,p500-dvt1") ||
	       of_machine_is_compatible("lenovo,p500-dvt2") ||
	       of_machine_is_compatible("lenovo,p500-pvt1");
}

static int fsm_pending_add(fsm_dev_t *fsm_dev)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(g_fsm_pending_devs); i++) {
		if (g_fsm_pending_devs[i] == fsm_dev)
			return 0;
		if (!g_fsm_pending_devs[i]) {
			g_fsm_pending_devs[i] = fsm_dev;
			return 0;
		}
	}

	return -ENOSPC;
}

static void fsm_pending_remove(fsm_dev_t *fsm_dev)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(g_fsm_pending_devs); i++) {
		if (g_fsm_pending_devs[i] == fsm_dev)
			g_fsm_pending_devs[i] = NULL;
	}
}

static void fsm_log_pm_state(struct device *dev, const char *tag)
{
	if (!dev) {
		pr_info("fsm_pm %s: dev=(null)\n", tag);
		return;
	}

	pr_info("fsm_pm %s: dev=%s parent=%s rt_enabled=%d rt_active=%d rt_suspended=%d disable_depth=%d\n",
		tag, dev_name(dev),
		dev->parent ? dev_name(dev->parent) : "(null)",
		pm_runtime_enabled(dev), pm_runtime_active(dev),
		pm_runtime_status_suspended(dev), dev->power.disable_depth);
}

static int fsm_runtime_resume_device(struct device *dev, const char *tag)
{
	int ret;

	if (!dev) {
		pr_info("fsm_pm %s: skip resume dev=(null)\n", tag);
		return 0;
	}
	if (!pm_runtime_enabled(dev)) {
		pr_info("fsm_pm %s: skip resume dev=%s rt_disabled\n",
			tag, dev_name(dev));
		return 0;
	}

	ret = pm_runtime_get_sync(dev);
	pr_info("fsm_pm %s: resume dev=%s ret=%d\n", tag, dev_name(dev), ret);
	if (ret < 0) {
		pm_runtime_put_noidle(dev);
		return ret;
	}
	fsm_log_pm_state(dev, tag);

	return 0;
}

static void fsm_runtime_release_device(struct device *dev, const char *tag)
{
	if (!dev) {
		pr_info("fsm_pm %s: skip release dev=(null)\n", tag);
		return;
	}
	if (!pm_runtime_enabled(dev)) {
		pr_info("fsm_pm %s: skip release dev=%s rt_disabled\n",
			tag, dev_name(dev));
		return;
	}

	pm_runtime_mark_last_busy(dev);
	pm_runtime_put_sync_autosuspend(dev);
	fsm_log_pm_state(dev, tag);
}

#if defined(CONFIG_REGULATOR)
static void fsm_log_vddd_state(const char *tag)
{
	int enabled;
	int voltage;

	if (!g_fsm_vdd) {
		pr_info("fsm_vddd %s: regulator=(null)\n", tag);
		return;
	}

	enabled = regulator_is_enabled(g_fsm_vdd);
	voltage = regulator_get_voltage(g_fsm_vdd);
	pr_info("fsm_vddd %s: enabled=%d voltage=%d\n",
		tag, enabled, voltage);
}
#else
static void fsm_log_vddd_state(const char *tag)
{
	pr_info("fsm_vddd %s: regulator support disabled\n", tag);
}
#endif

static int fsm_enable_d42a_shared_bus_power(struct i2c_client *i2c)
{
	static const char * const prop_names[] = {
		"es,ldo-vddp",
		"es,ldo-vddd",
	};
	static const char * const gpio_names[] = {
		"D42A_ES_VDDP",
		"D42A_ES_VDDD",
	};
	struct device_node *bus_np;
	struct device_node *child = NULL;
	int gpios[ARRAY_SIZE(prop_names)];
	int i;

	if (!fsm_is_d42a_machine())
		return 0;
	if (!i2c || !i2c->adapter)
		return -EINVAL;
	if (g_d42a_bus_power_enabled)
		return 0;

	bus_np = i2c->adapter->dev.of_node;
	if (!bus_np) {
		dev_err(&i2c->dev, "d42a bus power: missing i2c bus node\n");
		return -ENODEV;
	}

	for_each_available_child_of_node(bus_np, child) {
		if (of_device_is_compatible(child, "MicArray_0"))
			break;
	}
	if (!child) {
		dev_err(&i2c->dev, "d42a bus power: MicArray_0 node not found\n");
		return -ENODEV;
	}

	for (i = 0; i < ARRAY_SIZE(prop_names); i++) {
		gpios[i] = of_get_named_gpio(child, prop_names[i], 0);
		if (!gpio_is_valid(gpios[i])) {
			dev_err(&i2c->dev,
				"d42a bus power: invalid %s gpio=%d\n",
				prop_names[i], gpios[i]);
			of_node_put(child);
			return gpios[i] < 0 ? gpios[i] : -EINVAL;
		}
	}
	of_node_put(child);

	for (i = 0; i < ARRAY_SIZE(gpios); i++) {
		int ret;

		if (g_d42a_bus_power_gpios[i] == gpios[i])
			continue;

		ret = gpio_request_one(gpios[i], GPIOF_OUT_INIT_HIGH,
				       gpio_names[i]);
		if (ret && ret != -EBUSY) {
			dev_err(&i2c->dev,
				"d42a bus power: request gpio %d (%s) failed: %d\n",
				gpios[i], gpio_names[i], ret);
			return ret;
		}
		ret = gpio_direction_output(gpios[i], 1);
		if (ret) {
			dev_err(&i2c->dev,
				"d42a bus power: drive gpio %d (%s) high failed: %d\n",
				gpios[i], gpio_names[i], ret);
			return ret;
		}
		g_d42a_bus_power_gpios[i] = gpios[i];
	}

	g_d42a_bus_power_enabled = true;
	dev_info(&i2c->dev, "d42a bus power enabled: vddp_gpio=%d vddd_gpio=%d\n",
		 g_d42a_bus_power_gpios[0], g_d42a_bus_power_gpios[1]);

	return 0;
}

/* customize configrature */
#include "fsm_firmware.c"
#include "fsm_class.c"
#include "fsm_misc.c"
#include "fsm_codec.c"

void fsm_mutex_lock(void)
{
	mutex_lock(&g_fsm_mutex);
}

void fsm_mutex_unlock(void)
{
	mutex_unlock(&g_fsm_mutex);
}

int fsm_i2c_reg_read(fsm_dev_t *fsm_dev, uint8_t reg, uint16_t *pVal)
{
	struct i2c_msg msgs[2];
	uint8_t retries = 0;
	uint8_t buffer[2];
	int ret;

	if (!fsm_dev || !fsm_dev->i2c || !pVal) {
		return -EINVAL;
	}

	// write register address.
	msgs[0].addr = fsm_dev->i2c->addr;
	msgs[0].flags = 0;
	msgs[0].len = 1;
	msgs[0].buf = &reg;
	// read register buffer.
	msgs[1].addr = fsm_dev->i2c->addr;
	msgs[1].flags = I2C_M_RD;
	msgs[1].len = 2;
	msgs[1].buf = &buffer[0];

	do {
		mutex_lock(&fsm_dev->i2c_lock);
		ret = i2c_transfer(fsm_dev->i2c->adapter, &msgs[0], ARRAY_SIZE(msgs));
		mutex_unlock(&fsm_dev->i2c_lock);
		if (ret != ARRAY_SIZE(msgs)) {
			fsm_delay_ms(5);
			retries++;
		}
	} while (ret != ARRAY_SIZE(msgs) && retries < FSM_I2C_RETRY);

	if (ret != ARRAY_SIZE(msgs)) {
		pr_err("read %02x transfer error: %d", reg, ret);
		return -EIO;
	}

	*pVal = ((buffer[0] << 8) | buffer[1]);

	return 0;
}

int fsm_i2c_reg_write(fsm_dev_t *fsm_dev, uint8_t reg, uint16_t val)
{
	struct i2c_msg msgs[1];
	uint8_t retries = 0;
	uint8_t buffer[3];
	int ret;

	if (!fsm_dev || !fsm_dev->i2c) {
		return -EINVAL;
	}

	buffer[0] = reg;
	buffer[1] = (val >> 8) & 0x00ff;
	buffer[2] = val & 0x00ff;
	msgs[0].addr = fsm_dev->i2c->addr;
	msgs[0].flags = 0;
	msgs[0].len = sizeof(buffer);
	msgs[0].buf = &buffer[0];

	do {
		mutex_lock(&fsm_dev->i2c_lock);
		ret = i2c_transfer(fsm_dev->i2c->adapter, &msgs[0], ARRAY_SIZE(msgs));
		mutex_unlock(&fsm_dev->i2c_lock);
		if (ret != ARRAY_SIZE(msgs)) {
			fsm_delay_ms(5);
			retries++;
		}
	} while (ret != ARRAY_SIZE(msgs) && retries < FSM_I2C_RETRY);

	if (ret != ARRAY_SIZE(msgs)) {
		pr_err("write %02x transfer error: %d", reg, ret);
		return -EIO;
	}

	return 0;
}

int fsm_i2c_bulkwrite(fsm_dev_t *fsm_dev, uint8_t reg,
				uint8_t *data, int len)
{
	uint8_t retries = 0;
	uint8_t *buf;
	int size;
	int ret;

	if (!fsm_dev || !fsm_dev->i2c || !data) {
		return -EINVAL;
	}

	size = sizeof(uint8_t) + len;
	buf = (uint8_t *)fsm_alloc_mem(size);
	if (!buf) {
		pr_err("alloc memery failed");
		return -ENOMEM;
	}

	buf[0] = reg;
	memcpy(&buf[1], data, len);
	do {
		mutex_lock(&fsm_dev->i2c_lock);
		ret = i2c_master_send(fsm_dev->i2c, buf, size);
		mutex_unlock(&fsm_dev->i2c_lock);
		if (ret < 0) {
			fsm_delay_ms(5);
			retries++;
		} else if (ret == size) {
			break;
		}
	} while (ret != size && retries < FSM_I2C_RETRY);

	fsm_free_mem(buf);

	if (ret != size) {
		pr_err("write %02x transfer error: %d", reg, ret);
		return -EIO;
	}

	return 0;
}

bool fsm_set_pdev(struct device *dev)
{
	if (g_fsm_pdev == NULL || dev == NULL) {
		g_fsm_pdev = dev;
		pr_debug("dev_name: %s", dev_name(dev));
		return true;
	}
	return false; // already got device
}

struct device *fsm_get_pdev(void)
{
	return g_fsm_pdev;
}

int fsm_vddd_on(struct device *dev)
{
	fsm_config_t *cfg = fsm_get_config();
	int ret = 0;

	if (!cfg || cfg->vddd_on) {
		if (cfg)
			pr_info("fsm_vddd_on skip: already_on=%u dev_count=%u\n",
				cfg->vddd_on, cfg->dev_count);
		return 0;
	}
#if defined(CONFIG_REGULATOR)
	g_fsm_vdd = regulator_get(dev, "fsm_vddd");
	if (IS_ERR(g_fsm_vdd) != 0) {
		pr_err("error getting fsm_vddd regulator: %ld\n",
			PTR_ERR(g_fsm_vdd));
		ret = PTR_ERR(g_fsm_vdd);
		g_fsm_vdd = NULL;
		return ret;
	}
	pr_info("enable regulator");
	regulator_set_voltage(g_fsm_vdd, 1800000, 1800000);
	fsm_log_vddd_state("before-enable");
	ret = regulator_enable(g_fsm_vdd);
	if (ret < 0) {
		pr_err("enabling fsm_vddd failed: %d", ret);
	} else {
		fsm_log_vddd_state("after-enable");
	}
#endif
	cfg->vddd_on = 1;
	fsm_delay_ms(10);

	return ret;
}

void fsm_vddd_off(void)
{
	fsm_config_t *cfg = fsm_get_config();

	if (!cfg || !cfg->vddd_on || cfg->dev_count > 0) {
		return;
	}
#if defined(CONFIG_REGULATOR)
	if (g_fsm_vdd) {
		pr_info("disable regulator");
		regulator_disable(g_fsm_vdd);
		regulator_put(g_fsm_vdd);
		g_fsm_vdd = NULL;
	}
#endif
	cfg->vddd_on = 0;
}

void *fsm_devm_kstrdup(struct device *dev, void *buf, size_t size)
{
	char *devm_buf = devm_kzalloc(dev, size + 1, GFP_KERNEL);

	if (!devm_buf) {
		return devm_buf;
	}
	memcpy(devm_buf, buf, size);

	return devm_buf;
}

int fsm_set_monitor(fsm_dev_t *fsm_dev)
{
	fsm_config_t *cfg = fsm_get_config();
	int use_irq;

	if (!cfg || !fsm_dev || !fsm_dev->fsm_wq) {
		return -EINVAL;
	}
	use_irq = fsm_dev->use_irq;
	if (cfg->skip_monitor) {
		if (use_irq && fsm_dev->irq_id > 0) {
			disable_irq(fsm_dev->irq_id);
		}
		else {
			if (delayed_work_pending(&fsm_dev->monitor_work)) {
				cancel_delayed_work_sync(&fsm_dev->monitor_work);
			}
		}
	}
	else {
		if (use_irq && fsm_dev->irq_id > 0) {
			enable_irq(fsm_dev->irq_id);
		}
		else {
			queue_delayed_work(fsm_dev->fsm_wq,
					&fsm_dev->monitor_work, 5*HZ);
		}
	}

	return 0;
}

static int fsm_ext_reset(fsm_dev_t *fsm_dev)
{
	fsm_config_t *cfg = fsm_get_config();

	if (cfg == NULL || fsm_dev == NULL) {
		return 0;
	}
	if (cfg->reset_chip) {
		pr_info("fsm_ext_reset skip: reset_chip already true rst_gpio=%d\n",
			fsm_dev->rst_gpio);
		return 0;
	}
	if (fsm_dev && gpio_is_valid(fsm_dev->rst_gpio)) {
		pr_info("fsm_ext_reset toggle: rst_gpio=%d before=%d\n",
			fsm_dev->rst_gpio,
			gpio_get_value_cansleep(fsm_dev->rst_gpio));
		gpio_set_value_cansleep(fsm_dev->rst_gpio, 0);
		fsm_delay_ms(10); // mdelay
		gpio_set_value_cansleep(fsm_dev->rst_gpio, 1);
		fsm_delay_ms(1); // mdelay
		pr_info("fsm_ext_reset done: rst_gpio=%d after=%d\n",
			fsm_dev->rst_gpio,
			gpio_get_value_cansleep(fsm_dev->rst_gpio));
		cfg->reset_chip = true;
	} else {
		pr_info("fsm_ext_reset skip: invalid rst_gpio=%d\n",
			fsm_dev ? fsm_dev->rst_gpio : -1);
	}

	return 0;
}

static irqreturn_t fsm_irq_hander(int irq, void *data)
{
	fsm_dev_t *fsm_dev = data;

	queue_delayed_work(fsm_dev->fsm_wq, &fsm_dev->interrupt_work, 0);

	return IRQ_HANDLED;
}

static void fsm_work_monitor(struct work_struct *work)
{
	fsm_config_t *cfg = fsm_get_config();
	fsm_dev_t *fsm_dev;

	fsm_dev = container_of(work, struct fsm_dev, monitor_work.work);
	if (!cfg || cfg->skip_monitor || !fsm_dev) {
		return;
	}
	fsm_mutex_lock();
	fsm_dev_recover(fsm_dev);
	fsm_mutex_unlock();
	/* reschedule */
	queue_delayed_work(fsm_dev->fsm_wq, &fsm_dev->monitor_work,
			2*HZ);

}

static void fsm_work_interrupt(struct work_struct *work)
{
	fsm_config_t *cfg = fsm_get_config();
	fsm_dev_t *fsm_dev;

	fsm_mutex_lock();
	fsm_dev = container_of(work, struct fsm_dev, interrupt_work.work);
	if (!cfg || cfg->skip_monitor || !fsm_dev) {
		fsm_mutex_unlock();
		return;
	}
	fsm_dev_recover(fsm_dev);

	fsm_mutex_unlock();
}

static int fsm_request_irq(fsm_dev_t *fsm_dev)
{
	struct i2c_client *i2c;
	int irq_flags;
	int ret;

	if (fsm_dev == NULL || fsm_dev->i2c == NULL) {
		return -EINVAL;
	}
	fsm_dev->irq_id = -1;
	if (!fsm_dev->use_irq || !gpio_is_valid(fsm_dev->irq_gpio)) {
		pr_addr(info, "skip to request irq");
		return 0;
	}
	i2c = fsm_dev->i2c;
	/* register irq handler */
	fsm_dev->irq_id = gpio_to_irq(fsm_dev->irq_gpio);
	if (fsm_dev->irq_id <= 0) {
		dev_err(&i2c->dev, "invalid irq %d\n", fsm_dev->irq_id);
		return -EINVAL;
	}
	irq_flags = IRQF_TRIGGER_FALLING | IRQF_ONESHOT;
	ret = devm_request_threaded_irq(&i2c->dev, fsm_dev->irq_id,
				NULL, fsm_irq_hander, irq_flags, "fs16xx", fsm_dev);
	if (ret) {
		dev_err(&i2c->dev, "failed to request IRQ %d: %d\n",
				fsm_dev->irq_id, ret);
		return ret;
	}
	disable_irq(fsm_dev->irq_id);

	return 0;
}

static void fsm_i2c_finalize_probe(fsm_dev_t *fsm_dev)
{
	fsm_config_t *cfg = fsm_get_config();
	struct i2c_client *i2c = fsm_dev->i2c;

	/* set pdev so firmware can be loaded even without ASoC codec probe */
	fsm_set_pdev(&i2c->dev);
	fsm_dev->state.probe_pending = false;
	fsm_pending_remove(fsm_dev);
	fsm_dev->id = cfg->dev_count - 1;
	i2c_set_clientdata(i2c, fsm_dev);
	pr_addr(info, "index:%d", fsm_dev->id);
	if (!fsm_dev->fsm_wq)
		fsm_dev->fsm_wq = create_singlethread_workqueue("fs16xx");
	INIT_DELAYED_WORK(&fsm_dev->monitor_work, fsm_work_monitor);
	INIT_DELAYED_WORK(&fsm_dev->interrupt_work, fsm_work_interrupt);
	fsm_request_irq(fsm_dev);

	if (fsm_dev->has_sys)
		fsm_sysfs_init(&i2c->dev);
	if (fsm_dev->has_codec)
		fsm_codec_register(&i2c->dev, fsm_dev->id);
	fsm_log_pm_state(&i2c->dev, "i2c-client-after-probe");
	fsm_log_pm_state(&i2c->adapter->dev, "i2c-adapter-after-probe");
	dev_info(&i2c->dev, "i2c probe completed: id=%d dev_count=%u pdev=%s",
		 fsm_dev->id, cfg ? cfg->dev_count : 0,
		 fsm_get_pdev() ? dev_name(fsm_get_pdev()) : "(null)");
}

#ifdef CONFIG_OF
static int fsm_parse_dts(struct i2c_client *i2c, fsm_dev_t *fsm_dev)
{
	struct device_node *np = i2c->dev.of_node;
	char const *position;
	int ret;

	if (fsm_dev == NULL || np == NULL) {
		return -EINVAL;
	}

	fsm_dev->rst_gpio = of_get_named_gpio(np, "fsm,rst-gpio", 0);
	if (gpio_is_valid(fsm_dev->rst_gpio)) {
		ret = devm_gpio_request_one(&i2c->dev, fsm_dev->rst_gpio,
			GPIOF_OUT_INIT_LOW, "FS16XX_RST");
		if (ret)
			return ret;
	}
	fsm_dev->irq_gpio = of_get_named_gpio(np, "fsm,irq-gpio", 0);
	if (gpio_is_valid(fsm_dev->irq_gpio)) {
		ret = devm_gpio_request_one(&i2c->dev, fsm_dev->irq_gpio,
			GPIOF_OUT_INIT_LOW, "FS16XX_IRQ");
		if (ret)
			return ret;
	}

	if (of_property_read_string(np, "fsm,position", &position)) {
		fsm_dev->pos_mask = FSM_POS_MONO; // mono
		return 0;
	}
	if (!strcmp(position, "LTOP")) {
		fsm_dev->pos_mask = FSM_POS_LTOP;
	}
	else if (!strcmp(position, "RBTM")) {
		fsm_dev->pos_mask = FSM_POS_RBTM;
	}
	else if (!strcmp(position, "LBTM")) {
		fsm_dev->pos_mask = FSM_POS_LBTM;
	}
	else if (!strcmp(position, "RTOP")) {
		fsm_dev->pos_mask = FSM_POS_RTOP;
	}
	else {
		fsm_dev->pos_mask = FSM_POS_MONO;
	}

	return 0;
}

static struct of_device_id fsm_match_tbl[] =
{
	{ .compatible = "foursemi,fs16xx" },
	{},
};
MODULE_DEVICE_TABLE(of, fsm_match_tbl);
#endif

static int fsm_i2c_probe(struct i2c_client *i2c,
			const struct i2c_device_id *id)
{
	fsm_config_t *cfg = fsm_get_config();
	fsm_dev_t *fsm_dev;
	int ret;

	pr_debug("enter");
	if (!i2c_check_functionality(i2c->adapter, I2C_FUNC_I2C)) {
		dev_err(&i2c->dev, "check I2C_FUNC_I2C failed");
		return -EIO;
	}

	fsm_dev = devm_kzalloc(&i2c->dev, sizeof(fsm_dev_t), GFP_KERNEL);
	if (fsm_dev == NULL) {
		dev_err(&i2c->dev, "alloc memory fialed");
		return -ENOMEM;
	}

	memset(fsm_dev, 0, sizeof(fsm_dev_t));
	mutex_init(&fsm_dev->i2c_lock);
	fsm_dev->i2c = i2c;

#ifdef CONFIG_OF
	ret = fsm_parse_dts(i2c, fsm_dev);
	if (ret) {
		dev_err(&i2c->dev, "failed to parse DTS node");
	}
	dev_info(&i2c->dev,
		 "dts parsed: adapter=%s(%d) addr=0x%02x rst=%d irq=%d own_scene=0x%04x pos=0x%02x has_codec=%u has_sys=%u",
		 i2c->adapter ? i2c->adapter->name : "(null)",
		 i2c->adapter ? i2c->adapter->nr : -1, i2c->addr,
		 fsm_dev->rst_gpio, fsm_dev->irq_gpio, fsm_dev->own_scene,
		 fsm_dev->pos_mask, fsm_dev->has_codec, fsm_dev->has_sys);
#endif
#if defined(CONFIG_FSM_REGMAP)
	fsm_dev->regmap = fsm_regmap_i2c_init(i2c);
	if (fsm_dev->regmap == NULL) {
		devm_kfree(&i2c->dev, fsm_dev);
		dev_err(&i2c->dev, "regmap init fialed");
		return -EINVAL;
	}
#endif

	fsm_log_pm_state(&i2c->dev, "i2c-client-before-power");
	fsm_log_pm_state(&i2c->adapter->dev, "i2c-adapter-before-power");
	if (i2c->dev.parent)
		fsm_log_pm_state(i2c->dev.parent, "i2c-parent-before-power");
	ret = fsm_enable_d42a_shared_bus_power(i2c);
	if (ret)
		return ret;
	fsm_vddd_on(&i2c->dev);
	fsm_log_vddd_state("post-vddd-on");
	fsm_ext_reset(fsm_dev);
	fsm_log_pm_state(&i2c->dev, "i2c-client-before-probe");
	fsm_log_pm_state(&i2c->adapter->dev, "i2c-adapter-before-probe");
	dev_info(&i2c->dev, "probe start: pdev=%s vddd_on=%u",
		 fsm_get_pdev() ? dev_name(fsm_get_pdev()) : "(null)",
		 cfg ? cfg->vddd_on : 0);
	ret = fsm_probe(fsm_dev, i2c->addr);
	if (ret) {
		dev_err(&i2c->dev,
			"detect device failed: adapter=%s(%d) addr=0x%02x rst=%d irq=%d own_scene=0x%04x pos=0x%02x",
			i2c->adapter ? i2c->adapter->name : "(null)",
			i2c->adapter ? i2c->adapter->nr : -1, i2c->addr,
			fsm_dev->rst_gpio, fsm_dev->irq_gpio, fsm_dev->own_scene,
			fsm_dev->pos_mask);
		if (fsm_is_d42a_machine()) {
			ret = fsm_pending_add(fsm_dev);
			if (!ret) {
				fsm_dev->state.probe_pending = true;
				i2c_set_clientdata(i2c, fsm_dev);
				dev_info(&i2c->dev,
					 "keeping pending fs18xx client for deferred retry");
				return 0;
			}
			dev_err(&i2c->dev, "pending probe queue full: %d", ret);
		}
#if defined(CONFIG_FSM_REGMAP)
		fsm_regmap_i2c_deinit(fsm_dev->regmap);
#endif
		devm_kfree(&i2c->dev, fsm_dev);
		return ret;
	}
	fsm_i2c_finalize_probe(fsm_dev);

	return 0;
}

static int fsm_i2c_remove(struct i2c_client *i2c)
{
	fsm_dev_t *fsm_dev = i2c_get_clientdata(i2c);

	pr_debug("enter");
	if (fsm_dev == NULL) {
		pr_err("bad parameter");
		return -EINVAL;
	}
	fsm_pending_remove(fsm_dev);
	if (fsm_dev->fsm_wq) {
		cancel_delayed_work_sync(&fsm_dev->interrupt_work);
		cancel_delayed_work_sync(&fsm_dev->monitor_work);
		destroy_workqueue(fsm_dev->fsm_wq);
	}
#if defined(CONFIG_FSM_REGMAP)
	fsm_regmap_i2c_deinit(fsm_dev->regmap);
#endif
	if (fsm_dev->has_codec) {
		fsm_codec_unregister(&i2c->dev);
	}
	if (fsm_dev->has_sys) {
		fsm_sysfs_deinit(&i2c->dev);
	}

	if (!fsm_dev->state.probe_pending)
		fsm_remove(fsm_dev);
	fsm_vddd_off();
	if (gpio_is_valid(fsm_dev->irq_gpio)) {
		devm_gpio_free(&i2c->dev, fsm_dev->irq_gpio);
	}
	if (gpio_is_valid(fsm_dev->rst_gpio)) {
		devm_gpio_free(&i2c->dev, fsm_dev->rst_gpio);
	}
	if (fsm_dev) {
		devm_kfree(&i2c->dev, fsm_dev);
	}
	dev_info(&i2c->dev, "i2c removed");

	return 0;
}

static const struct i2c_device_id fsm_i2c_id[] =
{
	{ "fs16xx", 0 },
	{ }
};
MODULE_DEVICE_TABLE(i2c, fsm_i2c_id);

static struct i2c_driver fsm_i2c_driver =
{
	.driver = {
		.name  = FSM_DRV_NAME,
		.owner = THIS_MODULE,
#ifdef CONFIG_OF
		.of_match_table = of_match_ptr(fsm_match_tbl),
#endif
	},
	.probe    = fsm_i2c_probe,
	.remove   = fsm_i2c_remove,
	.id_table = fsm_i2c_id,
};

int exfsm_i2c_probe(struct i2c_client *i2c,
			const struct i2c_device_id *id)
{
	return fsm_i2c_probe(i2c, id);
}
EXPORT_SYMBOL(exfsm_i2c_probe);

int exfsm_i2c_remove(struct i2c_client *i2c)
{
	return fsm_i2c_remove(i2c);
}
EXPORT_SYMBOL(exfsm_i2c_remove);

int fsm_i2c_init(void)
{
	return i2c_add_driver(&fsm_i2c_driver);
}

int fsm_i2c_retry_pending_devices(void)
{
	int i;
	int recovered = 0;

	for (i = 0; i < ARRAY_SIZE(g_fsm_pending_devs); i++) {
		fsm_dev_t *fsm_dev = g_fsm_pending_devs[i];
		struct device *adapter_dev;
		struct device *parent_dev;
		bool adapter_resumed = false;
		bool parent_resumed = false;
		int ret;

		if (!fsm_dev || !fsm_dev->state.probe_pending || !fsm_dev->i2c)
			continue;

		adapter_dev = &fsm_dev->i2c->adapter->dev;
		parent_dev = fsm_dev->i2c->dev.parent;

		dev_info(&fsm_dev->i2c->dev, "retrying deferred fs18xx probe");
		fsm_log_pm_state(&fsm_dev->i2c->dev, "i2c-client-before-retry");
		fsm_log_pm_state(adapter_dev, "i2c-adapter-before-retry");
		if (parent_dev)
			fsm_log_pm_state(parent_dev, "i2c-parent-before-retry");
		ret = fsm_runtime_resume_device(parent_dev,
						"i2c-parent-after-resume");
		if (ret) {
			dev_err(&fsm_dev->i2c->dev,
				"failed to resume i2c parent for retry: %d", ret);
			continue;
		}
		parent_resumed = !!parent_dev && pm_runtime_enabled(parent_dev);
		ret = fsm_runtime_resume_device(adapter_dev,
						"i2c-adapter-after-resume");
		if (ret) {
			dev_err(&fsm_dev->i2c->dev,
				"failed to resume i2c adapter for retry: %d", ret);
			if (parent_resumed)
				fsm_runtime_release_device(parent_dev,
					"i2c-parent-after-release");
			continue;
		}
		adapter_resumed = pm_runtime_enabled(adapter_dev);
		fsm_vddd_on(&fsm_dev->i2c->dev);
		fsm_log_vddd_state("post-vddd-retry");
		fsm_ext_reset(fsm_dev);
		ret = fsm_probe_locked(fsm_dev, fsm_dev->i2c->addr);
		if (adapter_resumed)
			fsm_runtime_release_device(adapter_dev,
				"i2c-adapter-after-release");
		if (parent_resumed)
			fsm_runtime_release_device(parent_dev,
				"i2c-parent-after-release");
		if (ret) {
			dev_err(&fsm_dev->i2c->dev,
				"deferred detect still failing: %d", ret);
			continue;
		}

		fsm_i2c_finalize_probe(fsm_dev);
		recovered++;
	}

	return recovered;
}

void fsm_i2c_exit(void)
{
	pr_info("enter");
	i2c_del_driver(&fsm_i2c_driver);
}

#ifdef CONFIG_FSM_STUB
static int fsm_plat_probe(struct platform_device *pdev)
{
	int ret;

	if (0) { //(pdev->dev.of_node) {
		dev_set_name(&pdev->dev, "%s", "fsm-codec-stub");
	}
	pr_info("dev_name: %s", dev_name(&pdev->dev));
	fsm_vddd_on(&pdev->dev);
	// path: /sys/i2c-fsm/
	ret = fsm_sysfs_init(&pdev->dev);
	ret = fsm_codec_register(&pdev->dev, 0);
	ret = fsm_i2c_init();
	if (ret) {
		pr_err("i2c init failed: %d", ret);
		fsm_codec_unregister(&pdev->dev);
		fsm_sysfs_deinit(&pdev->dev);
		return ret;
	}

	return 0;
}

static int fsm_plat_remove(struct platform_device *pdev)
{
	pr_debug("enter");
	fsm_codec_unregister(&pdev->dev);
	fsm_sysfs_deinit(&pdev->dev);
	fsm_i2c_exit();
	fsm_vddd_off();
	dev_info(&pdev->dev, "platform removed");

	return 0;
}

#ifdef CONFIG_OF
static struct of_device_id fsm_codec_stub_dt_match[] = {
	{ .compatible = "foursemi,fsm-codec-stub" },
	{},
};
MODULE_DEVICE_TABLE(of, fsm_codec_stub_dt_match);
#else
static struct platform_device *soc_fsm_device;
#endif

static struct platform_driver soc_fsm_driver = {
	.driver = {
		.name = "fsm-codec-stub",
		.owner = THIS_MODULE,
#ifdef CONFIG_OF
		.of_match_table = fsm_codec_stub_dt_match,
#endif
	},
	.probe = fsm_plat_probe,
	.remove = fsm_plat_remove,
};

static int fsm_stub_init(void)
{
	int ret;

#ifndef CONFIG_OF
	// soc_fsm_device = platform_device_alloc("fsm-codec-stub", -1);
	soc_fsm_device = platform_device_register_simple("fsm-codec-stub",
				-1, NULL, 0);
	if (IS_ERR(soc_fsm_device)) {
		pr_err("register device failed");
		// return -ENOMEM;
		return PTR_ERR(soc_fsm_device);
	}

	ret = platform_device_add(soc_fsm_device);
	if (ret != 0) {
		platform_device_put(soc_fsm_device);
		return ret;
	}
#endif
	ret = platform_driver_register(&soc_fsm_driver);
	if (ret) {
		pr_err("register driver failed: %d", ret);
	}

	return ret;
}

static void fsm_stub_exit(void)
{
#ifndef CONFIG_OF
	if (!IS_ERR(soc_fsm_device)) {
		platform_device_unregister(soc_fsm_device);
	}
#endif
	platform_driver_unregister(&soc_fsm_driver);
}
#endif // CONFIG_FSM_STUB

static int __init fsm_mod_init(void)
{
	int ret;

#ifdef CONFIG_FSM_STUB
	ret = fsm_stub_init();
#else
	ret = fsm_i2c_init();
#endif
	if (ret) {
		pr_err("init fail: %d", ret);
		return ret;
	}
	fsm_misc_init();
	fsm_proc_init();

	return 0;
}

static void __exit fsm_mod_exit(void)
{
	fsm_proc_deinit();
	fsm_misc_deinit();
#ifdef CONFIG_FSM_STUB
	fsm_stub_exit();
#else
	fsm_i2c_exit();
#endif
}

//module_i2c_driver(fsm_i2c_driver);
late_initcall(fsm_mod_init);
module_exit(fsm_mod_exit);

MODULE_AUTHOR("FourSemi SW <support@foursemi.com>");
MODULE_DESCRIPTION("FourSemi Smart PA Driver");
MODULE_VERSION(FSM_CODE_VERSION);
MODULE_ALIAS("foursemi:"FSM_DRV_NAME);
MODULE_LICENSE("GPL");
