/*
 * eSPI Host emulator - MEC172x QMSPI physical layer backend
 *
 * QMSPI is programmed at register level in FIFO (non-descriptor) mode,
 * one "chunk" per call, without CLOSE so the controller stays active
 * between chunks. CS# is a plain GPIO controlled by phy_cs_set(), which
 * lets the upper layer poll WAIT_STATE bytes one by one.
 *
 *   x1 : QMSPI full-duplex  IO0 = host->target, IO1 = target->host
 *   x2 : QMSPI dual         IO[1:0]
 *   x4 : QMSPI quad         IO[3:0]
 *
 * TAR: 2 clocks with TX disabled (I/O lines tri-stated, rely on pull-ups).
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>

#include <soc.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/sys_io.h>

#include <interface/espi_phy.h>

LOG_MODULE_REGISTER(espi_qmspi, LOG_LEVEL_INF);

#define QMSPI_NODE   DT_NODELABEL(spi0)
#define PINS_NODE    DT_NODELABEL(espi_qmspi_pins)
#define ZUSER        DT_PATH(zephyr_user)

#define QMSPI_BASE_CLK_HZ  MCHP_QMSPI_INPUT_CLOCK_FREQ_HZ
#define QMSPI_TIMEOUT_LOOPS 1000000u

static struct qmspi_regs *const qr = (struct qmspi_regs *)DT_REG_ADDR(QMSPI_NODE);
static const struct device *const qmspi_dev = DEVICE_DT_GET(QMSPI_NODE);
static const struct gpio_dt_spec cs_gpio = GPIO_DT_SPEC_GET(ZUSER, espi_cs_gpios);

PINCTRL_DT_DEFINE(PINS_NODE);

static uint32_t cur_freq;

static uint32_t ifm_of(uint8_t io_width)
{
	switch (io_width) {
	case 4:
		return MCHP_QMSPI_C_IFM_4X;
	case 2:
		return MCHP_QMSPI_C_IFM_2X;
	default:
		return MCHP_QMSPI_C_IFM_1X;
	}
}

static int qmspi_wait(uint32_t mask)
{
	uint32_t n = QMSPI_TIMEOUT_LOOPS;
	uint32_t sts;

	do {
		sts = qr->STS;
		if (sts & (MCHP_QMSPI_STS_TXB_ERR | MCHP_QMSPI_STS_RXB_ERR |
			   MCHP_QMSPI_STS_PROG_ERR)) {
			LOG_ERR("QMSPI error STS=0x%08x", sts);
			return -EIO;
		}
		if (sts & mask) {
			return 0;
		}
	} while (--n);

	LOG_ERR("QMSPI timeout STS=0x%08x", sts);
	return -ETIMEDOUT;
}

/* Program CTRL (FIFO mode, no descriptors, no CLOSE) */
static void qmspi_setup(uint32_t ctrl)
{
	qr->EXE = MCHP_QMSPI_EXE_CLR_FIFOS;
	qr->STS = UINT32_MAX;          /* clear RW1C status */
	qr->CTRL = ctrl;
}

static void qmspi_start(uint32_t ctrl)
{
	qmspi_setup(ctrl);
	qr->EXE = MCHP_QMSPI_EXE_START;
}

static void qmspi_hw_reset(void)
{
	qr->EXE = MCHP_QMSPI_EXE_STOP;
	qr->IEN = 0;
	qr->MODE &= ~(MCHP_QMSPI_M_LDMA_RX_EN | MCHP_QMSPI_M_LDMA_TX_EN);
	qr->LDMA_RX_DESCR_BM = 0;
	qr->LDMA_TX_DESCR_BM = 0;
	qr->EXE = MCHP_QMSPI_EXE_CLR_FIFOS;
	qr->STS = UINT32_MAX;
}

static int qmspi_set_freq(uint32_t freq_hz)
{
	uint32_t fdiv;
	uint32_t mode;

	if (freq_hz == 0u || freq_hz > QMSPI_BASE_CLK_HZ / 2u) {
		return -EINVAL;
	}

	fdiv = QMSPI_BASE_CLK_HZ / freq_hz;
	if (fdiv > 0xffffu) {
		fdiv = 0; /* 0 = divide by 65536 */
	}

	mode = qr->MODE;
	mode &= ~(MCHP_QMSPI_M_FDIV_MASK | MCHP_QMSPI_M_SIG_MASK | MCHP_QMSPI_M_CS_MASK);
	mode |= (fdiv << MCHP_QMSPI_M_FDIV_POS) | MCHP_QMSPI_M_SIG_MODE0 | MCHP_QMSPI_M_CS0 |
		MCHP_QMSPI_M_ACTIVATE;
	qr->MODE = mode;

	cur_freq = QMSPI_BASE_CLK_HZ / (fdiv ? fdiv : 0x10000u);
	return 0;
}

static uint32_t qmspi_get_freq(void)
{
	return cur_freq;
}

