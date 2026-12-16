// SPDX-License-Identifier: GPL-2.0
/*
 * TCL NXTPAPER 11 (eternals_11 / MT8788) Pogo v2 Detection Driver
 *
 * Compatible: "mediatek, pogo_v2" (DTBO fragment@33, /odm/pogo_v2)
 * Hardware contract verified against stock.elf & stock_dtbos:
 *   - 6 GPIOs: vdock_in_en (16), vpower_out_en (177), pogo_id (166),
 *              vbus_con_det (108), DPI_CK_en (16), vdock_in_det (13)
 *   - 3 IRQs:  "pogo-id", "vbus-con-det", "vdock-in-det"
 *   - 7 pinctrl states: default, vdock_in_en_{high,low},
 *              vpower_out_en_{high,low}, DPI_CK_en_{high,low}
 *   - Sysfs:   pogo_id_status (RW: "keyboard_present %d\n"), pogo_fsm (RO)
 *   - Uevent:  kobject_uevent_env(KOBJ_CHANGE, {"kbd=1"/"kbd=0", NULL})
 *
 * Scope boundary: Does NOT touch RT9471 / charger current limits.
 */

#include <linux/delay.h>
#include <linux/device.h>
#include <linux/gpio.h>
#include <linux/interrupt.h>
#include <linux/kernel.h>
#include <linux/kobject.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_gpio.h>
#include <linux/pinctrl/consumer.h>
#include <linux/platform_device.h>
#include <linux/workqueue.h>

enum pogo_pin_id {
	POGO_PIN_VDOCK_IN_EN = 0,
	POGO_PIN_VPOWER_OUT_EN,
	POGO_PIN_DPI_CK_EN,
};

enum pogo_fsm_state {
	POGO_FSM_INIT = 0,
	POGO_FSM_DISCONNECTED,
	POGO_FSM_CONNECTED,
};

struct tct_pogo_v2 {
	struct device *dev;
	struct mutex lock;

	int vdock_in_en_gpio;
	int vpower_out_en_gpio;
	int pogo_id_gpio;
	int vbus_con_det_gpio;
	int dpi_ck_en_gpio;
	int vdock_in_det_gpio;

	int pogo_id_irq;
	int vbus_con_det_irq;
	int vdock_in_det_irq;

	struct pinctrl *pinctrl;
	struct pinctrl_state *pins_default;
	struct pinctrl_state *pins_vdock_in_en_high;
	struct pinctrl_state *pins_vdock_in_en_low;
	struct pinctrl_state *pins_vpower_out_en_high;
	struct pinctrl_state *pins_vpower_out_en_low;
	struct pinctrl_state *pins_dpi_ck_en_high;
	struct pinctrl_state *pins_dpi_ck_en_low;

	struct delayed_work pogo_id_work;
	bool keyboard_present;
	bool shutting_down;
	enum pogo_fsm_state fsm;
};

static struct tct_pogo_v2 *g_pogo;

static const char *pogo_fsm_str(enum pogo_fsm_state fsm)
{
	switch (fsm) {
	case POGO_FSM_CONNECTED:
		return "POGO_CONNECTED";
	case POGO_FSM_DISCONNECTED:
		return "POGO_DISCONNECTED";
	default:
		return "POGO_INIT";
	}
}

void set_pin_default_state_for_pogo(void)
{
	struct tct_pogo_v2 *pogo = g_pogo;

	if (!pogo || IS_ERR_OR_NULL(pogo->pinctrl))
		return;

	if (!IS_ERR_OR_NULL(pogo->pins_default))
		pinctrl_select_state(pogo->pinctrl, pogo->pins_default);
	if (!IS_ERR_OR_NULL(pogo->pins_vpower_out_en_low))
		pinctrl_select_state(pogo->pinctrl, pogo->pins_vpower_out_en_low);
	if (!IS_ERR_OR_NULL(pogo->pins_vdock_in_en_low))
		pinctrl_select_state(pogo->pinctrl, pogo->pins_vdock_in_en_low);
}
EXPORT_SYMBOL_GPL(set_pin_default_state_for_pogo);

