# 10_espi_host

## Overview
An **eSPI Host (controller) emulator** that turns `mec172xmodular_assy6930` into an eSPI tester.
Every eSPI transaction is driven from the shell (`espi ...`), so you can test an eSPI **target** (DUT)
one packet at a time and see the raw bytes, the response code, the payload and the 16-bit status.

Reference: [MicrochipTech/zephyr `samples/boards/mchp_mec5/espi_host_emu`](https://github.com/MicrochipTech/zephyr/tree/devel_mec5_all/samples/boards/mchp_mec5/espi_host_emu)

- The link is driven by **QMSPI** at register level (default)
- A **GPIO bit-banging** backend is also built in and can be selected at run time (`espi phy gpio`)
- Supports x1 / x2 / x4 I/O modes, WAIT_STATE polling, and CRC-8 generation and checking
- Covers all four channels: Peripheral, Virtual Wire, OOB and Flash

## Software Architecture
Same layering as `ec_qualcomm`: **interface / driver / service**
```
10_espi_host/
├── interface/                 shared API headers (#include <interface/xxx.h>)
│   ├── espi.h                 eSPI spec constants: opcodes, cycle types, status, config, CRC-8
│   └── espi_phy.h             PHY API: espi_phy_ops, register, phy_* primitives, init priorities
├── driver/                    hardware backends (struct espi_phy_ops)
│   ├── espi_phy_qmspi.c       QMSPI, FIFO mode, register level
│   └── espi_phy_gpio.c        GPIO bit-banging
├── service/espi_host/
│   ├── espi_phy.c             PHY manager: backend select/dispatch, ESPI_RESET# / ALERT#
│   ├── espi_host_xfer.c       transaction: CS# low -> CMD -> TAR -> poll WAIT(0x0F) -> RSP
│   │                            -> header/payload -> STATUS[2] -> CRC -> CS# high
│   ├── espi_host_proto.c      protocol: packet/header build, CRC-8, flow control (*_FREE), I/O mode
│   └── espi_host_shell.c      shell: CLI parsing, hex dump, response/status decoding
└── src/main.c
```
The transaction layer reads the response one byte at a time. It skips `0x0F` WAIT_STATE bytes, then
works out the payload length from the response byte, the opcode and the header the target returns.

### Initialization (SYS_INIT, APPLICATION level)
| Priority | Function | Layer |
|----------|----------|-------|
| `ESPI_INIT_PRIO_DRIVER` (3) | `espi_phy_qmspi_probe` / `espi_phy_gpio_probe`: check devices, `espi_phy_register()` | driver |
| `ESPI_INIT_PRIO_PHY` (6) | `espi_phy_init`: RESET# low, ALERT# input, select the first registered PHY (QMSPI preferred) | service |
| `ESPI_INIT_PRIO_PROTO` (9) | `espi_proto_init`: protocol context (x1, flow control on) | service |

## Hardware Connection
The default wiring uses the QMSPI **Private SPI** pins (VTR1 = 3.3V). These pins are KSO pins on this board,
so `kbd0` and the board's own eSPI target block (`espi0`, kbc, acpi_ec, emi, p80bd) are disabled in the overlay.

| eSPI signal (DUT) | Tester pin | Function |
|-------------------|------------|----------|
| eSPI_CLK          | GPIO125    | PVT_CLK (QMSPI) |
| eSPI_IO0          | GPIO121    | PVT_IO0 (host -> target in x1) |
| eSPI_IO1          | GPIO122    | PVT_IO1 (target -> host in x1) |
| eSPI_IO2          | GPIO123    | PVT_IO2 |
| eSPI_IO3          | GPIO126    | PVT_IO3 |
| eSPI_CS#          | GPIO124    | GPIO output (software CS) |
| eSPI_RESET#       | GPIO107    | GPIO output (held low after boot) |
| eSPI_ALERT#       | GPIO112    | GPIO input, pull-up (optional) |
| GND               | GND        | |

> **Voltage**: the I/O levels must match the DUT's eSPI rail (often 1.8V). If the DUT runs at 1.8V,
> use a level shifter, or move the link to a 1.8V-capable QMSPI port. To use other pins, edit
> `boards/mec172xmodular_assy6930.overlay` (`zephyr,user`, `&spi0`, `espi_qmspi_pins`).
>
> TAR relies on pull-ups on IO[3:0] while the lines are tri-stated (the DUT usually provides them).

## How to Build

### Environment Setup
Run from the project root:
```sh
source tools/script/setup.sh
```

### Build
```sh
west build -p -b mec172xmodular_assy6930 app/10_espi_host
```

Kconfig options (`prj.conf` or `-DCONFIG_...`):

| Option | Default | Description |
|--------|---------|-------------|
| `CONFIG_ESPI_HOST_PHY_QMSPI` | y | driver: QMSPI backend |
| `CONFIG_ESPI_HOST_PHY_GPIO` | y | driver: GPIO bit-banging backend |
| `CONFIG_ESPI_HOST_SERVICE` | y | service: eSPI host |
| `CONFIG_ESPI_HOST_SHELL` | y | service: `espi` shell commands |
| `CONFIG_ESPI_HOST_LOG_LEVEL` | default | service log level |
| `CONFIG_ESPI_HOST_DEFAULT_FREQ_HZ` | 4000000 | Initial SCLK |
| `CONFIG_ESPI_HOST_MAX_WAIT_STATES` | 64 | WAIT_STATE bytes before timeout |

## Shell Commands
```
espi phy [qmspi|gpio]          show / select PHY backend
espi freq [hz]                 SCLK (QMSPI: 96MHz/N, GPIO: busy-wait delay)
espi io [1|2|4]                host-side I/O width (target is changed with setcfg 0x08)
espi reset [0|1|pulse]         ESPI_RESET#
espi inband_reset              in-band RESET command
espi alert                     read ALERT#
espi verbose [on|off]          TX/RX hex dump
espi fc [on|off]               check *_FREE status before PUT_* (flow control)
espi tag [0-15]                tag used in headers

espi init [1|2|4]              reset pulse, read caps, (switch I/O mode), enable all channels
espi status                    GET_STATUS
espi getcfg <ofs>              GET_CONFIGURATION
espi setcfg <ofs> <val>        SET_CONFIGURATION (0x08 I/O mode is followed automatically)
espi poll                      GET_STATUS, then GET_* for every *_AVAIL bit
espi raw [-n] <b0> [b1 ...]    raw command, CRC appended unless -n

espi pc iowr <port> <1|2|4> <data>      PUT_IOWR_SHORT
espi pc iord <port> <1|2|4>             PUT_IORD_SHORT
espi pc memwr_s <addr> <1|2|4> <data>   PUT_MEMWR32_SHORT
espi pc memrd_s <addr> <1|2|4>          PUT_MEMRD32_SHORT
espi pc memwr <addr> <b0> [b1 ...]      PUT_PC  MemWr32
espi pc memrd <addr> <len>              PUT_NP  MemRd32
espi pc get | getnp                     GET_PC / GET_NP

espi vw put <idx> <data> [...]          PUT_VWIRE (data: b[7:4] valid, b[3:0] level)
espi vw get                             GET_VWIRE

espi oob put <bytes...>                 PUT_OOB (SMBus packet: dst cmd count data...)
espi oob get                            GET_OOB

espi flash rd <addr> <len>              PUT_FLASH_NP read
espi flash wr <addr> <b0> [b1 ...]      PUT_FLASH_NP write
espi flash er <addr> <len>              PUT_FLASH_NP erase
espi flash getc                         GET_FLASH_C
espi flash getnp                        GET_FLASH_NP (MAF: target request)
espi flash putc <tag> [bytes...]        PUT_FLASH_C  (MAF: completion)
```

### Example
```sh
MCHP:~$ espi init
Device ID     = 0x00000001
General       = 0x...
CH PC    cfg  = 0x... READY
...
MCHP:~$ espi status
TX: 25 fb
RX: 08 0f 03 xx
RSP 0x08 ACCEPT wait=0
STATUS 0x030f [ PC_FREE NP_FREE VWIRE_FREE OOB_FREE FLASH_C_FREE FLASH_NP_FREE ]

# Port 80 write, then 8042 status read
MCHP:~$ espi pc iowr 0x80 1 0x5a
MCHP:~$ espi pc iord 0x64 1

# Switch the link to quad
MCHP:~$ espi init 4

# Compare with the GPIO bit-banging PHY (slow)
MCHP:~$ espi phy gpio
MCHP:~$ espi freq 100000
MCHP:~$ espi status
MCHP:~$ espi phy qmspi
```

A DEFER response (for example a non-posted read the target cannot answer at once) means the completion
arrives later. Wait for ALERT# (`espi alert`), then run `espi poll` or `espi pc get`.
