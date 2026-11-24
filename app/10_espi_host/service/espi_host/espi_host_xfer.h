/*
 * eSPI Host emulator - transaction state machine (service internal)
 *
 * One call = one complete eSPI transaction:
 *   CS# low -> command phase -> TAR -> poll WAIT_STATE (0x0F) ->
 *   response byte -> [header / payload] -> status[2] -> CRC -> CS# high
 *
 * Called only by espi_host.c with the transport semaphore held.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef APP_ESPI_HOST_XFER_H_
#define APP_ESPI_HOST_XFER_H_

#include <stddef.h>
#include <stdint.h>

#include <interface/espi_host.h>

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
