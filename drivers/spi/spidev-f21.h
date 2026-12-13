/* SPDX-License-Identifier: GPL-2.0-only */
/* F21 Pro SPI3 consumer infrared extension. Copyright (C) 2026 alltechdev */
#ifndef SPIDEV_F21_H
#define SPIDEV_F21_H

#include <linux/delay.h>
#include <linux/gpio.h>
#include <linux/kthread.h>
#include <linux/of_gpio.h>
#include <linux/regulator/consumer.h>

/*
 * The original overlay selects the generic ge,achc binding. Match the
 * actual board node and physical chip select before touching its supply.
 * The enclosing spidev buf_lock serializes transfers with power changes.
 */
struct f21_ir {
	struct regulator *supply;
	int enable_gpio;
	bool powered;
	struct task_struct *worker;
	struct mutex worker_lock;
	s64 count;
};

static void f21_ir_gpio_off(void *context)
{
	struct f21_ir *ir = context;

	gpio_set_value_cansleep(ir->enable_gpio, 0);
}

static int f21_ir_probe(struct spidev_data *data)
{
	struct spi_device *spi = data->spi;
	struct device *dev = &spi->dev;
	struct device_node *node = dev->of_node;
	struct f21_ir *ir;
	int ret;

	if (!node || spi->master->bus_num != 3 || spi->chip_select ||
	    !of_device_is_compatible(node, "ge,achc") ||
	    !of_node_name_eq(node, "spi-ir"))
		return 0;

	ir = devm_kzalloc(dev, sizeof(*ir), GFP_KERNEL);
	if (!ir)
		return -ENOMEM;
	mutex_init(&ir->worker_lock);
	ir->enable_gpio = of_get_named_gpio(node, "en_gpio", 0);
	if (ir->enable_gpio == -EPROBE_DEFER)
		return -EPROBE_DEFER;
	if (gpio_is_valid(ir->enable_gpio)) {
		ret = devm_gpio_request_one(dev, ir->enable_gpio, GPIOF_OUT_INIT_HIGH,
					    "ir_en_gpio");
		if (ret)
			return ret;
		ret = devm_add_action_or_reset(dev, f21_ir_gpio_off, ir);
		if (ret)
			return ret;
	} else if (ir->enable_gpio != -ENOENT) {
		return ir->enable_gpio < 0 ? ir->enable_gpio : -EINVAL;
	}

	ir->supply = devm_regulator_get_exclusive(dev, "ir");
	if (IS_ERR(ir->supply))
		return PTR_ERR(ir->supply);
	ret = regulator_set_voltage(ir->supply, 3300000, 3300000);
	if (ret)
		return ret;
	ret = regulator_enable(ir->supply);
	if (ret)
		return ret;
	ir->powered = true;
	data->ir = ir;
	return 0;
}

static int f21_ir_set_power(struct spidev_data *data, bool on)
{
	struct f21_ir *ir = data->ir;
	int ret = 0;

	if (!ir || ir->powered == on)
		return 0;
	if (gpio_is_valid(ir->enable_gpio)) {
		gpio_set_value_cansleep(ir->enable_gpio, on);
	} else if (on) {
		/*
		 * Stock requests 2.8 V here. The live vcn33_wifi constraints
		 * reject that request. Keep the 3.3 V probe vote in that case.
		 */
		ret = regulator_set_voltage(ir->supply, 2800000, 2800000);
		if (ret == -EINVAL)
			ret = regulator_set_voltage(ir->supply, 3300000, 3300000);
		if (!ret)
			ret = regulator_enable(ir->supply);
	} else {
		ret = regulator_disable(ir->supply);
	}
	if (!ret)
		ir->powered = on;
	return ret;
}

static int f21_ir_test(struct spidev_data *data)
{
	struct spi_transfer xfer = {
		.len = 8,
		.bits_per_word = 8,
		.speed_hz = 30400,
	};
	u8 *tx;
	int ret;

	/* DMA-safe storage. Per-transfer rate leaves HAL settings intact. */
	tx = kmalloc(xfer.len, GFP_KERNEL);
	if (!tx)
		return -ENOMEM;
	memset(tx, 0xff, xfer.len);
	xfer.tx_buf = tx;
	mutex_lock(&data->buf_lock);
	if (data->spi && data->ir->powered)
		ret = spi_sync_transfer(data->spi, &xfer, 1);
	else
		ret = -ESHUTDOWN;
	mutex_unlock(&data->buf_lock);
	kfree(tx);
	return ret;
}