int SetPogoPin(int pin, int level)
{
	struct tct_pogo_v2 *pogo = g_pogo;
	struct pinctrl_state *state = NULL;
	int gpio = -EINVAL;

	if (!pogo)
		return -ENODEV;

	switch (pin) {
	case POGO_PIN_VDOCK_IN_EN:
		state = level ? pogo->pins_vdock_in_en_high : pogo->pins_vdock_in_en_low;
		gpio = pogo->vdock_in_en_gpio;
		break;
	case POGO_PIN_VPOWER_OUT_EN:
		state = level ? pogo->pins_vpower_out_en_high : pogo->pins_vpower_out_en_low;
		gpio = pogo->vpower_out_en_gpio;
		break;
	case POGO_PIN_DPI_CK_EN:
		state = level ? pogo->pins_dpi_ck_en_high : pogo->pins_dpi_ck_en_low;
		gpio = pogo->dpi_ck_en_gpio;
		break;
	default:
		return -EINVAL;
	}

	if (!IS_ERR_OR_NULL(pogo->pinctrl) && !IS_ERR_OR_NULL(state))
		return pinctrl_select_state(pogo->pinctrl, state);

	if (gpio_is_valid(gpio))
		gpio_set_value_cansleep(gpio, !!level);

	return 0;
}
EXPORT_SYMBOL_GPL(SetPogoPin);

void send_pogo_uevent(struct device *dev, bool connected)
{
	char *envp[2];

	if (!dev)
		return;

	envp[0] = connected ? "kbd=1" : "kbd=0";
	envp[1] = NULL;
	kobject_uevent_env(&dev->kobj, KOBJ_CHANGE, envp);
	dev_info(dev, "pogo_v2 uevent sent: %s\n", envp[0]);
}
EXPORT_SYMBOL_GPL(send_pogo_uevent);

static void pogo_id_work(struct work_struct *work)
{
	struct tct_pogo_v2 *pogo = container_of(to_delayed_work(work),
						struct tct_pogo_v2, pogo_id_work);
	int i, low_cnt = 0;
	bool connected;

	if (READ_ONCE(pogo->shutting_down) || !gpio_is_valid(pogo->pogo_id_gpio))
		return;

	/* Stock 50ms x 10 debounce: active-low pogo_id indicates dock/keyboard attached */
	for (i = 0; i < 10; i++) {
		if (READ_ONCE(pogo->shutting_down))
			return;
		if (gpio_get_value_cansleep(pogo->pogo_id_gpio) == 0)
			low_cnt++;
		msleep(50);
	}

	if (READ_ONCE(pogo->shutting_down))
		return;

	connected = (low_cnt >= 8);

	mutex_lock(&pogo->lock);
	if (connected != pogo->keyboard_present || pogo->fsm == POGO_FSM_INIT) {
		pogo->keyboard_present = connected;
		pogo->fsm = connected ? POGO_FSM_CONNECTED : POGO_FSM_DISCONNECTED;
		SetPogoPin(POGO_PIN_VPOWER_OUT_EN, connected ? 1 : 0);
		send_pogo_uevent(pogo->dev, connected);
	}
	mutex_unlock(&pogo->lock);
}

irqreturn_t pogo_id_irq_handler(int irq, void *dev_id)
{
	struct tct_pogo_v2 *pogo = dev_id;

	if (pogo)
		mod_delayed_work(system_wq, &pogo->pogo_id_work, msecs_to_jiffies(20));

	return IRQ_HANDLED;
}
EXPORT_SYMBOL_GPL(pogo_id_irq_handler);

static irqreturn_t pogo_aux_irq_handler(int irq, void *dev_id)
{
	struct tct_pogo_v2 *pogo = dev_id;

	if (pogo)
		mod_delayed_work(system_wq, &pogo->pogo_id_work, msecs_to_jiffies(50));

	return IRQ_HANDLED;
}

static ssize_t pogo_id_status_show(struct device *dev,
				   struct device_attribute *attr, char *buf)
{
	struct tct_pogo_v2 *pogo = dev_get_drvdata(dev);
	int present;

	mutex_lock(&pogo->lock);
	present = pogo->keyboard_present ? 1 : 0;
	mutex_unlock(&pogo->lock);

	return scnprintf(buf, PAGE_SIZE, "keyboard_present %d\n", present);
}

static ssize_t pogo_id_status_store(struct device *dev,
				    struct device_attribute *attr,
				    const char *buf, size_t count)
{
	struct tct_pogo_v2 *pogo = dev_get_drvdata(dev);

	queue_delayed_work(system_wq, &pogo->pogo_id_work, 0);
	return count;
}

static ssize_t pogo_fsm_show(struct device *dev,
			     struct device_attribute *attr, char *buf)
{
	struct tct_pogo_v2 *pogo = dev_get_drvdata(dev);
	const char *str;

	mutex_lock(&pogo->lock);
	str = pogo_fsm_str(pogo->fsm);
	mutex_unlock(&pogo->lock);

	return scnprintf(buf, PAGE_SIZE, "%s\n", str);
}

