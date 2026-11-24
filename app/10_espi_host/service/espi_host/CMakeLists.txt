# ESPI_RESET# / ALERT# are modelled by the simulator PHY itself
if(NOT CONFIG_ESPI_HOST_PHY_SIMULATOR)
    target_sources(app PRIVATE espi_sideband.c)
endif()
target_sources(app PRIVATE espi_host.c)
target_sources(app PRIVATE espi_host_xfer.c)
target_sources(app PRIVATE espi_host_proto.c)
target_sources_ifdef(CONFIG_ESPI_HOST_SHELL app PRIVATE espi_host_shell.c)
