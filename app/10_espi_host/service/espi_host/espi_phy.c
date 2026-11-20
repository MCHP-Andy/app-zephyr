/*
 * eSPI Host emulator - PHY manager
 *
 * Holds the registered backends (driver/), dispatches the link
 * primitives to the selected one and owns the side-band pins
 * (ESPI_RESET#, ALERT#).
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>

#include <zephyr/devicetree.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/init.h>
#include <zephyr/logging/log.h>

#include <interface/espi_phy.h>

LOG_MODULE_REGISTER(espi_phy, CONFIG_ESPI_HOST_LOG_LEVEL);

#define ZUSER DT_PATH(zephyr_user)

static const struct gpio_dt_spec reset_gpio = GPIO_DT_SPEC_GET(ZUSER, espi_reset_gpios);
static const struct gpio_dt_spec alert_gpio = GPIO_DT_SPEC_GET_OR(ZUSER, espi_alert_gpios, {0});

static const struct espi_phy_ops *phy_table[ESPI_PHY_COUNT];
static const struct espi_phy_ops *phy;
static enum espi_phy_type phy_type;
static uint32_t phy_freq = CONFIG_ESPI_HOST_DEFAULT_FREQ_HZ;

int espi_phy_register(enum espi_phy_type type, const struct espi_phy_ops *ops)
{
	if (type >= ESPI_PHY_COUNT || !ops) {
		return -EINVAL;
	}
	if (phy_table[type]) {
		return -EALREADY;
	}
	phy_table[type] = ops;
	LOG_DBG("registered %s", ops->name);
	return 0;
}

/* ---- Link primitives ---------------------------------------------------- */

void phy_cs_set(bool level)
{
	if (phy) {
		phy->cs_set(level);
	}
}

int phy_tx(const uint8_t *buf, size_t len, uint8_t io_width)
{
	if (!phy) {
		return -ENODEV;
	}
	if (!len) {
		return 0;
	}
	return phy->tx(buf, len, io_width);
}

int phy_rx(uint8_t *buf, size_t len, uint8_t io_width)
{
	if (!phy) {
		return -ENODEV;
	}
	if (!len) {
		return 0;
	}
	return phy->rx(buf, len, io_width);
}

int phy_tar_turnaround(uint8_t io_width)
{
	return phy ? phy->tar(io_width) : -ENODEV;
}

/* ---- Management --------------------------------------------------------- */

const char *espi_phy_name(enum espi_phy_type type)
{
	if (type >= ESPI_PHY_COUNT || !phy_table[type]) {
		return "n/a";
	}
	return phy_table[type]->name;
}

enum espi_phy_type espi_phy_current(void)
{
	return phy_type;
}

int espi_phy_select(enum espi_phy_type type)
{
	int ret;

	if (type >= ESPI_PHY_COUNT || !phy_table[type]) {
		return -ENOTSUP;
	}

	ret = phy_table[type]->init(phy_freq);
	if (ret) {
		LOG_ERR("PHY %s init failed (%d)", phy_table[type]->name, ret);
		return ret;
	}

	phy = phy_table[type];
	phy_type = type;
	LOG_INF("PHY: %s @ %u Hz", phy->name, phy->get_freq());

	return 0;
}

int espi_phy_set_freq(uint32_t freq_hz)
{
	int ret = phy ? phy->set_freq(freq_hz) : -ENODEV;

	if (!ret) {
		phy_freq = freq_hz;
	}
	return ret;
}

uint32_t espi_phy_get_freq(void)
{
	return phy ? phy->get_freq() : 0;
}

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

static int espi_phy_init(void)
{
	int ret;

	if (!gpio_is_ready_dt(&reset_gpio)) {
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
		if (ret) {
			return ret;
		}
	}

	/* first registered backend in enum order (QMSPI preferred) */
	for (int t = 0; t < ESPI_PHY_COUNT; t++) {
		if (phy_table[t]) {
			return espi_phy_select((enum espi_phy_type)t);
		}
	}

	LOG_ERR("no PHY backend registered");
	return -ENOTSUP;
}

SYS_INIT(espi_phy_init, APPLICATION, ESPI_INIT_PRIO_PHY);
