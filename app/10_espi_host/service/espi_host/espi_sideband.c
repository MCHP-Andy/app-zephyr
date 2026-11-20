/*
 * eSPI Host emulator - side-band signals (ESPI_RESET#, ALERT#)
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>

#include <zephyr/devicetree.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/init.h>
#include <zephyr/logging/log.h>

#include <interface/espi_phy.h>

LOG_MODULE_REGISTER(espi_sideband, CONFIG_ESPI_HOST_LOG_LEVEL);

#define ZUSER DT_PATH(zephyr_user)

static const struct gpio_dt_spec reset_gpio = GPIO_DT_SPEC_GET(ZUSER, espi_reset_gpios);
static const struct gpio_dt_spec alert_gpio = GPIO_DT_SPEC_GET_OR(ZUSER, espi_alert_gpios, {0});

int espi_phy_reset_set(bool level)
{
	return gpio_pin_set_raw(reset_gpio.port, reset_gpio.pin, level ? 1 : 0);
}

int espi_phy_reset_get(void)
{
	return gpio_pin_get_raw(reset_gpio.port, reset_gpio.pin);
}

int espi_phy_alert_get(void)
{
	if (!alert_gpio.port) {
		return -ENOTSUP;
	}
	return gpio_pin_get_raw(alert_gpio.port, alert_gpio.pin);
}

static int espi_sideband_init(void)
{
	int ret;

	if (!gpio_is_ready_dt(&reset_gpio)) {
		LOG_ERR("ESPI_RESET# GPIO not ready");
		return -ENODEV;
	}

	/* hold the target in reset until the user releases it */
	ret = gpio_pin_configure(reset_gpio.port, reset_gpio.pin, GPIO_OUTPUT_LOW);
	if (ret) {
		return ret;
	}

	if (alert_gpio.port) {
		ret = gpio_pin_configure(alert_gpio.port, alert_gpio.pin,
					 GPIO_INPUT | GPIO_PULL_UP);
	}

	return ret;
}

SYS_INIT(espi_sideband_init, APPLICATION, ESPI_INIT_PRIO_PHY);
