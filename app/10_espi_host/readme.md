# 10_espi_host

## Overview
An **eSPI Host (controller) emulator** that turns `mec172xmodular_assy6930` into an eSPI tester.
Every eSPI transaction is driven from the shell (`espi ...`), so you can test an eSPI **target** (DUT)
one packet at a time and see the raw bytes, the response code, the payload and the 16-bit status.

Reference: [MicrochipTech/zephyr `samples/boards/mchp_mec5/espi_host_emu`](https://github.com/MicrochipTech/zephyr/tree/devel_mec5_all/samples/boards/mchp_mec5/espi_host_emu)

- The link is driven by **QMSPI** at register level (default)
- A **GPIO bit-banging** PHY can be chosen instead at build time with Kconfig (one PHY per image, no run-time switching)
- **QEMU (`qemu_cortex_m3`)**: a software eSPI target simulator replaces the PHY, so the shell, protocol and transaction layers can be tested locally without hardware
- Supports x1 / x2 / x4 I/O modes, WAIT_STATE polling, and CRC-8 generation and checking
- Covers all four channels: Peripheral, Virtual Wire, OOB and Flash

## Software Architecture
Same layering as `ec_qualcomm`: **interface / driver / service**
```
10_espi_host/
├── interface/                 shared API headers (#include <interface/xxx.h>)
│   ├── espi.h                 eSPI spec constants: opcodes, cycle types, status, config, CRC-8
│   ├── espi_host.h            transport API: struct espi_request + espi_transfer()
│   └── espi_phy.h             PHY API: phy_* primitives, freq, side-band, init priorities
├── driver/                    PHY driver, exactly one is built (Kconfig choice)
│   ├── espi_phy_qmspi.c       QMSPI, FIFO mode, register level
│   ├── espi_phy_gpio.c        GPIO bit-banging
│   └── espi_phy_simulator.c   software eSPI target (QEMU), incl. RESET#/ALERT# + "espi_sim" shell
├── service/espi_host/
│   ├── espi_sideband.c        ESPI_RESET# / ALERT# (not built with the simulator)
│   ├── espi_host.c            espi_transfer(): semaphore, flow control (*_FREE), status / config /
│   │                            I/O mode bookkeeping
│   ├── espi_host_proto.c      protocol (stateless): request -> header/payload/CRC-8, read data extract
│   ├── espi_host_xfer.c       transaction: CS# low -> CMD -> TAR -> poll WAIT(0x0F) -> RSP
│   │                            -> header/payload -> STATUS[2] -> CRC -> CS# high
│   └── espi_host_shell.c      shell: CLI -> struct espi_request, hex dump, response/status decoding
└── src/main.c
```
The transaction layer reads the response one byte at a time. It skips `0x0F` WAIT_STATE bytes, then
works out the payload length from the response byte, the opcode and the header the target returns.

### Initialization (SYS_INIT, APPLICATION level)
| Priority | Function | Layer |
|----------|----------|-------|
| `ESPI_INIT_PRIO_DRIVER` (3) | `espi_phy_qmspi_init` / `espi_phy_gpio_init` / `espi_phy_simulator_init`: devices, CS#, pins, default SCLK | driver |
| `ESPI_INIT_PRIO_PHY` (6) | `espi_sideband_init`: RESET# output low, ALERT# input (hardware PHYs only) | service |
| `ESPI_INIT_PRIO_PROTO` (9) | `espi_host_init`: transport context (x1, flow control on) | service |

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
> `boards/mec172xmodular_assy6930.overlay` (`zephyr,user`, `&spi0`).
>
> TAR relies on pull-ups on IO[3:0] while the lines are tri-stated (the DUT usually provides them).

## How to Build

### Environment Setup
Run from the project root:
```sh
source tools/script/setup.sh
```

### Build (hardware)
```sh
# QMSPI PHY (default)
west build -p -b mec172xmodular_assy6930 app/10_espi_host

# GPIO bit-banging PHY
west build -p -b mec172xmodular_assy6930 app/10_espi_host -- -DCONFIG_ESPI_HOST_PHY_GPIO=y
```

### Build & Run on QEMU (no hardware)
`qemu_cortex_m3` automatically selects the simulator PHY (`driver/espi_phy_simulator.c`), a software eSPI target.

1. Install QEMU (once):
   ```sh
   sudo apt install qemu-system-arm     # Ubuntu / WSL
   qemu-system-arm --version
   ```
2. Build and run (from the project root, after `source tools/script/setup.sh`):
   ```sh
   west build -p -b qemu_cortex_m3 app/10_espi_host -t run
   ```
   Or build first, then run:
   ```sh
   west build -p -b qemu_cortex_m3 app/10_espi_host
   west build -t run
   ```
3. Type `espi ...` commands at the `MCHP:~$` prompt (see [Example](#example-qemu-test-log)).
4. Exit QEMU with `Ctrl+A`, then `X`.

> `west build -p` cleans the whole build directory. To keep a hardware build and a QEMU build side by side,
> use separate directories, e.g. `-d build/espi_qemu` and `-d build/espi_hw`.

Board specific settings live in `boards/<board>.conf`:
- `mec172xmodular_assy6930.conf`: GPIO / PINCTRL / `ESPI=n` / `SPI_ASYNC=n`
- `qemu_cortex_m3.conf`: simulator PHY, logs printed immediately on the UART (in order with shell output)

Kconfig options (`prj.conf` or `-DCONFIG_...`):

| Option | Default | Description |
|--------|---------|-------------|
| `CONFIG_ESPI_HOST_PHY_QMSPI` | y | driver (choice): QMSPI |
| `CONFIG_ESPI_HOST_PHY_GPIO` | n | driver (choice): GPIO bit-banging |
| `CONFIG_ESPI_HOST_PHY_SIMULATOR` | y on QEMU | driver (choice): software target simulator |
| `CONFIG_ESPI_HOST_SERVICE` | y | service: eSPI host |
| `CONFIG_ESPI_HOST_SHELL` | y | service: `espi` shell commands |
| `CONFIG_ESPI_HOST_LOG_LEVEL` | default | service log level |
| `CONFIG_ESPI_HOST_DEFAULT_FREQ_HZ` | 4000000 | Initial SCLK |
| `CONFIG_ESPI_HOST_MAX_WAIT_STATES` | 64 | WAIT_STATE bytes before timeout |
| `CONFIG_ESPI_HOST_LOCK_TIMEOUT_MS` | 1000 | `espi_transfer()` semaphore wait before `-EAGAIN` |

## Transport API
The application (including the shell) only packs a request and calls **one** function,
`espi_transfer()` (`#include <interface/espi_host.h>`):

```c
uint8_t data[4];
struct espi_request req = {
	.cmd       = ESPI_REQ_IORD_SHORT,   /* what to do        */
	.addr      = 0x80,                  /* port / address    */
	.len       = 1,                     /* data length       */
	.read      = data,                  /* where data goes   */
	.read_size = sizeof(data),
};

int ret = espi_transfer(&req);
if (ret == 0 && req.rsp_code == ESPI_RSP_ACCEPT) {
	/* data[0..req.read_len-1], req.status = 16-bit eSPI status */
}
```

Inside `espi_transfer()` (all under one semaphore):
```
k_sem_take ─> espi_proto_build()   request -> opcode / header / payload / CRC-8
           ─> flow control         *_FREE check, GET_STATUS refresh if needed
           ─> espi_xfer()          CS# low ... CRC ... CS# high (PHY)
           ─> bookkeeping          status, GET/SET_CONFIG cache, I/O mode switch
           ─> espi_proto_extract() payload -> req->read
k_sem_give
```

| Field | Direction | Meaning |
|-------|-----------|---------|
| `cmd` | in | `ESPI_REQ_*` (GET_STATUS, GET/SET_CONFIG, IOWR/IORD/MEMWR32/MEMRD32 short, MEMWR32, MEMRD32, GET_PC/NP, PUT/GET_VWIRE, PUT/GET_OOB, FLASH_READ/WRITE/ERASE, PUT/GET_FLASH_C, GET_FLASH_NP, RAW, INBAND_RESET) |
| `addr` | in | I/O port, memory / flash address, or config offset |
| `len` | in | data length: short width 1/2/4, read length, or `write` length |
| `write` | in | payload to send (`len` bytes, little-endian for values) |
| `read`, `read_size` | in | buffer for returned data (optional) |
| `tag`, `flags` | in | header tag 0..15; `ESPI_REQ_F_NO_CRC` (RAW), `ESPI_REQ_F_NO_FC` (skip flow control) |
| `trace` | in | optional `struct espi_rsp` to capture the raw TX / RX bytes (used by the shell) |
| `rsp_code`, `rsp_mod` | out | response code (`ESPI_RSP_ACCEPT`, `DEFER`, ...) and modifier |
| `status`, `wait_states`, `read_len` | out | 16-bit status, WAIT_STATE count, bytes stored in `read` |

- Return `0` means the transaction completed with a good CRC; check `rsp_code` for ACCEPT / DEFER / errors.
  Negative values: `-EINVAL`, `-EBUSY` (flow control), `-ENOBUFS`, `-EBADMSG` (CRC), `-ENODEV` (no response),
  `-ETIMEDOUT` (WAIT_STATE), `-EPROTO`, `-EAGAIN` (lock timeout), `-EWOULDBLOCK` (called from ISR).
- Thread safe: callable from several threads, not from ISRs. The host context
  (`espi_host_get_info()`, `espi_host_set_io_width()`, `espi_host_set_flow_ctrl()`, `espi_host_reset()`)
  uses the same semaphore.

## Shell Commands
```
espi phy                       show PHY driver, SCLK, I/O width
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

### Example (QEMU test log)
Captured on `qemu_cortex_m3` with the simulator PHY (`espi verbose` on, the default).
`[SIM]` lines are logged by the simulated target.

#### Boot
```
*** Booting Zephyr OS build v3.7.2 ***
[00:00:00.000,000] <inf> espi_sim: PHY simulator: mem @0x10000000 (256 B), flash 1024 B
[00:00:00.000,000] <inf> main: eSPI Host emulator on qemu_cortex_m3/ti_lm3s6965
[00:00:00.000,000] <inf> main: PHY: simulator, ESPI_RESET# held low. Try: espi init / espi status
```

#### Before reset release, then bring-up (reset, read capabilities, enable channels)
```
MCHP:~$ espi phy
phy=simulator freq=4000000 Hz io=x1
MCHP:~$ espi status
TX: 25 fb
RX: ff
NO_RESPONSE (0xFF) - target not present / not out of reset?
MCHP:~$ espi init
[00:00:02.940,000] <inf> espi_sim: [SIM] ESPI_RESET# de-asserted
Device ID     = 0x00000001
General       = 0x0303000f
[00:00:03.000,000] <inf> espi_sim: [SIM] channel PC enabled
CH PC    cfg  = 0x00000017 READY
[00:00:03.000,000] <inf> espi_sim: [SIM] channel VW enabled
CH VW    cfg  = 0x00003f03 READY
[00:00:03.000,000] <inf> espi_sim: [SIM] channel OOB enabled
CH OOB   cfg  = 0x00000013 READY
[00:00:03.000,000] <inf> espi_sim: [SIM] channel FLASH enabled
CH FLASH cfg  = 0x00000023 READY
STATUS 0x034f [ PC_FREE NP_FREE VWIRE_FREE OOB_FREE VWIRE_AVAIL FLASH_C_FREE FLASH_NP_FREE ]
MCHP:~$ espi poll
STATUS 0x034f [ PC_FREE NP_FREE VWIRE_FREE OOB_FREE VWIRE_AVAIL FLASH_C_FREE FLASH_NP_FREE ]
--- GET_VWIRE
TX: 05 1b
RX: 08 00 05 99 0f 03 58
RSP 0x08 ACCEPT wait=0
  VW groups=1
    idx 0x05 data 0x99 (valid 0x9 level 0x9)
STATUS 0x030f [ PC_FREE NP_FREE VWIRE_FREE OOB_FREE FLASH_C_FREE FLASH_NP_FREE ]
```

#### Peripheral channel: POST code, short I/O and memory cycles
```
MCHP:~$ espi pc iowr 0x80 1 0x5a
[00:00:04.310,000] <inf> espi_sim: [SIM] POST code 0x5a
TX: 44 00 80 5a f4
RX: 08 0f 03 9b
RSP 0x08 ACCEPT wait=0
STATUS 0x030f [ PC_FREE NP_FREE VWIRE_FREE OOB_FREE FLASH_C_FREE FLASH_NP_FREE ]
MCHP:~$ espi pc iord 0x80 1
TX: 40 00 80 0f
RX: 08 5a 0f 03 d9
RSP 0x08 ACCEPT wait=0
  DATA: 5a
STATUS 0x030f [ PC_FREE NP_FREE VWIRE_FREE OOB_FREE FLASH_C_FREE FLASH_NP_FREE ]
IO[0x0080] = 0x5a
MCHP:~$ espi pc memrd_s 0x10000004 4
TX: 4b 10 00 00 04 0c
RX: 08 04 05 06 07 0f 03 0b
RSP 0x08 ACCEPT wait=0
  DATA: 04 05 06 07
STATUS 0x030f [ PC_FREE NP_FREE VWIRE_FREE OOB_FREE FLASH_C_FREE FLASH_NP_FREE ]
MEM[0x10000004] = 0x07060504
MCHP:~$ espi pc memwr 0x10000010 0xde 0xad 0xbe 0xef
[00:00:06.490,000] <inf> espi_sim: [SIM] MemWr32 0x10000010 len 4
TX: 00 01 00 04 10 00 00 10 de ad be ef 33
RX: 08 0f 03 9b
RSP 0x08 ACCEPT wait=0
STATUS 0x030f [ PC_FREE NP_FREE VWIRE_FREE OOB_FREE FLASH_C_FREE FLASH_NP_FREE ]
```

#### Non-posted read: DEFER, ALERT#, then GET_PC
```
MCHP:~$ espi pc memrd 0x10000010 4
[00:00:07.210,000] <inf> espi_sim: [SIM] MemRd32 0x10000010 len 4 -> DEFER
TX: 02 00 00 04 10 00 00 10 be
RX: 01 1f 03 f6
RSP 0x01 DEFER wait=0
STATUS 0x031f [ PC_FREE NP_FREE VWIRE_FREE OOB_FREE PC_AVAIL FLASH_C_FREE FLASH_NP_FREE ]
MCHP:~$ espi alert
ALERT# = 0 (asserted)
MCHP:~$ espi pc get
TX: 01 07
RX: 08 0f 00 04 de ad be ef 0f 03 30
RSP 0x08 ACCEPT wait=0
  CMPL_DATA (0x0f) tag=0 len=4
  DATA: de ad be ef
STATUS 0x030f [ PC_FREE NP_FREE VWIRE_FREE OOB_FREE FLASH_C_FREE FLASH_NP_FREE ]
```

#### Virtual wire: OOB_RST_WARN (idx 0x03 b[2]) is answered with OOB_RST_ACK (idx 0x04 b[0])
```
MCHP:~$ espi vw put 0x03 0x44
[00:00:09.230,000] <inf> espi_sim: [SIM] VW idx 0x03 valid 0x4 level 0x4
TX: 04 00 03 44 bc
RX: 08 4f 03 c0
RSP 0x08 ACCEPT wait=0
STATUS 0x034f [ PC_FREE NP_FREE VWIRE_FREE OOB_FREE VWIRE_AVAIL FLASH_C_FREE FLASH_NP_FREE ]
MCHP:~$ espi vw get
TX: 05 1b
RX: 08 00 04 11 0f 03 14
RSP 0x08 ACCEPT wait=0
  VW groups=1
    idx 0x04 data 0x11 (valid 0x1 level 0x1)
STATUS 0x030f [ PC_FREE NP_FREE VWIRE_FREE OOB_FREE FLASH_C_FREE FLASH_NP_FREE ]
```

#### OOB loop-back
```
MCHP:~$ espi oob put 0x20 0x01 0x02 0xaa 0xbb
[00:00:10.650,000] <inf> espi_sim: [SIM] OOB rx 5 bytes (loop-back)
TX: 06 21 00 05 20 01 02 aa bb f7
RX: 08 8f 03 2d
RSP 0x08 ACCEPT wait=0
STATUS 0x038f [ PC_FREE NP_FREE VWIRE_FREE OOB_FREE OOB_AVAIL FLASH_C_FREE FLASH_NP_FREE ]
MCHP:~$ espi oob get
TX: 07 15
RX: 08 21 00 05 20 01 02 aa bb 0f 03 0f
RSP 0x08 ACCEPT wait=0
  OOB_SMBUS (0x21) tag=0 len=5
  DATA: 20 01 02 aa bb
STATUS 0x030f [ PC_FREE NP_FREE VWIRE_FREE OOB_FREE FLASH_C_FREE FLASH_NP_FREE ]
```

#### Flash channel: write / read, completions through GET_FLASH_C
```
MCHP:~$ espi flash wr 0x100 0x11 0x22 0x33
[00:00:12.050,000] <inf> espi_sim: [SIM] flash wr 0x100 len 3
TX: 0a 01 00 03 00 00 01 00 11 22 33 2d
RX: 01 0f 13 d1
RSP 0x01 DEFER wait=0
STATUS 0x130f [ PC_FREE NP_FREE VWIRE_FREE OOB_FREE FLASH_C_FREE FLASH_NP_FREE FLASH_C_AVAIL ]
MCHP:~$ espi flash getc
TX: 0b 31
RX: 08 06 00 00 0f 03 ce
RSP 0x08 ACCEPT wait=0
  CMPL (0x06) tag=0
STATUS 0x030f [ PC_FREE NP_FREE VWIRE_FREE OOB_FREE FLASH_C_FREE FLASH_NP_FREE ]
MCHP:~$ espi flash rd 0x100 4
[00:00:13.430,000] <inf> espi_sim: [SIM] flash rd 0x100 len 4
TX: 0a 00 00 04 00 00 01 00 24
RX: 01 0f 13 d1
RSP 0x01 DEFER wait=0
STATUS 0x130f [ PC_FREE NP_FREE VWIRE_FREE OOB_FREE FLASH_C_FREE FLASH_NP_FREE FLASH_C_AVAIL ]
MCHP:~$ espi flash getc
TX: 0b 31
RX: 08 0f 00 04 11 22 33 ff 0f 03 f0
RSP 0x08 ACCEPT wait=0
  CMPL_DATA (0x0f) tag=0 len=4
  DATA: 11 22 33 ff
STATUS 0x030f [ PC_FREE NP_FREE VWIRE_FREE OOB_FREE FLASH_C_FREE FLASH_NP_FREE ]
```

#### WAIT_STATE polling (simulator inserts 3 x 0x0F before the response)
```
MCHP:~$ espi_sim wait 3
WAIT_STATE bytes per response: 3
MCHP:~$ espi status
TX: 25 fb
RX: 08 0f 03 9b
RSP 0x08 ACCEPT wait=3
STATUS 0x030f [ PC_FREE NP_FREE VWIRE_FREE OOB_FREE FLASH_C_FREE FLASH_NP_FREE ]
MCHP:~$ espi_sim wait 0
WAIT_STATE bytes per response: 0
```

#### Switch the link to quad I/O
```
MCHP:~$ espi init 4
[00:00:16.800,000] <inf> espi_sim: [SIM] ESPI_RESET# asserted
[00:00:16.820,000] <inf> espi_sim: [SIM] ESPI_RESET# de-asserted
Device ID     = 0x00000001
General       = 0x0303000f
[00:00:16.880,000] <inf> espi_sim: [SIM] general cfg 0x0b03000f (x4)
[00:00:16.880,000] <inf> espi_host: I/O mode x1 -> x4
[00:00:16.880,000] <inf> espi_sim: [SIM] channel PC enabled
CH PC    cfg  = 0x00000017 READY
[00:00:16.880,000] <inf> espi_sim: [SIM] channel VW enabled
CH VW    cfg  = 0x00003f03 READY
[00:00:16.880,000] <inf> espi_sim: [SIM] channel OOB enabled
CH OOB   cfg  = 0x00000013 READY
[00:00:16.880,000] <inf> espi_sim: [SIM] channel FLASH enabled
CH FLASH cfg  = 0x00000023 READY
STATUS 0x034f [ PC_FREE NP_FREE VWIRE_FREE OOB_FREE VWIRE_AVAIL FLASH_C_FREE FLASH_NP_FREE ]
MCHP:~$ espi phy
phy=simulator freq=4000000 Hz io=x4
```
A DEFER response (for example a non-posted read the target cannot answer at once) means the completion
arrives later. Wait for ALERT# (`espi alert`), then run `espi poll` or the matching `get` command.

## QEMU Simulator
`driver/espi_phy_simulator.c` implements the PHY interface with a software model of an eSPI **target**:

| Item | Behavior |
|------|----------|
| ESPI_RESET# | Target is silent (0xFF) while held low; low also resets the target |
| Config registers | 0x04 / 0x08 / 0x10 / 0x20 / 0x30 / 0x40; READY follows ENABLE; new I/O mode applies after SET_CONFIGURATION |
| I/O mode | If the host uses a different width from the target's, there is no response (0xFF) |
| CRC | Command CRC is always checked and logged; FATAL_ERROR when general cfg b[31] (CRC check enable) is set |
| Length / opcode | Wrong length: FATAL_ERROR; unknown opcode: no response |
| Peripheral | I/O ports 0x00-0xFF (0x80 = POST code), 256 B of memory at `0x10000000`; short cycles are ACCEPTed, `pc memrd` is DEFERred and returned by `pc get` |
| Virtual wire | Host wires are logged. OOB_RST_WARN / HOST_RST_WARN / SUS_WARN# get their matching ACK. TARGET_BOOT_LOAD_DONE is sent when the VW channel is enabled |
| OOB | Loop-back: a PUT_OOB packet comes back through GET_OOB |
| Flash | 1 KB RAM-backed; rd / wr / er are DEFERred and completed through `flash getc` |
| ALERT# | Asserted while any *_AVAIL bit is set |
| Channel disabled / nothing to get | NON_FATAL_ERROR |

Target-side stimulus (`espi_sim` shell):
```
espi_sim dump                                   simulated target state
espi_sim wait [n]                               n WAIT_STATE bytes before each response
espi_sim vw <idx> <data>                        queue target->host VW
espi_sim oob <bytes...>                         queue target->host OOB packet
espi_sim flashreq <rd|er> <addr> <len> [tag]    queue target flash request (MAF)
```

Not supported by the simulator:

| Command | Simulator behavior |
|---------|--------------------|
| `espi pc getnp` | No target-initiated non-posted requests are modelled: always NON_FATAL_ERROR |
| `espi pc memrd` > 256 B, MemRd64 | NON_FATAL_ERROR |
| `espi freq` | Value is stored only; no timing effect |
| `espi_sim flashreq wr` | Only `rd` / `er` target requests can be injected |
