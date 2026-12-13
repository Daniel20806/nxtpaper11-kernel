// SPDX-License-Identifier: GPL-2.0
/*
 * Dual Hall magnetic switch driver (hall_1 / hall_2)
 * Reconstructed from TCL NXTPAPER 11 (eternals_11) stock kernel.
 */

#include <linux/device.h>
#include <linux/gpio.h>
#include <linux/init.h>
#include <linux/input.h>
#include <linux/interrupt.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_gpio.h>
#include <linux/of_irq.h>
#include <linux/platform_device.h>
#include <linux/pm_wakeup.h>
#include <linux/slab.h>
#include <linux/workqueue.h>

#define HALL_DEFAULT_KEYCODE_UP		0x24a /* 586 */
#define HALL_DEFAULT_KEYCODE_DOWN	0x24b /* 587 */

struct hall_switch_data {
	int irq;
	int gpio;
	u32 keycode_up;
	u32 keycode_down;
	struct input_dev *input_dev;
	struct workqueue_struct *wq;
	struct work_struct work;
	struct platform_device *pdev;
	struct device *cls_dev;
	int status;
	bool ready;
	struct wakeup_source *ws;
};

static struct class *hall_switch_class;
static DEFINE_MUTEX(hall_class_lock);
static int hall_class_refcnt;

static irqreturn_t interrupt_hall_irq(int irq, void *dev_id)
{
	struct platform_device *pdev = dev_id;
	struct hall_switch_data *data = platform_get_drvdata(pdev);

	if (data && data->ready) {
		disable_irq_nosync(data->irq);
		queue_work(data->wq, &data->work);
	}
	return IRQ_HANDLED;
}

static void do_hall_work(struct work_struct *work)
{
	struct hall_switch_data *data =
		container_of(work, struct hall_switch_data, work);
	int val;
	u32 code;

	if (data->ws)
		pm_wakeup_ws_event(data->ws, jiffies_to_msecs(125), false);

	val = gpio_get_value_cansleep(data->gpio);
	data->status = val;
	code = (val == 0) ? data->keycode_down : data->keycode_up;

	input_report_key(data->input_dev, code, 1);
	input_report_key(data->input_dev, code, 0);
	input_sync(data->input_dev);

	pr_info("hall_switch: %s gpio=%d -> EV_KEY 0x%x\n",
		data->pdev->name, val, code);

	enable_irq(data->irq);
}

static ssize_t hall_status_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	struct hall_switch_data *data = dev_get_drvdata(dev);
	int val;

	if (!data)
		return -ENODEV;

	val = gpio_get_value_cansleep(data->gpio);
	data->status = val;
	return scnprintf(buf, PAGE_SIZE, "%d\n", val);
}

static DEVICE_ATTR_RO(hall_status);