/* Called when this backend is selected */
static int qmspi_init(uint32_t freq_hz)
{
	int ret;

	/* CS# idle high as plain GPIO */
	ret = gpio_pin_configure(cs_gpio.port, cs_gpio.pin, GPIO_OUTPUT_HIGH);
	if (ret) {
		return ret;
	}

	/* (re)claim CLK/IO pins for QMSPI, e.g. after GPIO bit-banging */
	ret = pinctrl_apply_state(PINCTRL_DT_DEV_CONFIG_GET(PINS_NODE), PINCTRL_STATE_DEFAULT);
	if (ret) {
		LOG_ERR("pinctrl apply failed (%d)", ret);
		return ret;
	}

	qmspi_hw_reset();

	return qmspi_set_freq(freq_hz);
}

static void qmspi_cs_set(bool level)
{
	if (level && (qr->STS & MCHP_QMSPI_STS_ACTIVE_RO)) {
		/* end of transaction: return the controller to idle */
		qr->EXE = MCHP_QMSPI_EXE_STOP;
		for (uint32_t n = QMSPI_TIMEOUT_LOOPS; n && (qr->STS & MCHP_QMSPI_STS_ACTIVE_RO);
		     n--) {
		}
	}
	gpio_pin_set_raw(cs_gpio.port, cs_gpio.pin, level ? 1 : 0);
}

static int qmspi_tx(const uint8_t *buf, size_t len, uint8_t io_width)
{
	size_t n = 0;
	uint32_t loops = QMSPI_TIMEOUT_LOOPS;

	if (len > MCHP_QMSPI_C_MAX_UNITS) {
		return -EINVAL;
	}

	qmspi_setup(ifm_of(io_width) | MCHP_QMSPI_C_TX_DATA | MCHP_QMSPI_C_XFR_UNITS_1 |
		    MCHP_QMSPI_C_XFR_NUNITS(len));

	/* preload TX FIFO, then start */
	while (n < len && !(qr->STS & MCHP_QMSPI_STS_TXBF_RO)) {
		sys_write8(buf[n++], (mem_addr_t)&qr->TX_FIFO);
	}
	qr->EXE = MCHP_QMSPI_EXE_START;

	while (n < len) {
		if (!(qr->STS & MCHP_QMSPI_STS_TXBF_RO)) {
			sys_write8(buf[n++], (mem_addr_t)&qr->TX_FIFO);
			loops = QMSPI_TIMEOUT_LOOPS;
		} else if (--loops == 0) {
			return -ETIMEDOUT;
		}
	}

	return qmspi_wait(MCHP_QMSPI_STS_DONE);
}

static int qmspi_rx(uint8_t *buf, size_t len, uint8_t io_width)
{
	size_t n = 0;
	uint32_t loops = QMSPI_TIMEOUT_LOOPS;

	if (len > MCHP_QMSPI_C_MAX_UNITS) {
		return -EINVAL;
	}

	/* TX disabled -> host output drivers off (Hi-Z), RX enabled */
	qmspi_start(ifm_of(io_width) | MCHP_QMSPI_C_TX_DIS | MCHP_QMSPI_C_RX_EN |
		    MCHP_QMSPI_C_XFR_UNITS_1 | MCHP_QMSPI_C_XFR_NUNITS(len));

	while (n < len) {
		if (!(qr->STS & MCHP_QMSPI_STS_RXBE_RO)) {
			buf[n++] = sys_read8((mem_addr_t)&qr->RX_FIFO);
			loops = QMSPI_TIMEOUT_LOOPS;
		} else if (--loops == 0) {
			return -ETIMEDOUT;
		}
	}

	return qmspi_wait(MCHP_QMSPI_STS_DONE);
}

static int qmspi_tar(uint8_t io_width)
{
	/* unit = bits; in dual/quad mode each clock carries 2/4 bits */
	uint32_t nbits = 2u * (io_width ? io_width : 1u);

	qmspi_start(ifm_of(io_width) | MCHP_QMSPI_C_TX_DIS | MCHP_QMSPI_C_XFR_UNITS_BITS |
		    MCHP_QMSPI_C_XFR_NUNITS(nbits));

	return qmspi_wait(MCHP_QMSPI_STS_DONE);
}

static const struct espi_phy_ops qmspi_ops = {
	.name = "qmspi",
	.init = qmspi_init,
	.set_freq = qmspi_set_freq,
	.get_freq = qmspi_get_freq,
	.cs_set = qmspi_cs_set,
	.tx = qmspi_tx,
	.rx = qmspi_rx,
	.tar = qmspi_tar,
};

/* Probe: QMSPI block powered / pins muxed by the Zephyr SPI driver */
static int espi_phy_qmspi_probe(void)
{
	if (!device_is_ready(qmspi_dev)) {
		LOG_ERR("QMSPI driver not ready");
		return -ENODEV;
	}

	if (!gpio_is_ready_dt(&cs_gpio)) {
		LOG_ERR("CS# GPIO not ready");
		return -ENODEV;
	}

	return espi_phy_register(ESPI_PHY_QMSPI, &qmspi_ops);
}

SYS_INIT(espi_phy_qmspi_probe, APPLICATION, ESPI_INIT_PRIO_DRIVER);
