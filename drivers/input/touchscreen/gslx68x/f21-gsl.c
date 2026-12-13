// SPDX-License-Identifier: GPL-2.0-only
/* GSL3680 on the F21 Pro's original board description. Copyright 2026 alltechdev. */
#include <crypto/hash.h>
#include <linux/delay.h>
#include <linux/fb.h>
#include <linux/firmware.h>
#include <linux/i2c.h>
#include <linux/input.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/of_platform.h>
#include <linux/pinctrl/consumer.h>
#include <linux/regulator/consumer.h>
#include <linux/workqueue.h>

#include "f21-gsl-chip.h"
#include "f21-gsl-control.h"
#include "f21-gsl-debug.h"
#include "f21-gsl-proc.h"
#include "gsl_point_id.h"

#define F21_PROGRAM "stock-gsl3680.records-le.bin"
#define F21_CONFIG "stock-gsl3680.config-le.bin"
#define F21_PROGRAM_SHA "2378ff547c83be65ed4ecf88a57cf6c98fc35c9002759960347aa36c5a53f7c7"
#define F21_CONFIG_SHA "fe95968a7913186d5fef5e4062a8f22f8acf1024075e41ba3bc85f3de7c1e9ca"
#define F21_SCREEN_OFF BIT(0)
#define F21_SYSTEM_SLEEP BIT(1)
#define F21_REMOVING BIT(2)
#define F21_PROC_STOP BIT(4)
#define F21_PROC_RESUME_DELAY 300

/* The point algorithm has shared history. Retain single-owner semantics. */
static atomic_t algorithm_busy = ATOMIC_INIT(0);

struct f21_touch {
	struct device *dev;
	struct i2c_client *bus;
	struct platform_device *panel;
	struct regulator *supply;
	struct pinctrl *pins;
	struct pinctrl_state *low, *high, *interrupt;
	const struct firmware *program, *config;
	struct input_dev *input;
	struct f21_gsl_chip chip;
	struct f21_gsl_history history;
	struct f21_control control;
	struct f21_gsl_proc *proc;
	/* Lock order: proc context -> lifecycle -> io. Lifecycle serializes
	 * panel/PM/proc producer transitions; IRQ/monitor take only io. Never
	 * synchronize IRQ/work or remove proc while holding the I/O mutex.
	 */
	struct mutex lifecycle;
	/* Protects controller transfers, algorithm state and mutable config. */
	struct mutex io;
	struct delayed_work monitor;
	struct notifier_block display;
	unsigned int paused;
	int irq;
	unsigned int monitor_errors;
	bool ready;
	bool reset_held;
	bool debug_registered;
	u32 parameters[F21_GSL_ID_SIZE / sizeof(u32)];
};

static int f21_firmware(struct device *dev, const char *name, unsigned int size,
			const char *digest, const struct firmware **result)
{
	struct crypto_shash *tfm;
	struct shash_desc *desc;
	const struct firmware *fw;
	u8 expected[32], actual[32];
	int ret;

	ret = request_firmware(&fw, name, dev);
	if (ret)
		return ret;
	ret = -EINVAL;
	if (fw->size != size || hex2bin(expected, digest, sizeof(expected)))
		goto release;
	tfm = crypto_alloc_shash("sha256", 0, 0);
	if (IS_ERR(tfm)) {
		ret = PTR_ERR(tfm);
		goto release;
	}
	desc = kzalloc(sizeof(*desc) + crypto_shash_descsize(tfm), GFP_KERNEL);
	if (!desc) {
		ret = -ENOMEM;
	} else {
		desc->tfm = tfm;
		ret = crypto_shash_digest(desc, fw->data, fw->size, actual);
		kfree(desc);
	}
	crypto_free_shash(tfm);
	if (!ret && memcmp(expected, actual, sizeof(actual)))
		ret = -EBADMSG;
	if (!ret) {
		*result = fw;
		return 0;
	}
release:
	release_firmware(fw);
	return ret;
}

static int f21_read(void *ctx, u8 reg, u8 length, u8 *data)
{
	struct f21_touch *t = ctx;

	return i2c_smbus_read_i2c_block_data(t->bus, reg, length, data);
}