static DEVICE_ATTR_RW(pogo_id_status);
static DEVICE_ATTR_RO(pogo_fsm);

static struct attribute *pogo_v2_attrs[] = {
	&dev_attr_pogo_id_status.attr,
	&dev_attr_pogo_fsm.attr,
	NULL,
};

static const struct attribute_group pogo_v2_attr_group = {
	.attrs = pogo_v2_attrs,
};

static void pogo_free_interrupts(struct tct_pogo_v2 *pogo)
{
	if (pogo->pogo_id_irq > 0) {
		free_irq(pogo->pogo_id_irq, pogo);
		pogo->pogo_id_irq = -EINVAL;
	}
	if (pogo->vbus_con_det_irq > 0) {
		free_irq(pogo->vbus_con_det_irq, pogo);
		pogo->vbus_con_det_irq = -EINVAL;
	}
	if (pogo->vdock_in_det_irq > 0) {
		free_irq(pogo->vdock_in_det_irq, pogo);
		pogo->vdock_in_det_irq = -EINVAL;
	}
}

static void pogo_parse_pinctrl(struct tct_pogo_v2 *pogo)
{
	pogo->pinctrl = devm_pinctrl_get(pogo->dev);
	if (IS_ERR(pogo->pinctrl)) {
		dev_warn(pogo->dev, "pogo_v2: pinctrl not available (%ld)\n",
			 PTR_ERR(pogo->pinctrl));
		pogo->pinctrl = NULL;
		return;
	}

	pogo->pins_default = pinctrl_lookup_state(pogo->pinctrl, "default");
	pogo->pins_vdock_in_en_high = pinctrl_lookup_state(pogo->pinctrl, "vdock_in_en_high");
	pogo->pins_vdock_in_en_low = pinctrl_lookup_state(pogo->pinctrl, "vdock_in_en_low");
	pogo->pins_vpower_out_en_high = pinctrl_lookup_state(pogo->pinctrl, "vpower_out_en_high");
	pogo->pins_vpower_out_en_low = pinctrl_lookup_state(pogo->pinctrl, "vpower_out_en_low");
	pogo->pins_dpi_ck_en_high = pinctrl_lookup_state(pogo->pinctrl, "DPI_CK_en_high");
	pogo->pins_dpi_ck_en_low = pinctrl_lookup_state(pogo->pinctrl, "DPI_CK_en_low");
}

