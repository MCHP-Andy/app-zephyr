/*
 * eSPI Host emulator - transport API
 *
 * The application describes *what* it wants in a struct espi_request and
 * calls espi_transfer(). The service builds the packet (opcode, header,
 * payload, CRC-8), applies flow control, runs the wire transaction, checks
 * the response CRC, extracts the read data and updates the cached status /
 * I/O mode. All of it runs under one semaphore, so espi_transfer() may be
 * called from several threads (not from ISRs).
 *
 *   uint8_t data[4];
 *   struct espi_request req = {
 *           .cmd = ESPI_REQ_IORD_SHORT,
 *           .addr = 0x80,
 *           .len = 1,
 *           .read = data,
 *           .read_size = sizeof(data),
 *   };
 *   int ret = espi_transfer(&req);
 *   if (ret == 0 && req.rsp_code == ESPI_RSP_ACCEPT) { ... data[0] ... }
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/sys/util.h>

#define ESPI_MAX_PAYLOAD 64u  /* max write payload per request */
#define ESPI_CMD_MAX_LEN 80u  /* max command phase on the wire (incl. CRC) */

/* ---- Request ------------------------------------------------------------ */

enum espi_req_cmd {
	/* channel independent */
	ESPI_REQ_GET_STATUS,       /* -                                          */
	ESPI_REQ_GET_CONFIG,       /* addr = offset, read <- 4 bytes LE          */
	ESPI_REQ_SET_CONFIG,       /* addr = offset, write = 4 bytes LE, len = 4 */

	/* peripheral channel */
	ESPI_REQ_IOWR_SHORT,       /* addr = port, write/len = 1|2|4 bytes LE    */
	ESPI_REQ_IORD_SHORT,       /* addr = port, len = 1|2|4, read <- data     */
	ESPI_REQ_MEMWR32_SHORT,    /* addr, write/len = 1|2|4 bytes LE           */
	ESPI_REQ_MEMRD32_SHORT,    /* addr, len = 1|2|4, read <- data            */
	ESPI_REQ_MEMWR32,          /* PUT_PC MemWr32, addr, write/len <= 64      */
	ESPI_REQ_MEMRD32,          /* PUT_NP MemRd32, addr, len (usually DEFER)  */
	ESPI_REQ_GET_PC,           /* read <- packet (header + data)             */
	ESPI_REQ_GET_NP,           /* read <- packet                             */

	/* virtual wire channel */
	ESPI_REQ_PUT_VWIRE,        /* write = idx,data[,idx,data...], len = 2*N  */
	ESPI_REQ_GET_VWIRE,        /* read <- count(0-based), idx,data pairs     */

	/* OOB channel */
	ESPI_REQ_PUT_OOB,          /* write/len = tunneled SMBus packet          */
	ESPI_REQ_GET_OOB,          /* read <- packet (header + data)             */

	/* flash channel */
	ESPI_REQ_FLASH_READ,       /* PUT_FLASH_NP read,  addr, len              */
	ESPI_REQ_FLASH_WRITE,      /* PUT_FLASH_NP write, addr, write/len <= 64  */
	ESPI_REQ_FLASH_ERASE,      /* PUT_FLASH_NP erase, addr, len              */
	ESPI_REQ_PUT_FLASH_C,      /* completion: tag, write/len (0 = no data)   */
	ESPI_REQ_GET_FLASH_C,      /* read <- completion packet                  */
	ESPI_REQ_GET_FLASH_NP,     /* read <- target request packet (MAF)        */

	/* link */
	ESPI_REQ_RAW,              /* write/len = command bytes (CRC appended    */
				   /*   unless ESPI_REQ_F_NO_CRC)                */
	ESPI_REQ_INBAND_RESET,     /* 16 clocks all-ones, host falls back to x1  */

	ESPI_REQ_COUNT,
};

/* request flags */
#define ESPI_REQ_F_NO_CRC  BIT(0)  /* RAW: send write[] as is, no CRC appended */
#define ESPI_REQ_F_NO_FC   BIT(1)  /* skip the *_FREE flow control check       */

struct espi_rsp;