static int f21_write(void *ctx, u8 reg, u8 length, const u8 *data)
{
	struct f21_touch *t = ctx;

	return i2c_smbus_write_i2c_block_data(t->bus, reg, length, data);
}

static void f21_event(void *ctx, unsigned int type, unsigned int code, int value)
{
	struct f21_touch *t = ctx;

	input_event(t->input, type, code, value);
}

static int f21_reset(void *ctx, bool high)
{
	struct f21_touch *t = ctx;
	int error = pinctrl_select_state(t->pins, high ? t->high : t->low);

	if (!error)
		t->reset_held = !high;
	return error;
}

static int f21_ids(void *ctx)
{
	struct f21_touch *t = ctx;

	/* Keep the established stock algorithm API spelling. Its mutable
	 * input is initialized once, so diagnostic id edits survive reset.
	 */
	gsl_DataInit(t->parameters);
	return 0;
}

static void f21_release_contacts(struct f21_touch *t)
{
	struct gsl_touch_info empty = { };

	f21_gsl_emit(&t->chip.io, &t->history, &empty);
	memset(&t->history, 0, sizeof(t->history));
}

static irqreturn_t f21_interrupt(int irq, void *data)
{
	struct f21_touch *t = data;
	struct gsl_touch_info frame;
	int ret;

	/* Stock samples IRQ service time before monitor/proc busy checks. */
	tpd_debug_set_time();
	mutex_lock(&t->io);
	if (!t->ready)
		goto out;
	ret = f21_gsl_read_frame(&t->chip.io, &frame);
	if (ret)
		goto failed;
	gsl_alg_id_main(&frame);
	ret = f21_gsl_apply_mask(&t->chip.io, gsl_mask_tiaoping());
	if (!ret) {
		f21_gsl_emit(&t->chip.io, &t->history, &frame);
		goto out;
	}
failed:
	dev_err_ratelimited(t->dev, "touch transfer failed (%d)\n", ret);
	f21_release_contacts(t);
out:
	mutex_unlock(&t->io);
	return IRQ_HANDLED;
}

static void f21_monitor(struct work_struct *work)
{
	struct f21_touch *t = container_of(to_delayed_work(work), struct f21_touch,
					  monitor);
	int ret;

	mutex_lock(&t->io);
	ret = t->ready ? f21_gsl_monitor(&t->chip) : 1;
	/* A transient transfer error can clear on the next sample. Repeated
	 * failures need the reset sequence even without a readable heartbeat.
	 */
	if (ret < 0 && ++t->monitor_errors >= 2) {
		dev_err_ratelimited(t->dev, "restarting after monitor I/O failures (%d)\n", ret);
		ret = 1;
	}
	if (ret >= 0)
		t->monitor_errors = 0;
	if (ret > 0) {
		t->ready = false;
		f21_release_contacts(t);
		ret = f21_gsl_load(&t->chip);
		if (!ret)
			ret = f21_gsl_check_memory(&t->chip);
		t->ready = !ret;
	}
	if (ret < 0)
		dev_err_ratelimited(t->dev, "controller monitor failed (%d)\n", ret);
	mutex_unlock(&t->io);
	schedule_delayed_work(&t->monitor, ret < 0 ? 1000 : 100);
}

/* Stop both producers before reset. The thread and monitor take only io.
 * A framebuffer wake must not restart the controller during system sleep.
 */
static int f21_pause(struct f21_touch *t, unsigned int reason, bool stop)
{
	unsigned int was;
	int ret = 0;

	mutex_lock(&t->lifecycle);
	was = t->paused;
	if (stop)
		t->paused |= reason;
	else
		t->paused &= ~reason;
	if (!was && t->paused) {
		disable_irq(t->irq);
		cancel_delayed_work_sync(&t->monitor);
		mutex_lock(&t->io);
		t->ready = false;
		f21_release_contacts(t);
		ret = f21_reset(t, false);
		mutex_unlock(&t->io);
	} else if ((t->paused & ~F21_PROC_STOP) && !(was & ~F21_PROC_STOP)) {
		/* Diagnostic stop already disabled producers, but display/system
		 * sleep still requires the electrical reset-low policy.
		 */
		mutex_lock(&t->io);
		ret = f21_reset(t, false);
		mutex_unlock(&t->io);
	} else if (was && !t->paused) {
		mutex_lock(&t->io);
		ret = f21_gsl_boot(&t->chip, true);
		t->monitor_errors = 0;
		t->ready = !ret;
		mutex_unlock(&t->io);
		schedule_delayed_work(&t->monitor, ret ? 100 : 300);
		enable_irq(t->irq);
	}
	mutex_unlock(&t->lifecycle);
	if (ret)
		dev_err(t->dev, "touch power transition failed (%d)\n", ret);
	return ret;
}

