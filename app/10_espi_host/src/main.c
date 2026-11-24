/*
 * eSPI Host emulator (tester) - entry point
 *
 * Everything is brought up by SYS_INIT (APPLICATION level):
 *   ESPI_INIT_PRIO_DRIVER  driver/  PHY driver selected by Kconfig (QMSPI or GPIO)
 *   ESPI_INIT_PRIO_PHY     service/ side-band pins (ESPI_RESET#, ALERT#)
 *   ESPI_INIT_PRIO_PROTO   service/ transport context (espi_transfer)
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include <interface/espi_phy.h>

LOG_MODULE_REGISTER(main, LOG_LEVEL_INF);

int main(void)
{
	LOG_INF("eSPI Host emulator on %s", CONFIG_BOARD_TARGET);
	LOG_INF("PHY: %s, ESPI_RESET# held low. Try: espi init / espi status",
		espi_phy_name());

	return 0;
}
