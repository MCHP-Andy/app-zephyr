target_sources(app PRIVATE espi_phy.c)
target_sources(app PRIVATE espi_host_xfer.c)
target_sources(app PRIVATE espi_host_proto.c)
target_sources_ifdef(CONFIG_ESPI_HOST_SHELL app PRIVATE espi_host_shell.c)
