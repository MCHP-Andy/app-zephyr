/*
 * eSPI Host emulator - physical layer abstraction
 *
 * Only four atomic link operations are exported to the upper layers:
 *   phy_cs_set()            drive CS# (physical level)
 *   phy_tx()                clock out bytes on 1/2/4 I/O lines
 *   phy_rx()                clock in bytes (lines released to Hi-Z / input)
 *   phy_tar_turnaround()    2 TAR clocks, host releases the I/O lines
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef APP_ESPI_PHY_H_
#define APP_ESPI_PHY_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum espi_phy_type {
	ESPI_PHY_QMSPI = 0,
	ESPI_PHY_GPIO,
	ESPI_PHY_COUNT,
};

/* Backend operations (one instance per hardware implementation) */
struct espi_phy_ops {
	const char *name;
	int (*init)(uint32_t freq_hz);   /* claim pins, configure controller */
	int (*set_freq)(uint32_t freq_hz);
	uint32_t (*get_freq)(void);
	void (*cs_set)(bool level);
	int (*tx)(const uint8_t *buf, size_t len, uint8_t io_width);
	int (*rx)(uint8_t *buf, size_t len, uint8_t io_width);
	int (*tar)(uint8_t io_width);
};

#ifdef CONFIG_APP_ESPI_PHY_QMSPI
extern const struct espi_phy_ops espi_phy_qmspi_ops;
#endif
#ifdef CONFIG_APP_ESPI_PHY_GPIO
extern const struct espi_phy_ops espi_phy_gpio_ops;
#endif

/* ---- Link primitives (dispatch to the selected backend) ----------------- */
void phy_cs_set(bool level);
int phy_tx(const uint8_t *buf, size_t len, uint8_t io_width);
int phy_rx(uint8_t *buf, size_t len, uint8_t io_width);
int phy_tar_turnaround(uint8_t io_width);

/* ---- Management --------------------------------------------------------- */
int espi_phy_init(void);
int espi_phy_select(enum espi_phy_type type);
enum espi_phy_type espi_phy_current(void);
const char *espi_phy_name(enum espi_phy_type type);
int espi_phy_set_freq(uint32_t freq_hz);
uint32_t espi_phy_get_freq(void);

/* Side-band signals (common to all backends) */
int espi_phy_reset_set(bool level);  /* ESPI_RESET# physical level */
int espi_phy_reset_get(void);
int espi_phy_alert_get(void);        /* ALERT# physical level, -ENOTSUP if absent */

#endif /* APP_ESPI_PHY_H_ */
