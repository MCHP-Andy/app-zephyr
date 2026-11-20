/*
 * eSPI Host emulator - protocol & channel layer
 *
 * Builds standard eSPI command packets (opcode, header, payload, CRC-8),
 * tracks the target's 16-bit status for flow control (PC_FREE, NP_FREE,
 * VWIRE_FREE, OOB_FREE, FLASH_*_FREE) and the negotiated I/O mode.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef APP_ESPI_HOST_PROTO_H_
#define APP_ESPI_HOST_PROTO_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "espi_host_xfer.h"

#define ESPI_MAX_PAYLOAD 64u

struct espi_host_ctx {
	uint8_t io_width;      /* 1, 2, 4 - must match target's general config */
	uint8_t tag;           /* tag used in PC/OOB/flash headers */
	bool flow_ctrl;        /* check *_FREE status bits before PUT_* */
	bool status_valid;
	uint16_t status;       /* last status returned by the target */
	uint32_t cfg_dev_id;
	uint32_t cfg_general;
	uint32_t cfg_ch[4];    /* PC, VW, OOB, Flash */
};

extern struct espi_host_ctx espi_host;

void espi_proto_init(void);

/* Send an arbitrary command (CRC is appended when add_crc is true) */
int espi_cmd_raw(const uint8_t *pkt, size_t len, bool add_crc, struct espi_rsp *rsp);
/* In-band RESET (16 clocks with all I/O high), host falls back to x1 */
int espi_inband_reset(void);

/* Channel independent */
int espi_get_status(struct espi_rsp *rsp);
int espi_get_config(uint16_t ofs, uint32_t *val, struct espi_rsp *rsp);
int espi_set_config(uint16_t ofs, uint32_t val, struct espi_rsp *rsp);

/* Peripheral channel */
int espi_put_iowr_short(uint16_t port, uint8_t n, uint32_t data, struct espi_rsp *rsp);
int espi_put_iord_short(uint16_t port, uint8_t n, struct espi_rsp *rsp);
int espi_put_memwr32_short(uint32_t addr, uint8_t n, uint32_t data, struct espi_rsp *rsp);
int espi_put_memrd32_short(uint32_t addr, uint8_t n, struct espi_rsp *rsp);
int espi_put_memwr32(uint32_t addr, const uint8_t *data, size_t len, struct espi_rsp *rsp);
int espi_put_memrd32(uint32_t addr, size_t len, struct espi_rsp *rsp);
int espi_get_pc(struct espi_rsp *rsp);
int espi_get_np(struct espi_rsp *rsp);
/* Short read data (no appended completion or PC completion appended) */
int espi_rsp_short_data(const struct espi_rsp *rsp, uint8_t n, uint32_t *val);

/* Virtual wire channel: pairs[i][0] = index, pairs[i][1] = data */
int espi_put_vw(const uint8_t (*pairs)[2], size_t n, struct espi_rsp *rsp);
int espi_get_vw(struct espi_rsp *rsp);

/* OOB channel: payload is the tunneled SMBus packet */
int espi_put_oob(const uint8_t *data, size_t len, struct espi_rsp *rsp);
int espi_get_oob(struct espi_rsp *rsp);

/* Flash channel */
int espi_put_flash_np(uint8_t cycle, uint32_t addr, size_t len, const uint8_t *data,
		      struct espi_rsp *rsp);
int espi_put_flash_c(uint8_t tag, const uint8_t *data, size_t len, struct espi_rsp *rsp);
int espi_get_flash_c(struct espi_rsp *rsp);
int espi_get_flash_np(struct espi_rsp *rsp);

const char *espi_rsp_code_str(uint8_t code);

#endif /* APP_ESPI_HOST_PROTO_H_ */
