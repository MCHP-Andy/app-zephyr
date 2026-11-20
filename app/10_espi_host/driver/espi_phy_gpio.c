/*
 * eSPI Host emulator - GPIO bit-banging physical layer backend
 *
 * SPI mode 0 (CLK idle low). Host drives data while CLK is low, target
 * samples on the rising edge; target drives on the falling edge and the
 * host samples while CLK is high.
 *
 *   x1 : IO0 = host->target, IO1 = target->host, MSB first
 *   x2 : IO1 = bit (2k+1), IO0 = bit 2k
 *   x4 : IO3..IO0 = nibble, high nibble first
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>

#include <zephyr/devicetree.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include <interface/espi_phy.h>

LOG_MODULE_REGISTER(espi_bb, LOG_LEVEL_INF);

#define ZUSER DT_PATH(zephyr_user)

#define BB_CLK 0
#define BB_IO(n) (1 + (n))
#define BB_NPINS DT_PROP_LEN(ZUSER, espi_bb_gpios)

BUILD_ASSERT(BB_NPINS >= 3, "espi-bb-gpios needs at least CLK, IO0, IO1");

#define BB_SPEC(idx, _) GPIO_DT_SPEC_GET_BY_IDX(ZUSER, espi_bb_gpios, idx)

static const struct gpio_dt_spec bb[] = { LISTIFY(BB_NPINS, BB_SPEC, (,)) };
static const struct gpio_dt_spec cs_gpio = GPIO_DT_SPEC_GET(ZUSER, espi_cs_gpios);

static uint32_t half_period_us;
static uint32_t req_freq;

static inline void pin_set(int idx, int v)
{
	gpio_pin_set_raw(bb[idx].port, bb[idx].pin, v);
}

static inline int pin_get(int idx)
{
	return gpio_pin_get_raw(bb[idx].port, bb[idx].pin);
}

static inline void bb_delay(void)
{
	if (half_period_us) {
		k_busy_wait(half_period_us);
	}
}

/* number of data lines used per clock, -ENOTSUP if not wired */
static int io_count(uint8_t io_width)
{
	int n = (io_width == 4) ? 4 : (io_width == 2) ? 2 : 1;
	int need = (n == 1) ? 2 : n; /* x1 still needs IO0 + IO1 */

	return (BB_IO(need - 1) < (int)BB_NPINS) ? n : -ENOTSUP;
}

/* Host drives the data lines (output) or releases them (input / Hi-Z).
 * In x1 mode only IO0 is ever driven by the host, IO1 is always input.
 */
static int bb_dir(uint8_t io_width, bool output)
{
	int n = io_count(io_width);
	gpio_flags_t f = output ? GPIO_OUTPUT_HIGH : GPIO_INPUT;
	int ret = 0;

	if (n < 0) {
		return n;
	}

	for (int i = 0; i < n; i++) {
		ret |= gpio_pin_configure(bb[BB_IO(i)].port, bb[BB_IO(i)].pin, f);
	}
	if (n == 1) {
		ret |= gpio_pin_configure(bb[BB_IO(1)].port, bb[BB_IO(1)].pin, GPIO_INPUT);
	}

	return ret ? -EIO : 0;
}

static inline void clk_pulse(void)
{
	pin_set(BB_CLK, 1);
	bb_delay();
	pin_set(BB_CLK, 0);
	bb_delay();
}

static int bb_set_freq(uint32_t freq_hz)
{
	req_freq = freq_hz;
	/* 0 or very high -> no delay (GPIO API speed limited) */
	half_period_us = (freq_hz && freq_hz < 500000u) ? (500000u / freq_hz) : 0u;
	return 0;
}

static uint32_t bb_get_freq(void)
{
	return half_period_us ? 500000u / half_period_us : req_freq;
}