#include "f21-gsl-proc-device.h"

static int f21_blank(struct notifier_block *nb, unsigned long event, void *data)
{
	struct f21_touch *t = container_of(nb, struct f21_touch, display);
	struct fb_event *fb = data;
	int blank;

	if (event != FB_EVENT_BLANK || !fb || !fb->data)
		return NOTIFY_DONE;
	blank = *(int *)fb->data;
	if (blank == FB_BLANK_UNBLANK || blank == FB_BLANK_POWERDOWN)
		f21_pause(t, F21_SCREEN_OFF, blank == FB_BLANK_POWERDOWN);
	return NOTIFY_OK;
}

static int __maybe_unused f21_suspend(struct device *dev)
{
	struct f21_touch *t = dev_get_drvdata(dev);
	int ret = f21_pause(t, F21_SYSTEM_SLEEP, true);

	if (ret)
		f21_pause(t, F21_SYSTEM_SLEEP, false);
	return ret;
}

static int __maybe_unused f21_resume(struct device *dev)
{
	return f21_pause(dev_get_drvdata(dev), F21_SYSTEM_SLEEP, false);
}

static SIMPLE_DEV_PM_OPS(f21_pm, f21_suspend, f21_resume);

static int f21_panel(struct f21_touch *t)
{
	struct device_node *np = of_find_node_by_path("/touch");
	u32 size[2];
	int ret;

	if (!np)
		return -ENODEV;
	ret = -ENODEV;
	if (!of_device_is_available(np) || !of_device_is_compatible(np, "goodix,touch") ||
	    of_property_read_u32_array(np, "lcm-resolution", size, 2) ||
	    size[0] != 480 || size[1] != 640)
		goto done;
	t->panel = of_find_device_by_node(np);
	if (!t->panel) {
		ret = -EPROBE_DEFER;
		goto done;
	}
	t->irq = platform_get_irq(t->panel, 0);
	if (t->irq <= 0) {
		ret = t->irq ? t->irq : -EINVAL;
		goto done;
	}
	ret = 0;
done:
	of_node_put(np);
	return ret;
}

static int f21_prepare_pins(struct f21_touch *t, struct device *owner)
{
	t->pins = pinctrl_get(owner);
	if (IS_ERR(t->pins))
		return PTR_ERR(t->pins);
	t->low = pinctrl_lookup_state(t->pins, "state_rst_output0");
	if (IS_ERR(t->low))
		return PTR_ERR(t->low);
	t->high = pinctrl_lookup_state(t->pins, "state_rst_output1");
	if (IS_ERR(t->high))
		return PTR_ERR(t->high);
	t->interrupt = pinctrl_lookup_state(t->pins, "state_eint_as_int");
	return PTR_ERR_OR_ZERO(t->interrupt);
}

static int f21_startup(struct f21_touch *t)
{
	int ret;

	msleep(100);
	ret = f21_reset(t, true);
	if (ret)
		return ret;
	msleep(100);
	ret = pinctrl_select_state(t->pins, t->interrupt);
	if (ret)
		return ret;
	msleep(100);
	/* Stock waits another 100 ms while its IRQ is disabled. The new
	 * driver has not requested an IRQ yet, so no disable is needed.
	 */
	msleep(100);
	ret = f21_gsl_boot(&t->chip, false);
	if (ret)
		return ret;
	return pinctrl_select_state(t->pins, t->interrupt);
}

