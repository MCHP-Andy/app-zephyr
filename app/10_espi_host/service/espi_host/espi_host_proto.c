/*
 * eSPI Host emulator - protocol layer (stateless packet builder / parser)
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <string.h>

#include <interface/espi.h>
#include <interface/espi_host.h>

#include "espi_host_proto.h"

static bool short_len_ok(size_t n)
{
	return n == 1 || n == 2 || n == 4;
}

static bool has_write(const struct espi_request *req, size_t min, size_t max)
{
	return req->write && req->len >= min && req->len <= max;
}

int espi_proto_build(const struct espi_request *req, uint8_t *pkt, size_t size,
		     uint16_t *need_free)
{
	size_t n;
	uint16_t free = 0;

	if (size < ESPI_CMD_MAX_LEN || req->tag > 0x0f) {
		return -EINVAL;
	}

	switch (req->cmd) {
	/* ---- channel independent ---- */
	case ESPI_REQ_GET_STATUS:
		pkt[0] = ESPI_OP_GET_STATUS;
		n = 1;
		break;

	case ESPI_REQ_GET_CONFIG:
		if (req->addr > 0xffffu) {
			return -EINVAL;
		}
		pkt[0] = ESPI_OP_GET_CONFIGURATION;
		pkt[1] = (uint8_t)(req->addr >> 8);
		pkt[2] = (uint8_t)req->addr;
		n = 3;
		break;

	case ESPI_REQ_SET_CONFIG:
		if (req->addr > 0xffffu || !has_write(req, 4, 4)) {
			return -EINVAL;
		}
		pkt[0] = ESPI_OP_SET_CONFIGURATION;
		pkt[1] = (uint8_t)(req->addr >> 8);
		pkt[2] = (uint8_t)req->addr;
		memcpy(&pkt[3], req->write, 4);
		n = 7;
		break;

	/* ---- peripheral channel ---- */
	case ESPI_REQ_IOWR_SHORT:
		if (req->addr > 0xffffu || !short_len_ok(req->len) || !req->write) {
			return -EINVAL;
		}
		pkt[0] = ESPI_OP_PUT_IOWR_SHORT(req->len);
		pkt[1] = (uint8_t)(req->addr >> 8);
		pkt[2] = (uint8_t)req->addr;
		memcpy(&pkt[3], req->write, req->len);
		n = 3 + req->len;
		free = ESPI_STS_NP_FREE;
		break;

	case ESPI_REQ_IORD_SHORT:
		if (req->addr > 0xffffu || !short_len_ok(req->len)) {
			return -EINVAL;
		}
		pkt[0] = ESPI_OP_PUT_IORD_SHORT(req->len);
		pkt[1] = (uint8_t)(req->addr >> 8);
		pkt[2] = (uint8_t)req->addr;
		n = 3;
		free = ESPI_STS_NP_FREE;
		break;

	case ESPI_REQ_MEMWR32_SHORT:
		if (!short_len_ok(req->len) || !req->write) {
			return -EINVAL;
		}
		pkt[0] = ESPI_OP_PUT_MEMWR32_SHORT(req->len);
		espi_put_be32(&pkt[1], req->addr);
		memcpy(&pkt[5], req->write, req->len);
		n = 5 + req->len;
		free = ESPI_STS_PC_FREE;
		break;

	case ESPI_REQ_MEMRD32_SHORT:
		if (!short_len_ok(req->len)) {
			return -EINVAL;
		}
		pkt[0] = ESPI_OP_PUT_MEMRD32_SHORT(req->len);
		espi_put_be32(&pkt[1], req->addr);
		n = 5;
		free = ESPI_STS_NP_FREE;
		break;

	case ESPI_REQ_MEMWR32:
		if (!has_write(req, 1, ESPI_MAX_PAYLOAD)) {
			return -EINVAL;
		}
		pkt[0] = ESPI_OP_PUT_PC;
		espi_hdr_set(&pkt[1], ESPI_CT_MEM_WR32, req->tag, req->len);
		espi_put_be32(&pkt[4], req->addr);
		memcpy(&pkt[8], req->write, req->len);
		n = 8 + req->len;
		free = ESPI_STS_PC_FREE;
		break;

	case ESPI_REQ_MEMRD32:
		if (req->len < 1 || req->len > 4096u) {
			return -EINVAL;
		}
		pkt[0] = ESPI_OP_PUT_NP;
		espi_hdr_set(&pkt[1], ESPI_CT_MEM_RD32, req->tag, req->len);
		espi_put_be32(&pkt[4], req->addr);
		n = 8;
		free = ESPI_STS_NP_FREE;
		break;

	case ESPI_REQ_GET_PC:
		pkt[0] = ESPI_OP_GET_PC;
		n = 1;
		break;

	case ESPI_REQ_GET_NP:
		pkt[0] = ESPI_OP_GET_NP;
		n = 1;
		break;

	/* ---- virtual wire channel ---- */
	case ESPI_REQ_PUT_VWIRE:
		if (!has_write(req, 2, ESPI_MAX_PAYLOAD) || (req->len & 1u)) {
			return -EINVAL;
		}
		pkt[0] = ESPI_OP_PUT_VWIRE;
		pkt[1] = (uint8_t)(req->len / 2u - 1u); /* 0-based group count */
		memcpy(&pkt[2], req->write, req->len);
		n = 2 + req->len;
		free = ESPI_STS_VWIRE_FREE;
		break;

	case ESPI_REQ_GET_VWIRE:
		pkt[0] = ESPI_OP_GET_VWIRE;
		n = 1;
		break;

	/* ---- OOB channel ---- */
	case ESPI_REQ_PUT_OOB:
		if (!has_write(req, 1, ESPI_MAX_PAYLOAD)) {
			return -EINVAL;
		}
		pkt[0] = ESPI_OP_PUT_OOB;
		espi_hdr_set(&pkt[1], ESPI_CT_OOB_SMBUS, req->tag, req->len);
		memcpy(&pkt[4], req->write, req->len);
		n = 4 + req->len;
		free = ESPI_STS_OOB_FREE;
		break;

	case ESPI_REQ_GET_OOB:
		pkt[0] = ESPI_OP_GET_OOB;
		n = 1;
		break;

	/* ---- flash channel ---- */
	case ESPI_REQ_FLASH_READ:
	case ESPI_REQ_FLASH_ERASE:
		if (req->len < 1 || req->len > 4096u) {
			return -EINVAL;
		}
		pkt[0] = ESPI_OP_PUT_FLASH_NP;
		espi_hdr_set(&pkt[1],
			     req->cmd == ESPI_REQ_FLASH_READ ? ESPI_CT_FLASH_READ : ESPI_CT_FLASH_ERASE,
			     req->tag, req->len);
		espi_put_be32(&pkt[4], req->addr);
		n = 8;
		free = ESPI_STS_FLASH_NP_FREE;
		break;

	case ESPI_REQ_FLASH_WRITE:
		if (!has_write(req, 1, ESPI_MAX_PAYLOAD)) {
			return -EINVAL;
		}
		pkt[0] = ESPI_OP_PUT_FLASH_NP;
		espi_hdr_set(&pkt[1], ESPI_CT_FLASH_WRITE, req->tag, req->len);
		espi_put_be32(&pkt[4], req->addr);
		memcpy(&pkt[8], req->write, req->len);
		n = 8 + req->len;
		free = ESPI_STS_FLASH_NP_FREE;
		break;

	case ESPI_REQ_PUT_FLASH_C:
		if (req->len > ESPI_MAX_PAYLOAD || (req->len && !req->write)) {
			return -EINVAL;
		}
		pkt[0] = ESPI_OP_PUT_FLASH_C;
		if (req->len) {
			/* successful completion with data, "only" (first + last) */
			espi_hdr_set(&pkt[1], ESPI_CT_CMPL_DATA | 0x06u, req->tag, req->len);
			memcpy(&pkt[4], req->write, req->len);
		} else {
			espi_hdr_set(&pkt[1], ESPI_CT_CMPL_NO_DATA, req->tag, 0);
		}
		n = 4 + req->len;
		free = ESPI_STS_FLASH_C_FREE;
		break;

	case ESPI_REQ_GET_FLASH_C:
		pkt[0] = ESPI_OP_GET_FLASH_C;
		n = 1;
		break;

	case ESPI_REQ_GET_FLASH_NP:
		pkt[0] = ESPI_OP_GET_FLASH_NP;
		n = 1;
		break;

	/* ---- link ---- */
	case ESPI_REQ_RAW:
		if (!has_write(req, 1, ESPI_CMD_MAX_LEN - 1)) {
			return -EINVAL;
		}
		memcpy(pkt, req->write, req->len);
		if (req->flags & ESPI_REQ_F_NO_CRC) {
			*need_free = 0;
			return (int)req->len;
		}
		n = req->len;
		break;

	default:
		return -EINVAL;
	}

	pkt[n] = espi_crc8(pkt, n);
	*need_free = free;
	return (int)(n + 1);
}

static bool is_short_read(uint8_t cmd)
{
	return cmd == ESPI_REQ_IORD_SHORT || cmd == ESPI_REQ_MEMRD32_SHORT;
}

int espi_proto_extract(struct espi_request *req, const struct espi_rsp *rsp)
{
	const uint8_t *d = espi_rsp_data(rsp);
	size_t n = rsp->data_len;

	req->read_len = 0;
	if (!req->read || !n) {
		return 0;
	}

	if (is_short_read(req->cmd)) {
		/* PC completion appended: 3-byte header then data */
		if (espi_rsp_mod(rsp) == ESPI_RSP_MOD_PC) {
			if (n < 3 || (d[0] & 0xf9u) != ESPI_CT_CMPL_DATA) {
				return 0;
			}
			d += 3;
			n -= 3;
		}
		n = MIN(n, req->len);
	}

	req->read_len = MIN(n, req->read_size);
	memcpy(req->read, d, req->read_len);

	return (n > req->read_size) ? -ENOBUFS : 0;
}
