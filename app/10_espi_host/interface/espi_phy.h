/*
 * eSPI Host emulator - physical layer interface
 *
 * Only four atomic link operations are exported to the upper layers:
 *   phy_cs_set()            drive CS# (physical level)
 *   phy_tx()                clock out bytes on 1/2/4 I/O lines
 *   phy_rx()                clock in bytes (lines released to Hi-Z / input)
 *   phy_tar_turnaround()    2 TAR clocks, host releases the I/O lines
 *
 * Backends (driver/) register a struct espi_phy_ops at SYS_INIT time,
 * the PHY manager (service/espi_host) selects one and dispatches to it.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* SYS_INIT (APPLICATION level) ordering */
#define ESPI_INIT_PRIO_DRIVER  3 /* backends probe + register */
#define ESPI_INIT_PRIO_PHY     6 /* PHY manager: side-band pins, default backend */
#define ESPI_INIT_PRIO_PROTO   9 /* protocol context */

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

/**
 * @brief Register a PHY backend.
 *
 * @note Implemented in service (service/espi_host/espi_phy.c), called by
 *       driver (driver/espi_phy_*.c) from SYS_INIT at ESPI_INIT_PRIO_DRIVER.
 *
 * @retval 0 on success, -EINVAL bad type / ops, -EALREADY already registered.
 */
int espi_phy_register(enum espi_phy_type type, const struct espi_phy_ops *ops);

/* ---- Link primitives ----------------------------------------------------
 * @note Implemented in service (service/espi_host/espi_phy.c), dispatch to
 *       the selected driver, called by service (espi_host_xfer.c).
 */

/** @brief Drive CS# to the given physical level. */
void phy_cs_set(bool level);

/** @brief Clock out @p len bytes on @p io_width (1/2/4) lines. */
int phy_tx(const uint8_t *buf, size_t len, uint8_t io_width);

/** @brief Release the lines and clock in @p len bytes. */
int phy_rx(uint8_t *buf, size_t len, uint8_t io_width);

/** @brief Generate the 2-clock turn-around (host releases I/O). */
int phy_tar_turnaround(uint8_t io_width);

/* ---- Management ---------------------------------------------------------
 * @note Implemented in service (service/espi_host/espi_phy.c), called by
 *       service (espi_host_shell.c).
 */

/** @brief Activate a registered backend. -ENOTSUP if not registered. */
int espi_phy_select(enum espi_phy_type type);
enum espi_phy_type espi_phy_current(void);
/** @brief Backend name, "n/a" if not registered. */
const char *espi_phy_name(enum espi_phy_type type);
int espi_phy_set_freq(uint32_t freq_hz);
uint32_t espi_phy_get_freq(void);

/* Side-band signals (common to all backends) */
int espi_phy_reset_set(bool level);  /* ESPI_RESET# physical level */
int espi_phy_reset_get(void);
int espi_phy_alert_get(void);        /* ALERT# physical level, -ENOTSUP if absent */