/* Called when this backend is selected */
static int bb_init(uint32_t freq_hz)
{
	int ret;

	/* gpio_pin_configure() also switches the pin mux back to GPIO */
	ret = gpio_pin_configure(cs_gpio.port, cs_gpio.pin, GPIO_OUTPUT_HIGH);
	ret |= gpio_pin_configure(bb[BB_CLK].port, bb[BB_CLK].pin, GPIO_OUTPUT_LOW);
	ret |= gpio_pin_configure(bb[BB_IO(0)].port, bb[BB_IO(0)].pin, GPIO_OUTPUT_HIGH);
	for (int i = BB_IO(1); i < (int)BB_NPINS; i++) {
		ret |= gpio_pin_configure(bb[i].port, bb[i].pin, GPIO_INPUT);
	}
	if (ret) {
		return -EIO;
	}

	if (freq_hz > 500000u) {
		LOG_WRN("GPIO bit-bang: %u Hz requested, running as fast as possible", freq_hz);
	}

	return bb_set_freq(freq_hz);
}

static void bb_cs_set(bool level)
{
	if (level) {
		pin_set(BB_CLK, 0);
	}
	gpio_pin_set_raw(cs_gpio.port, cs_gpio.pin, level ? 1 : 0);
	bb_delay();
}

static int bb_tx(const uint8_t *buf, size_t len, uint8_t io_width)
{
	int n = io_count(io_width);
	int ret = bb_dir(io_width, true);

	if (ret) {
		return ret;
	}

	for (size_t i = 0; i < len; i++) {
		uint8_t b = buf[i];

		for (int shift = 8 - n; shift >= 0; shift -= n) {
			uint8_t v = (b >> shift) & ((1u << n) - 1u);

			for (int l = 0; l < n; l++) {
				pin_set(BB_IO(l), (v >> l) & 1u);
			}
			bb_delay();
			clk_pulse();
		}
	}

	return 0;
}

static int bb_rx(uint8_t *buf, size_t len, uint8_t io_width)
{
	int n = io_count(io_width);
	int ret = bb_dir(io_width, false);

	if (ret) {
		return ret;
	}

	for (size_t i = 0; i < len; i++) {
		uint8_t b = 0;

		for (int c = 0; c < 8 / n; c++) {
			uint8_t v = 0;

			pin_set(BB_CLK, 1);
			bb_delay();
			if (n == 1) {
				v = pin_get(BB_IO(1)) & 1;
			} else {
				for (int l = 0; l < n; l++) {
					v |= (pin_get(BB_IO(l)) & 1) << l;
				}
			}
			pin_set(BB_CLK, 0);
			bb_delay();
			b = (uint8_t)((b << n) | v);
		}
		buf[i] = b;
	}

	return 0;
}

static int bb_tar(uint8_t io_width)
{
	/* 1st TAR clock: host drives lines high, 2nd: lines released */
	int ret = bb_dir(io_width, true);

	if (ret) {
		return ret;
	}
	for (int l = 0; l < io_count(io_width); l++) {
		pin_set(BB_IO(l), 1);
	}
	clk_pulse();

	ret = bb_dir(io_width, false);
	if (ret) {
		return ret;
	}
	clk_pulse();

	return 0;
}

static const struct espi_phy_ops bb_ops = {
	.name = "gpio",
	.init = bb_init,
	.set_freq = bb_set_freq,
	.get_freq = bb_get_freq,
	.cs_set = bb_cs_set,
	.tx = bb_tx,
	.rx = bb_rx,
	.tar = bb_tar,
};

/* Probe: all bit-bang GPIO controllers ready */
static int espi_phy_gpio_probe(void)
{
	for (size_t i = 0; i < ARRAY_SIZE(bb); i++) {
		if (!gpio_is_ready_dt(&bb[i])) {
			LOG_ERR("bit-bang GPIO %u not ready", (unsigned int)i);
			return -ENODEV;
		}
	}

	if (!gpio_is_ready_dt(&cs_gpio)) {
		LOG_ERR("CS# GPIO not ready");
		return -ENODEV;
	}

	return espi_phy_register(ESPI_PHY_GPIO, &bb_ops);
}

SYS_INIT(espi_phy_gpio_probe, APPLICATION, ESPI_INIT_PRIO_DRIVER);
