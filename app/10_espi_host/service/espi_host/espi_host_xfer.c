/*
 * eSPI Host emulator - transaction state machine
 *
 * The response length is not known in advance: it is decoded on the fly
 * from the response byte, the command opcode and the packet header that
 * the target returns, and the bytes are clocked in one chunk at a time.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include <interface/espi.h>
#include "espi_host_xfer.h"
#include <interface/espi_phy.h>

LOG_MODULE_REGISTER(espi_xfer, CONFIG_ESPI_HOST_LOG_LEVEL);

/* What follows the response byte (before status) */
enum rsp_payload {
	PL_NONE,
	PL_FIXED,      /* fixed number of bytes */
	PL_PC,         /* PC posted / non-posted / completion packet */
	PL_VW,         /* count + index/data pairs */
	PL_OOB,        /* OOB (tunneled SMBus) packet */
	PL_FLASH_REQ,  /* flash access request (GET_FLASH_NP) */
};

struct xfer_state {
	struct espi_rsp *rsp;
	uint8_t w;
};

/* clock in n bytes and append them to the response buffer */
static int rd(struct xfer_state *s, size_t n)
{
	struct espi_rsp *r = s->rsp;

	if (r->len + n > sizeof(r->buf)) {
		return -ENOMEM;
	}

	int ret = phy_rx(&r->buf[r->len], n, s->w);

	if (!ret) {
		r->len += n;
	}
	return ret;
}

static int rd_pc_pkt(struct xfer_state *s)
{
	struct espi_rsp *r = s->rsp;
	size_t hofs = r->len;
	size_t hlen;
	bool has_data;
	uint8_t ct;
	int ret;

	ret = rd(s, 1);
	if (ret) {
		return ret;
	}
	ct = r->buf[hofs];

	if (ct == ESPI_CT_MEM_RD32 || ct == ESPI_CT_MEM_WR32) {
		hlen = 7;
	} else if (ct == ESPI_CT_MEM_RD64 || ct == ESPI_CT_MEM_WR64) {
		hlen = 11;
	} else if ((ct & 0xf0u) == ESPI_CT_MSG) {
		hlen = 8;
	} else {
		hlen = 3; /* completions (0x06, 0x08..0x0F) */
	}

	has_data = (ct == ESPI_CT_MEM_WR32) || (ct == ESPI_CT_MEM_WR64) ||
		   ((ct & 0xf1u) == ESPI_CT_MSG_DATA) || ((ct & 0xf9u) == ESPI_CT_CMPL_DATA);

	ret = rd(s, hlen - 1);
	if (ret || !has_data) {
		return ret;
	}

	return rd(s, espi_hdr_len(&r->buf[hofs]));
}

static int rd_flash_req_pkt(struct xfer_state *s)
{
	struct espi_rsp *r = s->rsp;
	size_t hofs = r->len;
	int ret = rd(s, 7); /* cycle, tag/len, len, addr[31:0] */

	if (ret || r->buf[hofs] != ESPI_CT_FLASH_WRITE) {
		return ret;
	}
	return rd(s, espi_hdr_len(&r->buf[hofs]));
}

static int rd_oob_pkt(struct xfer_state *s)
{
	struct espi_rsp *r = s->rsp;
	size_t hofs = r->len;
	int ret = rd(s, 3);

	if (ret) {
		return ret;
	}
	return rd(s, espi_hdr_len(&r->buf[hofs]));
}

static int rd_vw_pkt(struct xfer_state *s)
{
	struct espi_rsp *r = s->rsp;
	size_t cofs = r->len;
	int ret = rd(s, 1);

	if (ret) {
		return ret;
	}
	/* count is 0-based: N+1 index/data pairs follow */
	return rd(s, 2u * ((r->buf[cofs] & 0x3fu) + 1u));
}

/* Decide what the target appends after the response byte */
static enum rsp_payload payload_kind(uint8_t op, uint8_t code, uint8_t mod, size_t *fixed)
{
	if (code == ESPI_RSP_ACCEPT) {
		switch (op) {
		case ESPI_OP_GET_CONFIGURATION:
			*fixed = 4;
			return PL_FIXED;
		case ESPI_OP_GET_PC:
		case ESPI_OP_GET_NP:
		case ESPI_OP_GET_FLASH_C:
			return PL_PC;
		case ESPI_OP_GET_VWIRE:
			return PL_VW;
		case ESPI_OP_GET_OOB:
			return PL_OOB;
		case ESPI_OP_GET_FLASH_NP:
			return PL_FLASH_REQ;
		default:
			break;
		}

		/* short read accepted without appended completion: raw data */
		if (ESPI_OP_IS_SHORT(op) && ESPI_OP_SHORT_IS_READ(op) &&
		    mod == ESPI_RSP_MOD_NONE) {
			*fixed = ESPI_OP_SHORT_LEN(op);
			return PL_FIXED;
		}
	}

