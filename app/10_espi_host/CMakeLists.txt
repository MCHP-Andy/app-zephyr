# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.20.0)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(espi_host)

target_sources(app PRIVATE
	src/main.c
	src/espi_host_shell.c
	src/espi_host_proto.c
	src/espi_host_xfer.c
	src/espi_phy.c
)
target_sources_ifdef(CONFIG_APP_ESPI_PHY_QMSPI app PRIVATE src/espi_phy_qmspi.c)
target_sources_ifdef(CONFIG_APP_ESPI_PHY_GPIO  app PRIVATE src/espi_phy_gpio.c)
