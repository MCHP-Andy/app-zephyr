/*
 * eSPI Host emulator - transaction state machine
 *
 * One call = one complete eSPI transaction:
 *   CS# low -> command phase -> TAR -> poll WAIT_STATE (0x0F) ->
 *   response byte -> [header / payload] -> status[2] -> CRC -> CS# high
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef APP_ESPI_HOST_XFER_H_
#define APP_ESPI_HOST_XFER_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define ESPI_CMD_MAX_LEN 80u

struct espi_rsp {
	/* command as sent on the wire (including CRC) */
	uint8_t tx[ESPI_CMD_MAX_LEN];
	size_t tx_len;

	/* response phase as received (response byte .. CRC), wait states stripped */
	uint8_t buf[CONFIG_ESPI_HOST_RSP_BUF_SIZE];
	size_t len;

	uint8_t code;        /* full response byte */
	uint16_t wait_states;
	size_t data_ofs;     /* payload between response byte and status */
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

/*
 * Run one transaction. `cmd` must already contain the trailing CRC.
 *
 * Returns
 *   0          response received, CRC good (check espi_rsp_code())
 *   -EBADMSG   CRC mismatch (rsp filled)
 *   -ENODEV    no response (0xFF)
 *   -ETIMEDOUT too many WAIT_STATE bytes
 *   -EPROTO    unknown response code
 *   -ENOMEM    response does not fit the buffer
 *   other      PHY error
 */
int espi_xfer(const uint8_t *cmd, size_t cmd_len, uint8_t io_width, struct espi_rsp *rsp);

/* Send a command without TAR/response (used for in-band RESET) */
int espi_xfer_no_rsp(const uint8_t *cmd, size_t cmd_len, uint8_t io_width);

#endif /* APP_ESPI_HOST_XFER_H_ */