	switch (mod) {
	case ESPI_RSP_MOD_PC:
	case ESPI_RSP_MOD_FC:
		return PL_PC; /* completion header format */
	case ESPI_RSP_MOD_VW:
		return PL_VW;
	default:
		return PL_NONE;
	}
}

static bool code_valid(uint8_t code)
{
	return code == ESPI_RSP_ACCEPT || code == ESPI_RSP_DEFER ||
	       code == ESPI_RSP_NON_FATAL_ERROR || code == ESPI_RSP_FATAL_ERROR;
}

static int run(const uint8_t *cmd, size_t cmd_len, struct xfer_state *s)
{
	struct espi_rsp *r = s->rsp;
	size_t fixed = 0;
	uint8_t b = ESPI_RSP_WAIT_STATE;
	int ret;

	/* 1. command phase */
	ret = phy_tx(cmd, cmd_len, s->w);
	if (ret) {
		return ret;
	}

	/* 2. turn-around */
	ret = phy_tar_turnaround(s->w);
	if (ret) {
		return ret;
	}

	/* 3. response byte, skipping WAIT_STATE */
	for (r->wait_states = 0;; r->wait_states++) {
		ret = phy_rx(&b, 1, s->w);
		if (ret) {
			return ret;
		}
		if (b != ESPI_RSP_WAIT_STATE) {
			break;
		}
		if (r->wait_states >= CONFIG_ESPI_HOST_MAX_WAIT_STATES) {
			return -ETIMEDOUT;
		}
	}

	r->buf[0] = b;
	r->len = 1;
	r->code = b;

	if (b == ESPI_RSP_NO_RESPONSE) {
		return -ENODEV;
	}
	if (!code_valid(b & ESPI_RSP_CODE_MSK)) {
		return -EPROTO;
	}

	/* 4. header / payload */
	r->data_ofs = 1;
	switch (payload_kind(cmd[0], b & ESPI_RSP_CODE_MSK, b >> ESPI_RSP_MOD_POS, &fixed)) {
	case PL_FIXED:
		ret = rd(s, fixed);
		break;
	case PL_PC:
		ret = rd_pc_pkt(s);
		break;
	case PL_VW:
		ret = rd_vw_pkt(s);
		break;
	case PL_OOB:
		ret = rd_oob_pkt(s);
		break;
	case PL_FLASH_REQ:
		ret = rd_flash_req_pkt(s);
		break;
	default:
		break;
	}
	if (ret) {
		return ret;
	}
	r->data_len = r->len - r->data_ofs;

	/* 5. status[7:0], status[15:8], CRC */
	ret = rd(s, 3);
	if (ret) {
		return ret;
	}

	r->status = (uint16_t)r->buf[r->len - 3] | ((uint16_t)r->buf[r->len - 2] << 8);
	r->has_status = true;
	r->crc_rx = r->buf[r->len - 1];
	r->crc_calc = espi_crc8(r->buf, r->len - 1);

	return (r->crc_rx == r->crc_calc) ? 0 : -EBADMSG;
}

int espi_xfer(const uint8_t *cmd, size_t cmd_len, uint8_t io_width, struct espi_rsp *rsp)
{
	struct xfer_state s = { .rsp = rsp, .w = io_width };
	int ret;

	if (!cmd || !cmd_len || cmd_len > sizeof(rsp->tx)) {
		return -EINVAL;
	}

	memcpy(rsp->tx, cmd, cmd_len);
	rsp->tx_len = cmd_len;
	rsp->len = 0;
	rsp->code = ESPI_RSP_NO_RESPONSE;
	rsp->data_ofs = 0;
	rsp->data_len = 0;
	rsp->has_status = false;
	rsp->wait_states = 0;

	phy_cs_set(false);
	ret = run(cmd, cmd_len, &s);
	phy_cs_set(true);

	return ret;
}

int espi_xfer_no_rsp(const uint8_t *cmd, size_t cmd_len, uint8_t io_width)
{
	int ret;

	phy_cs_set(false);
	ret = phy_tx(cmd, cmd_len, io_width);
	phy_cs_set(true);

	return ret;
}
