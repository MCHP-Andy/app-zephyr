target_sources_ifdef(CONFIG_ESPI_HOST_PHY_QMSPI     app PRIVATE espi_phy_qmspi.c)
target_sources_ifdef(CONFIG_ESPI_HOST_PHY_GPIO      app PRIVATE espi_phy_gpio.c)
target_sources_ifdef(CONFIG_ESPI_HOST_PHY_SIMULATOR app PRIVATE espi_phy_simulator.c)