struct espi_request {
	/* ---- in ---- */
	uint8_t cmd;              /* enum espi_req_cmd */
	uint8_t tag;              /* header tag (PC / OOB / flash), 0..15 */
	uint16_t flags;           /* ESPI_REQ_F_* */
	uint32_t addr;            /* port / memory / flash address / config offset */
	size_t len;               /* data length (see enum espi_req_cmd) */
	const uint8_t *write;     /* data to send, `len` bytes (write requests) */
	uint8_t *read;            /* buffer for returned data (optional) */
	size_t read_size;         /* capacity of `read` */
	struct espi_rsp *trace;   /* optional: full TX/RX capture of the transaction */

	/* ---- out ---- */
	size_t read_len;          /* bytes stored in `read` */
	uint8_t rsp_code;         /* response code b[3:0] (ESPI_RSP_*), 0xFF = none */
	uint8_t rsp_mod;          /* response modifier b[7:6] (ESPI_RSP_MOD_*) */
	uint16_t status;          /* 16-bit status returned by the target */
	uint16_t wait_states;     /* WAIT_STATE (0x0F) bytes seen */
};

/**
 * @brief Run one eSPI request (thread safe, blocking, not from ISR).
 *
 * @note Implemented in service (service/espi_host/espi_host.c), called by
 *       app / shell (service/espi_host/espi_host_shell.c).
 *
 * @retval 0          response received, CRC good (check req->rsp_code:
 *                    ACCEPT / DEFER / NON_FATAL_ERROR / FATAL_ERROR)
 * @retval -EINVAL    bad request (cmd, len, missing buffer)
 * @retval -EBUSY     channel not free (flow control)
 * @retval -ENOBUFS   read data larger than read_size (read truncated)
 * @retval -EBADMSG   response CRC mismatch
 * @retval -ENODEV    no response (0xFF)
 * @retval -ETIMEDOUT too many WAIT_STATE bytes
 * @retval -EPROTO    unknown response code
 * @retval -EAGAIN    transport busy, lock timeout
 * @retval -EWOULDBLOCK called from ISR
 */
int espi_transfer(struct espi_request *req);

/* ---- Host context ------------------------------------------------------- */

struct espi_host_info {
	uint8_t io_width;         /* 1, 2, 4 - must match target's general config */
	bool flow_ctrl;           /* check *_FREE status bits before PUT_* */
	bool status_valid;
	uint16_t status;          /* last status returned by the target */
	uint32_t cfg_dev_id;      /* last GET/SET_CONFIGURATION values */
	uint32_t cfg_general;
	uint32_t cfg_ch[4];       /* PC, VW, OOB, Flash */
};

/** @brief Snapshot of the host context. */
void espi_host_get_info(struct espi_host_info *info);

/** @brief Host-side I/O width only (1/2/4); the target is set with SET_CONFIG 0x08. */
int espi_host_set_io_width(uint8_t io_width);

/** @brief Enable / disable the *_FREE flow control check. */
void espi_host_set_flow_ctrl(bool on);

/** @brief Drive ESPI_RESET#; any edge returns the host side to x1 / unknown status. */
int espi_host_reset(bool level);

/** @brief Response code name (ACCEPT, DEFER, ...). */
const char *espi_rsp_code_str(uint8_t code);

/* ---- Transaction trace (optional, for diagnostics) ---------------------- */

struct espi_rsp {
	/* command as sent on the wire (including CRC) */
	uint8_t tx[ESPI_CMD_MAX_LEN];
	size_t tx_len;

	/* response phase as received (response byte .. CRC), wait states stripped */
	uint8_t buf[CONFIG_ESPI_HOST_RSP_BUF_SIZE];
	size_t len;

	uint8_t code;             /* full response byte */
	uint16_t wait_states;
	size_t data_ofs;          /* payload between response byte and status */
	size_t data_len;
	uint16_t status;
	bool has_status;
	uint8_t crc_rx;
	uint8_t crc_calc;
};

static inline uint8_t espi_rsp_code(const struct espi_rsp *r)
{
	return r->code & 0x0fu;
}

static inline uint8_t espi_rsp_mod(const struct espi_rsp *r)
{
	return r->code >> 6;
}

static inline const uint8_t *espi_rsp_data(const struct espi_rsp *r)
{
	return &r->buf[r->data_ofs];
}