static int f21_register_input(struct f21_touch *t)
{
	/* Preserve the stock /devices/virtual/input hierarchy. */
	struct input_dev *input = input_allocate_device();
	int ret;

	if (!input)
		return -ENOMEM;
	input->name = "mtk-tpd";
	__set_bit(INPUT_PROP_DIRECT, input->propbit);
	input_set_capability(input, EV_KEY, BTN_TOUCH);
	input_set_capability(input, EV_KEY, BTN_TOOL_FINGER);
	input_set_abs_params(input, ABS_MT_POSITION_X, 0, 480, 0, 0);
	input_set_abs_params(input, ABS_MT_POSITION_Y, 0, 640, 0, 0);
	input_set_abs_params(input, ABS_MT_TOUCH_MAJOR, 0, 100, 0, 0);
	input_set_abs_params(input, ABS_MT_TOUCH_MINOR, 0, 100, 0, 0);
	input_set_abs_params(input, ABS_MT_TRACKING_ID, 0, 11, 0, 0);
	ret = input_register_device(input);
	if (ret)
		input_free_device(input);
	else
		t->input = input;
	return ret;
}

static void f21_free(struct f21_touch *t)
{
	/* All callers are outside lifecycle/I/O locks. */
	f21_gsl_proc_unregister(t->proc);
	t->proc = NULL;
	if (t->debug_registered) {
		tpd_log_exit();
		t->debug_registered = false;
	}
	if (t->input)
		input_unregister_device(t->input);
	if (!IS_ERR_OR_NULL(t->pins))
		pinctrl_put(t->pins);
	if (!IS_ERR_OR_NULL(t->supply))
		regulator_put(t->supply);
	if (t->panel)
		put_device(&t->panel->dev);
	if (t->bus)
		i2c_unregister_device(t->bus);
	release_firmware(t->config);
	release_firmware(t->program);
	atomic_set(&algorithm_busy, 0);
}

static int f21_probe(struct i2c_client *client, const struct i2c_device_id *id)
{
	struct device *dev = &client->dev;
	struct f21_touch *t;
	int ret;

	if (!of_machine_is_compatible("mediatek,MT6761") || client->addr != 0x62 ||
	    !dev->of_node || !of_node_name_eq(dev->of_node, "cap_touch") ||
	    client->adapter->nr != 0 || !client->adapter->dev.parent)
		return -ENODEV;
	if (!i2c_check_functionality(client->adapter, I2C_FUNC_SMBUS_I2C_BLOCK))
		return -EOPNOTSUPP;
	t = devm_kzalloc(dev, sizeof(*t), GFP_KERNEL);
	if (!t)
		return -ENOMEM;
	if (atomic_cmpxchg(&algorithm_busy, 0, 1))
		return -EBUSY;

	i2c_set_clientdata(client, t);
	t->dev = dev;
	mutex_init(&t->io);
	mutex_init(&t->lifecycle);
	INIT_DELAYED_WORK(&t->monitor, f21_monitor);
	t->display.notifier_call = f21_blank;
	t->chip.io = (struct f21_gsl_io) { t, f21_read, f21_write, f21_event };
	t->chip.delay = msleep;
	t->chip.reset = f21_reset;
	t->chip.init_id = f21_ids;

	ret = f21_panel(t);
	if (ret)
		goto free;
	ret = f21_firmware(dev, F21_PROGRAM, F21_GSL_FW_SIZE, F21_PROGRAM_SHA, &t->program);
	if (ret)
		goto free;
	ret = f21_firmware(dev, F21_CONFIG, F21_GSL_ID_SIZE, F21_CONFIG_SHA, &t->config);
	if (ret)
		goto free;
	memcpy(t->parameters, t->config->data, F21_GSL_ID_SIZE);
	t->chip.firmware = t->program->data;
	ret = f21_gsl_validate_layout(t->chip.firmware, t->program->size);
	if (ret)
		goto free;
	/* Reserve 0x40 separately. Changing client->addr in place would hide
	 * conflicts and leave sysfs inconsistent with the active address.
	 */
	t->bus = i2c_new_dummy(client->adapter, F21_GSL_ADDR);
	if (!t->bus) {
		ret = -EBUSY;
		goto free;
	}
	t->supply = regulator_get(&t->panel->dev, "vtouch");
	if (IS_ERR(t->supply)) {
		ret = PTR_ERR(t->supply);
		goto free;
	}
	ret = regulator_set_voltage(t->supply, 2800000, 2800000);
	if (ret)
		goto free;
	ret = f21_prepare_pins(t, client->adapter->dev.parent);
	if (ret)
		goto free;
	ret = f21_reset(t, false);
	if (ret)
		goto free;
	msleep(100);
	ret = regulator_enable(t->supply);
	if (ret)
		goto free;
	ret = f21_startup(t);
	if (ret)
		goto power_off;
	ret = f21_register_input(t);
	if (ret)
		goto power_off;
	t->ready = true;
	ret = request_threaded_irq(t->irq, NULL, f21_interrupt,
				   IRQF_ONESHOT | IRQF_TRIGGER_RISING, "TOUCH_PANEL-eint", t);
	if (ret)
		goto power_off;
	schedule_delayed_work(&t->monitor, 1000);
	ret = fb_register_client(&t->display);
	if (ret)
		goto stop;
	ret = f21_control_register(&t->control, t->panel->dev.of_node);
	if (ret)
		goto unregister_display;
	ret = f21_proc_register_touch(t);
	if (ret)
		goto unregister_control;
	ret = tpd_log_init();
	if (ret)
		goto unregister_proc;
	t->debug_registered = true;
	f21_touch_bound(true);
	dev_info(dev, "GSL3680 at 0x40, algorithm %08x, page read errors %u\n",
		 gsl_version_id(), t->chip.page_read_errors);
	return 0;

unregister_proc:
	f21_gsl_proc_unregister(t->proc);
	t->proc = NULL;
unregister_control:
	misc_deregister(&t->control.misc);
unregister_display:
	fb_unregister_client(&t->display);
stop:
	f21_pause(t, F21_REMOVING, true);
	free_irq(t->irq, t);
power_off:
	f21_reset(t, false);
	regulator_disable(t->supply);
free:
	f21_free(t);
	return ret;
}

