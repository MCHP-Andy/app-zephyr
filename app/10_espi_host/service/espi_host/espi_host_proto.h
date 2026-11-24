/*
 * eSPI Host emulator - protocol layer (service internal, stateless)
 *
 * Translates a struct espi_request into the eSPI command phase
 * (opcode, header, payload, CRC-8) and extracts the read data from the
 * response. No locking, no state: called by espi_host.c.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef APP_ESPI_HOST_PROTO_H_
#define APP_ESPI_HOST_PROTO_H_

#include <stddef.h>
#include <stdint.h>

#include <interface/espi_host.h>

/*
 * Build the command phase for `req` into `pkt` (CRC included).
 *
 * @param need_free  out: status *_FREE bit(s) the target must report
 *                   before this command may be sent (0 = none)
 * @return command length (> 0), or -EINVAL for a malformed request
 */
int espi_proto_build(const struct espi_request *req, uint8_t *pkt, size_t size,
		     uint16_t *need_free);

/*
 * Copy the data returned by the target into req->read.
 * Short reads return the data only (appended completion header stripped),
 * every other request returns the payload as received.
 *
 * @return 0, -ENOBUFS if req->read_size was too small (data truncated)
 */
int espi_proto_extract(struct espi_request *req, const struct espi_rsp *rsp);

#endif /* APP_ESPI_HOST_PROTO_H_ */