static int hall_probe(struct platform_device *pdev)
{
	struct device_node *np = pdev->dev.of_node;
	struct hall_switch_data *data;
	int ret;

	if (!np)
		return -ENODEV;

	data = devm_kzalloc(&pdev->dev, sizeof(*data), GFP_KERNEL);
	if (!data)
		return -ENOMEM;

	data->pdev = pdev;
	data->gpio = of_get_named_gpio(np, "hall-gpio", 0);
	if (!gpio_is_valid(data->gpio)) {
		dev_err(&pdev->dev, "invalid hall-gpio (%d)\n", data->gpio);
		return -EINVAL;
	}

	ret = gpio_request_one(data->gpio, GPIOF_IN, pdev->name);
	if (ret) {
		dev_err(&pdev->dev, "gpio_request(%d) failed: %d\n",
			data->gpio, ret);
		return ret;
	}

	data->irq = irq_of_parse_and_map(np, 0);
	if (!data->irq) {
		data->irq = gpio_to_irq(data->gpio);
		if (data->irq < 0) {
			ret = data->irq;
			dev_err(&pdev->dev, "failed to map hall irq: %d\n", ret);
			goto err_gpio;
		}
	}

	if (of_property_read_u32(np, "linux,keycode_down", &data->keycode_down))
		data->keycode_down = HALL_DEFAULT_KEYCODE_DOWN;
	if (of_property_read_u32(np, "linux,keycode_up", &data->keycode_up))
		data->keycode_up = HALL_DEFAULT_KEYCODE_UP;

	data->input_dev = input_allocate_device();
	if (!data->input_dev) {
		ret = -ENOMEM;
		goto err_gpio;
	}
	data->input_dev->name = pdev->name;
	data->input_dev->dev.parent = &pdev->dev;
	input_set_capability(data->input_dev, EV_KEY, data->keycode_down);
	input_set_capability(data->input_dev, EV_KEY, data->keycode_up);

	ret = input_register_device(data->input_dev);
	if (ret) {
		dev_err(&pdev->dev, "input_register_device failed: %d\n", ret);
		input_free_device(data->input_dev);
		goto err_gpio;
	}

	data->wq = create_singlethread_workqueue(pdev->name);
	if (!data->wq) {
		ret = -ENOMEM;
		goto err_input;
	}
	INIT_WORK(&data->work, do_hall_work);
	data->ws = wakeup_source_register(&pdev->dev, pdev->name);

	platform_set_drvdata(pdev, data);

	ret = request_threaded_irq(data->irq, NULL, interrupt_hall_irq,
				   IRQF_TRIGGER_RISING | IRQF_TRIGGER_FALLING |
				   IRQF_ONESHOT, pdev->name, pdev);
	if (ret) {
		dev_err(&pdev->dev, "request_threaded_irq(%d) failed: %d\n",
			data->irq, ret);
		goto err_wq;
	}
	enable_irq_wake(data->irq);

	mutex_lock(&hall_class_lock);
	if (!hall_switch_class) {
		hall_switch_class = class_create(THIS_MODULE, "hall_switch");
		if (IS_ERR(hall_switch_class)) {
			ret = PTR_ERR(hall_switch_class);
			hall_switch_class = NULL;
			mutex_unlock(&hall_class_lock);
			goto err_irq;
		}
	}
	hall_class_refcnt++;
	mutex_unlock(&hall_class_lock);

	data->cls_dev = device_create(hall_switch_class, &pdev->dev, 0,
				      data, "%s", pdev->name);
	if (IS_ERR(data->cls_dev)) {
		ret = PTR_ERR(data->cls_dev);
		data->cls_dev = NULL;
		dev_err(&pdev->dev, "device_create failed: %d\n", ret);
		goto err_class;
	}

	ret = device_create_file(data->cls_dev, &dev_attr_hall_status);
	if (ret) {
		dev_err(&pdev->dev, "device_create_file(hall_status) failed: %d\n",
			ret);
		goto err_dev;
	}

	data->ready = true;
	dev_info(&pdev->dev, "probed gpio=%d irq=%d up=0x%x down=0x%x\n",
		 data->gpio, data->irq, data->keycode_up, data->keycode_down);
	return 0;

err_dev:
	device_unregister(data->cls_dev);
	data->cls_dev = NULL;
err_class:
	mutex_lock(&hall_class_lock);
	if (--hall_class_refcnt == 0 && hall_switch_class) {
		class_destroy(hall_switch_class);
		hall_switch_class = NULL;
	}
	mutex_unlock(&hall_class_lock);
err_irq:
	disable_irq_wake(data->irq);
	free_irq(data->irq, pdev);
err_wq:
	wakeup_source_unregister(data->ws);
	destroy_workqueue(data->wq);
err_input:
	input_unregister_device(data->input_dev);
err_gpio:
	gpio_free(data->gpio);
	return ret;
}

static int hall_remove(struct platform_device *pdev)
{
	struct hall_switch_data *data = platform_get_drvdata(pdev);

	if (!data)
		return 0;

	data->ready = false;
	disable_irq_wake(data->irq);
	free_irq(data->irq, pdev);
	cancel_work_sync(&data->work);
	destroy_workqueue(data->wq);
	wakeup_source_unregister(data->ws);

	if (data->cls_dev) {
		device_remove_file(data->cls_dev, &dev_attr_hall_status);
		device_unregister(data->cls_dev);
	}
	mutex_lock(&hall_class_lock);
	if (--hall_class_refcnt == 0 && hall_switch_class) {
		class_destroy(hall_switch_class);
		hall_switch_class = NULL;
	}
	mutex_unlock(&hall_class_lock);

	input_unregister_device(data->input_dev);
	gpio_free(data->gpio);
	return 0;
}

static const struct of_device_id hall_of_match[] = {
	{ .compatible = "mediatek,hall_switch_1" },
	{ .compatible = "mediatek,hall_switch_2" },
	{ }
};
MODULE_DEVICE_TABLE(of, hall_of_match);

static struct platform_driver hall_driver = {
	.probe = hall_probe,
	.remove = hall_remove,
	.driver = {
		.name = "hall_switch",
		.of_match_table = hall_of_match,
	},
};

module_platform_driver(hall_driver);

MODULE_DESCRIPTION("TCL NXTPAPER 11 Dual Hall Switch Driver");
MODULE_LICENSE("GPL v2");
