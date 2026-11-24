/*
 * eSPI Host emulator - physical layer interface
 *
 * Exactly one PHY driver is built, chosen by Kconfig:
 *   CONFIG_ESPI_HOST_PHY_QMSPI      driver/espi_phy_qmspi.c
 *   CONFIG_ESPI_HOST_PHY_GPIO       driver/espi_phy_gpio.c
 *   CONFIG_ESPI_HOST_PHY_SIMULATOR  driver/espi_phy_simulator.c (QEMU)
 *
 * Only four atomic link operations are exported to the upper layers:
 *   phy_cs_set()            drive CS# (physical level)
 *   phy_tx()                clock out bytes on 1/2/4 I/O lines
 *   phy_rx()                clock in bytes (lines released to Hi-Z / input)
 *   phy_tar_turnaround()    2 TAR clocks, host releases the I/O lines
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* SYS_INIT (APPLICATION level) ordering */
#define ESPI_INIT_PRIO_DRIVER  3 /* PHY driver: controller / pins */
#define ESPI_INIT_PRIO_PHY     6 /* side-band pins: ESPI_RESET#, ALERT# */
#define ESPI_INIT_PRIO_PROTO   9 /* transport context (espi_transfer) */

/* ---- Link primitives ----------------------------------------------------
 * @note Implemented in driver (driver/espi_phy_*.c), called by service
 *       (service/espi_host/espi_host_xfer.c).
 * All return -ENODEV if the driver failed to initialize.
 */

/** @brief Drive CS# to the given physical level. */
void phy_cs_set(bool level);

/** @brief Clock out @p len bytes on @p io_width (1/2/4) lines. */
int phy_tx(const uint8_t *buf, size_t len, uint8_t io_width);

/** @brief Release the lines and clock in @p len bytes. */
int phy_rx(uint8_t *buf, size_t len, uint8_t io_width);

/** @brief Generate the 2-clock turn-around (host releases I/O). */
int phy_tar_turnaround(uint8_t io_width);

/* ---- PHY management -----------------------------------------------------
 * @note Implemented in driver (driver/espi_phy_*.c), called by service
 *       (service/espi_host/espi_host_shell.c).
 */

/** @brief Name of the PHY driver built in ("qmspi" / "gpio"). */
const char *espi_phy_name(void);

/** @brief Set SCLK. -EINVAL if not achievable. */
int espi_phy_set_freq(uint32_t freq_hz);

/** @brief Effective SCLK in Hz. */
uint32_t espi_phy_get_freq(void);

/* ---- Side-band signals --------------------------------------------------
 * @note Implemented in service (service/espi_host/espi_sideband.c), or by
 *       driver (driver/espi_phy_simulator.c) for the simulator; called by
 *       service (service/espi_host/espi_host_shell.c).
 */

/** @brief Drive ESPI_RESET# to the given physical level. */
int espi_phy_reset_set(bool level);

/** @brief Read back ESPI_RESET# level. */
int espi_phy_reset_get(void);

/** @brief Read ALERT# level, -ENOTSUP if the pin is not configured. */
int espi_phy_alert_get(void);