static int pogo_driver_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *np = dev->of_node;
	struct tct_pogo_v2 *pogo;
	int ret;

	pogo = devm_kzalloc(dev, sizeof(*pogo), GFP_KERNEL);
	if (!pogo)
		return -ENOMEM;

	pogo->dev = dev;
	pogo->pogo_id_irq = -EINVAL;
	pogo->vbus_con_det_irq = -EINVAL;
	pogo->vdock_in_det_irq = -EINVAL;
	pogo->fsm = POGO_FSM_INIT;
	mutex_init(&pogo->lock);
	INIT_DELAYED_WORK(&pogo->pogo_id_work, pogo_id_work);

	pogo->vdock_in_en_gpio = of_get_named_gpio(np, "pogo,vdock_in_en_gpio", 0);
	pogo->vpower_out_en_gpio = of_get_named_gpio(np, "pogo,vpower_out_en_gpio", 0);
	pogo->pogo_id_gpio = of_get_named_gpio(np, "pogo,pogo_id_gpio", 0);
	pogo->vbus_con_det_gpio = of_get_named_gpio(np, "pogo,vbus_con_det_gpio", 0);
	pogo->dpi_ck_en_gpio = of_get_named_gpio(np, "pogo,DPI_CK_en_gpio", 0);
	pogo->vdock_in_det_gpio = of_get_named_gpio(np, "pogo,vdock_in_det_gpio", 0);

	pogo_parse_pinctrl(pogo);

	/* Request input GPIOs cleanly (ignore EBUSY if shared with EINT/pinctrl) */
	if (gpio_is_valid(pogo->pogo_id_gpio)) {
		if (devm_gpio_request_one(dev, pogo->pogo_id_gpio, GPIOF_IN, "pogo_id") == 0)
			dev_dbg(dev, "requested pogo_id gpio %d\n", pogo->pogo_id_gpio);
	}

	platform_set_drvdata(pdev, pogo);
	g_pogo = pogo;
	set_pin_default_state_for_pogo();

	ret = sysfs_create_group(&dev->kobj, &pogo_v2_attr_group);
	if (ret) {
		dev_err(dev, "pogo_v2: failed to create sysfs group (%d)\n", ret);
		g_pogo = NULL;
		return ret;
	}

	ret = platform_get_irq_byname(pdev, "pogo-id");
	if (ret > 0) {
		pogo->pogo_id_irq = ret;
		ret = request_threaded_irq(pogo->pogo_id_irq, NULL, pogo_id_irq_handler,
					   IRQF_TRIGGER_RISING | IRQF_TRIGGER_FALLING | IRQF_ONESHOT,
					   "pogo-id", pogo);
		if (ret) {
			dev_warn(dev, "pogo_v2: request pogo-id irq %d failed (%d)\n",
				 pogo->pogo_id_irq, ret);
			pogo->pogo_id_irq = -EINVAL;
		}
	}

	ret = platform_get_irq_byname(pdev, "vbus-con-det");
	if (ret > 0) {
		pogo->vbus_con_det_irq = ret;
		ret = request_threaded_irq(pogo->vbus_con_det_irq, NULL, pogo_aux_irq_handler,
					   IRQF_TRIGGER_RISING | IRQF_TRIGGER_FALLING | IRQF_ONESHOT,
					   "vbus-con-det", pogo);
		if (ret) {
			dev_warn(dev, "pogo_v2: request vbus-con-det irq failed (%d)\n", ret);
			pogo->vbus_con_det_irq = -EINVAL;
		}
	}

	ret = platform_get_irq_byname(pdev, "vdock-in-det");
	if (ret > 0) {
		pogo->vdock_in_det_irq = ret;
		ret = request_threaded_irq(pogo->vdock_in_det_irq, NULL, pogo_aux_irq_handler,
					   IRQF_TRIGGER_RISING | IRQF_TRIGGER_FALLING | IRQF_ONESHOT,
					   "vdock-in-det", pogo);
		if (ret) {
			dev_warn(dev, "pogo_v2: request vdock-in-det irq failed (%d)\n", ret);
			pogo->vdock_in_det_irq = -EINVAL;
		}
	}

	/* Perform initial status check after boot settles */
	schedule_delayed_work(&pogo->pogo_id_work, msecs_to_jiffies(1000));

	dev_info(dev, "pogo_v2 probed (id_gpio=%d, id_irq=%d)\n",
		 pogo->pogo_id_gpio, pogo->pogo_id_irq);
	return 0;
}

static int pogo_remove(struct platform_device *pdev)
{
	struct tct_pogo_v2 *pogo = platform_get_drvdata(pdev);

	if (!pogo)
		return 0;

	pogo_free_interrupts(pogo);
	cancel_delayed_work_sync(&pogo->pogo_id_work);
	sysfs_remove_group(&pdev->dev.kobj, &pogo_v2_attr_group);
	SetPogoPin(POGO_PIN_VPOWER_OUT_EN, 0);
	g_pogo = NULL;
	return 0;
}

static void pogo_shutdown(struct platform_device *pdev)
{
	struct tct_pogo_v2 *pogo = platform_get_drvdata(pdev);

	if (!pogo)
		return;

	/*
	 * Match stock.elf::pogo_shutdown (0xffffff8008b6a674): lightweight
	 * disable_irq() without free_irq() or shutdown-time kobject uevents.
	 */
	WRITE_ONCE(pogo->shutting_down, true);
	if (pogo->pogo_id_irq > 0)
		disable_irq(pogo->pogo_id_irq);
	if (pogo->vbus_con_det_irq > 0)
		disable_irq(pogo->vbus_con_det_irq);
	if (pogo->vdock_in_det_irq > 0)
		disable_irq(pogo->vdock_in_det_irq);
	cancel_delayed_work(&pogo->pogo_id_work);
}

static const struct of_device_id pogo_v2_of_match[] = {
	{ .compatible = "mediatek, pogo_v2" },
	{ }
};
MODULE_DEVICE_TABLE(of, pogo_v2_of_match);

static struct platform_driver pogo_v2_driver = {
	.probe = pogo_driver_probe,
	.remove = pogo_remove,
	.shutdown = pogo_shutdown,
	.driver = {
		.name = "pogo_v2",
		.of_match_table = pogo_v2_of_match,
	},
};

static int __init pogo_driver_init(void)
{
	return platform_driver_register(&pogo_v2_driver);
}

static void __exit pogo_driver_exit(void)
{
	platform_driver_unregister(&pogo_v2_driver);
}

module_init(pogo_driver_init);
module_exit(pogo_driver_exit);

MODULE_DESCRIPTION("TCL NXTPAPER 11 Pogo v2 Detection Driver");
MODULE_LICENSE("GPL v2");