static int f21_remove(struct i2c_client *client)
{
	struct f21_touch *t = i2c_get_clientdata(client);

	f21_gsl_proc_unregister(t->proc);
	t->proc = NULL;
	f21_touch_bound(false);
	misc_deregister(&t->control.misc);
	fb_unregister_client(&t->display);
	f21_pause(t, F21_REMOVING, true);
	free_irq(t->irq, t);
	regulator_disable(t->supply);
	f21_free(t);
	return 0;
}

static const struct of_device_id f21_match[] = {
	{ .compatible = "mediatek,cap_touch" },
	{ }
};
MODULE_DEVICE_TABLE(of, f21_match);

static const struct i2c_device_id f21_ids_table[] = {
	{ "gsl3680", 0 },
	{ }
};
MODULE_DEVICE_TABLE(i2c, f21_ids_table);

static struct i2c_driver f21_driver = {
	.driver = {
		.name = "gsl3680",
		.of_match_table = f21_match,
		.pm = &f21_pm,
#ifdef MODULE
		.probe_type = PROBE_PREFER_ASYNCHRONOUS,
#else
		.probe_type = PROBE_FORCE_SYNCHRONOUS,
#endif
	},
	.probe = f21_probe,
	.remove = f21_remove,
	.id_table = f21_ids_table,
};

#ifdef MODULE
module_i2c_driver(f21_driver);
#else
/*
 * kernel_init() drains the async probe domain before executing /init.
 * On this board the two GSL uploads take several seconds. Register on
 * the long workqueue after the board buses are ready so that the driver
 * core probes synchronously in this worker. Keep the probe atomic from
 * the device model's perspective: a failed upload must still fail probe.
 * The worker and probe must stay resident after free_initmem().
 */
static void f21_register_driver(struct work_struct *work)
{
	int ret = i2c_add_driver(&f21_driver);

	if (ret)
		pr_err("gsl3680: I2C driver registration failed: %d\n", ret);
}
static DECLARE_WORK(f21_register_work, f21_register_driver);

static int __init f21_touch_init(void)
{
	queue_work(system_long_wq, &f21_register_work);
	return 0;
}
late_initcall_sync(f21_touch_init);
#endif

MODULE_FIRMWARE(F21_PROGRAM);
MODULE_FIRMWARE(F21_CONFIG);
MODULE_DESCRIPTION("Qin F21 Pro GSL3680 touchscreen");
MODULE_LICENSE("GPL");