static int f21_ir_worker(void *arg)
{
	struct spidev_data *data = arg;

	while (!kthread_should_stop()) {
		int ret = f21_ir_test(data);

		msleep(500);
		if (ret != -ESHUTDOWN)
			data->ir->count++;
	}
	return 0;
}

static void f21_ir_stop(struct f21_ir *ir)
{
	if (ir->worker) {
		kthread_stop(ir->worker);
		ir->worker = NULL;
	}
}

static ssize_t ir_show(struct device *dev, struct device_attribute *attr,
		       char *buf)
{
	struct spidev_data *data = dev_get_drvdata(dev);
	struct f21_ir *ir = data->ir;
	ssize_t ret;

	mutex_lock(&ir->worker_lock);
	f21_ir_stop(ir);
	ret = scnprintf(buf, PAGE_SIZE, "ir_led_test_count=%lld\n", ir->count);
	mutex_unlock(&ir->worker_lock);
	return ret;
}

static ssize_t ir_store(struct device *dev, struct device_attribute *attr,
			const char *buf, size_t count)
{
	struct spidev_data *data = dev_get_drvdata(dev);
	struct f21_ir *ir = data->ir;
	struct task_struct *worker;
	ssize_t ret = count;

	mutex_lock(&ir->worker_lock);
	if (!ir->worker) {
		worker = kthread_run(f21_ir_worker, data, "ir_red_test");
		if (IS_ERR(worker))
			ret = PTR_ERR(worker);
		else
			ir->worker = worker;
	}
	mutex_unlock(&ir->worker_lock);
	return ret;
}

static ssize_t test_show(struct device *dev, struct device_attribute *attr,
			 char *buf)
{
	return f21_ir_test(dev_get_drvdata(dev));
}

static ssize_t test_store(struct device *dev, struct device_attribute *attr,
			  const char *buf, size_t count)
{
	int ret = f21_ir_test(dev_get_drvdata(dev));

	if (ret)
		return ret;
	return count;
}

static DEVICE_ATTR(ir, 0640, ir_show, ir_store);
static DEVICE_ATTR(test, 0640, test_show, test_store);

static struct attribute *f21_ir_attrs[] = {
	&dev_attr_ir.attr,
	&dev_attr_test.attr,
	NULL,
};
ATTRIBUTE_GROUPS(f21_ir);

static int __maybe_unused f21_ir_pm(struct device *dev, bool on)
{
	struct spidev_data *data = dev_get_drvdata(dev);
	int ret;

	mutex_lock(&data->buf_lock);
	ret = f21_ir_set_power(data, on);
	mutex_unlock(&data->buf_lock);
	return ret;
}

static int __maybe_unused f21_ir_suspend(struct device *dev)
{
	return f21_ir_pm(dev, false);
}

static int __maybe_unused f21_ir_resume(struct device *dev)
{
	return f21_ir_pm(dev, true);
}

static SIMPLE_DEV_PM_OPS(f21_ir_pm_ops, f21_ir_suspend, f21_ir_resume);

/* Invoked after class device removal has drained all attribute callbacks. */
static void f21_ir_remove(struct spidev_data *data)
{
	struct f21_ir *ir = data->ir;

	if (!ir)
		return;
	f21_ir_stop(ir);
	mutex_lock(&data->buf_lock);
	if (gpio_is_valid(ir->enable_gpio))
		gpio_set_value_cansleep(ir->enable_gpio, 0);
	if ((ir->powered || gpio_is_valid(ir->enable_gpio)) &&
	    regulator_disable(ir->supply))
		pr_err("spidev: F21 IR regulator disable failed\n");
	data->ir = NULL;
	mutex_unlock(&data->buf_lock);
}

#endif
