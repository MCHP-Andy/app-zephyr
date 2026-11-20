/*
 * eSPI Host emulator (tester) - entry point
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include "espi_host_proto.h"
#include "espi_phy.h"

LOG_MODULE_REGISTER(main, LOG_LEVEL_INF);

int main(void)
{
	int ret;

	LOG_INF("eSPI Host emulator on %s", CONFIG_BOARD_TARGET);

	espi_proto_init();

	ret = espi_phy_init();
	if (ret) {
		LOG_ERR("PHY init failed (%d)", ret);
		return ret;
	}

	LOG_INF("ESPI_RESET# held low. Try: espi init / espi status");

	return 0;
}
