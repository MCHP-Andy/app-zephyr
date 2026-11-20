/*
 * eSPI Host emulator - protocol & channel layer
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <string.h>

#include <zephyr/init.h>
#include <zephyr/logging/log.h>

#include <interface/espi.h>
#include <interface/espi_phy.h>
#include "espi_host_proto.h"

LOG_MODULE_REGISTER(espi_proto, CONFIG_ESPI_HOST_LOG_LEVEL);

struct espi_host_ctx espi_host;

static int espi_proto_init(void)
{
	memset(&espi_host, 0, sizeof(espi_host));
	espi_host.io_width = 1;
	espi_host.flow_ctrl = true;
	return 0;
}

SYS_INIT(espi_proto_init, APPLICATION, ESPI_INIT_PRIO_PROTO);

const char *espi_rsp_code_str(uint8_t code)
{
	if (code == ESPI_RSP_NO_RESPONSE) {
		return "NO_RESPONSE";
	}
	switch (code & ESPI_RSP_CODE_MSK) {
	case ESPI_RSP_ACCEPT:
		return "ACCEPT";
	case ESPI_RSP_DEFER:
		return "DEFER";
	case ESPI_RSP_NON_FATAL_ERROR:
		return "NON_FATAL_ERROR";
	case ESPI_RSP_FATAL_ERROR:
		return "FATAL_ERROR";
	case ESPI_RSP_WAIT_STATE:
		return "WAIT_STATE";
	default:
		return "UNKNOWN";
	}
}

static uint8_t io_width_from_general(uint32_t gen)
{
	switch ((gen & ESPI_GEN_IO_MODE_SEL_MSK) >> ESPI_GEN_IO_MODE_SEL_POS) {
	case 1:
		return 2;
	case 2:
		return 4;
	default:
		return 1;
	}
}

/* Run the transaction and update the cached status */
static int xfer(const uint8_t *pkt, size_t len, struct espi_rsp *rsp)
{
	int ret = espi_xfer(pkt, len, espi_host.io_width, rsp);

	if (rsp->has_status && ret != -EBADMSG) {
		espi_host.status = rsp->status;
		espi_host.status_valid = true;
	}
	return ret;
}

/* Append CRC (pkt must have room for one more byte) and send */
static int send(uint8_t *pkt, size_t len, struct espi_rsp *rsp)
{
	pkt[len] = espi_crc8(pkt, len);
	return xfer(pkt, len + 1, rsp);
}

int espi_cmd_raw(const uint8_t *pkt, size_t len, bool add_crc, struct espi_rsp *rsp)
{
	uint8_t buf[ESPI_CMD_MAX_LEN];

	if (!len || len + (add_crc ? 1 : 0) > sizeof(buf)) {
		return -EINVAL;
	}
	memcpy(buf, pkt, len);

	return add_crc ? send(buf, len, rsp) : xfer(buf, len, rsp);
}

int espi_inband_reset(void)
{
	/* 16 clocks with all I/O lines high */
	static const uint8_t ones[8] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
	int ret = espi_xfer_no_rsp(ones, 2u * espi_host.io_width, espi_host.io_width);

	espi_host.io_width = 1;
	espi_host.status_valid = false;
	return ret;
}

/* ---- Flow control ------------------------------------------------------- */

static int wait_free(uint16_t mask)
{
	static struct espi_rsp st_rsp;
	int ret;

	if (!espi_host.flow_ctrl) {
		return 0;
	}

	if (espi_host.status_valid && (espi_host.status & mask)) {
		return 0;
	}

	/* refresh status once */
	ret = espi_get_status(&st_rsp);
	if (ret) {
		return ret;
	}
	if (!(espi_host.status & mask)) {
		LOG_WRN("target not free (status 0x%04x, need 0x%04x)", espi_host.status, mask);
		return -EBUSY;
	}

	return 0;
}

/* ---- Channel independent ------------------------------------------------ */

int espi_get_status(struct espi_rsp *rsp)
{
	uint8_t pkt[2] = { ESPI_OP_GET_STATUS };

	return send(pkt, 1, rsp);
}

static void cache_cfg(uint16_t ofs, uint32_t val)
{
	switch (ofs) {
	case ESPI_CFG_DEVICE_ID:
		espi_host.cfg_dev_id = val;
		break;
	case ESPI_CFG_GENERAL:
		espi_host.cfg_general = val;
		break;
	case ESPI_CFG_CH0_PC:
	case ESPI_CFG_CH1_VW:
	case ESPI_CFG_CH2_OOB:
	case ESPI_CFG_CH3_FLASH:
		espi_host.cfg_ch[(ofs >> 4) - 1] = val;
		break;
	default:
		break;
	}
}

int espi_get_config(uint16_t ofs, uint32_t *val, struct espi_rsp *rsp)
{
	uint8_t pkt[4] = { ESPI_OP_GET_CONFIGURATION, (uint8_t)(ofs >> 8), (uint8_t)ofs };
	int ret = send(pkt, 3, rsp);

	if (ret) {
		return ret;
	}
	if (espi_rsp_code(rsp) != ESPI_RSP_ACCEPT || rsp->data_len < 4) {
		return -EIO;
	}

	*val = espi_get_le32(espi_rsp_data(rsp));
	cache_cfg(ofs, *val);
	return 0;
}

int espi_set_config(uint16_t ofs, uint32_t val, struct espi_rsp *rsp)
{
	uint8_t pkt[8] = { ESPI_OP_SET_CONFIGURATION, (uint8_t)(ofs >> 8), (uint8_t)ofs };
	int ret;

	espi_put_le32(&pkt[3], val);
	ret = send(pkt, 7, rsp);
	if (ret) {
		return ret;
	}
	if (espi_rsp_code(rsp) != ESPI_RSP_ACCEPT) {
		return -EIO;
	}

	cache_cfg(ofs, val);

	/* new I/O mode takes effect from the next transaction */
	if (ofs == ESPI_CFG_GENERAL) {
		uint8_t w = io_width_from_general(val);

		if (w != espi_host.io_width) {
			LOG_INF("I/O mode x%u -> x%u", espi_host.io_width, w);
			espi_host.io_width = w;
		}
	}

	return 0;
}

/* ---- Peripheral channel ------------------------------------------------- */

static bool short_len_ok(uint8_t n)
{
	return n == 1 || n == 2 || n == 4;
}

int espi_put_iowr_short(uint16_t port, uint8_t n, uint32_t data, struct espi_rsp *rsp)
{
	uint8_t pkt[8];
	int ret;

	if (!short_len_ok(n)) {
		return -EINVAL;
	}
	ret = wait_free(ESPI_STS_NP_FREE);
	if (ret) {
		return ret;
	}

	pkt[0] = ESPI_OP_PUT_IOWR_SHORT(n);
	pkt[1] = (uint8_t)(port >> 8);
	pkt[2] = (uint8_t)port;
	for (uint8_t i = 0; i < n; i++) {
		pkt[3 + i] = (uint8_t)(data >> (8 * i));
	}
	return send(pkt, 3 + n, rsp);
}

int espi_put_iord_short(uint16_t port, uint8_t n, struct espi_rsp *rsp)
{
	uint8_t pkt[4];
	int ret;

	if (!short_len_ok(n)) {
		return -EINVAL;
	}
	ret = wait_free(ESPI_STS_NP_FREE);
	if (ret) {
		return ret;
	}

	pkt[0] = ESPI_OP_PUT_IORD_SHORT(n);
	pkt[1] = (uint8_t)(port >> 8);
	pkt[2] = (uint8_t)port;
	return send(pkt, 3, rsp);
}

int espi_put_memwr32_short(uint32_t addr, uint8_t n, uint32_t data, struct espi_rsp *rsp)
{
	uint8_t pkt[10];
	int ret;

	if (!short_len_ok(n)) {
		return -EINVAL;
	}
	ret = wait_free(ESPI_STS_PC_FREE);
	if (ret) {
		return ret;
	}

	pkt[0] = ESPI_OP_PUT_MEMWR32_SHORT(n);
	espi_put_be32(&pkt[1], addr);
	for (uint8_t i = 0; i < n; i++) {
		pkt[5 + i] = (uint8_t)(data >> (8 * i));
	}
	return send(pkt, 5 + n, rsp);
}

int espi_put_memrd32_short(uint32_t addr, uint8_t n, struct espi_rsp *rsp)
{
	uint8_t pkt[6];
	int ret;

	if (!short_len_ok(n)) {
		return -EINVAL;
	}
	ret = wait_free(ESPI_STS_NP_FREE);
	if (ret) {
		return ret;
	}

	pkt[0] = ESPI_OP_PUT_MEMRD32_SHORT(n);
	espi_put_be32(&pkt[1], addr);
	return send(pkt, 5, rsp);
}

int espi_put_memwr32(uint32_t addr, const uint8_t *data, size_t len, struct espi_rsp *rsp)
{
	uint8_t pkt[1 + 7 + ESPI_MAX_PAYLOAD + 1];
	int ret;

	if (!len || len > ESPI_MAX_PAYLOAD) {
		return -EINVAL;
	}
	ret = wait_free(ESPI_STS_PC_FREE);
	if (ret) {
		return ret;
	}

	pkt[0] = ESPI_OP_PUT_PC;
	espi_hdr_set(&pkt[1], ESPI_CT_MEM_WR32, espi_host.tag, len);
	espi_put_be32(&pkt[4], addr);
	memcpy(&pkt[8], data, len);
	return send(pkt, 8 + len, rsp);
}

int espi_put_memrd32(uint32_t addr, size_t len, struct espi_rsp *rsp)
{
	uint8_t pkt[1 + 7 + 1];
	int ret;

	if (!len || len > 4096u) {
		return -EINVAL;
	}
	ret = wait_free(ESPI_STS_NP_FREE);
	if (ret) {
		return ret;
	}

	pkt[0] = ESPI_OP_PUT_NP;
	espi_hdr_set(&pkt[1], ESPI_CT_MEM_RD32, espi_host.tag, len);
	espi_put_be32(&pkt[4], addr);
	return send(pkt, 8, rsp);
}

int espi_get_pc(struct espi_rsp *rsp)
{
	uint8_t pkt[2] = { ESPI_OP_GET_PC };

	return send(pkt, 1, rsp);
}

int espi_get_np(struct espi_rsp *rsp)
{
	uint8_t pkt[2] = { ESPI_OP_GET_NP };

	return send(pkt, 1, rsp);
}

int espi_rsp_short_data(const struct espi_rsp *rsp, uint8_t n, uint32_t *val)
{
	const uint8_t *d = espi_rsp_data(rsp);
	size_t len = rsp->data_len;
	uint32_t v = 0;

	if (espi_rsp_mod(rsp) == ESPI_RSP_MOD_PC) {
		/* appended completion: 3-byte header then data */
		if (len < 3 || (d[0] & 0xf9u) != ESPI_CT_CMPL_DATA) {
			return -ENODATA;
		}
		d += 3;
		len -= 3;
	}
	if (len < n) {
		return -ENODATA;
	}
	for (uint8_t i = 0; i < n; i++) {
		v |= (uint32_t)d[i] << (8 * i);
	}
	*val = v;
	return 0;
}

/* ---- Virtual wire channel ----------------------------------------------- */

int espi_put_vw(const uint8_t (*pairs)[2], size_t n, struct espi_rsp *rsp)
{
	uint8_t pkt[2 + 2 * 32 + 1];
	int ret;

	if (!n || n > 32) {
		return -EINVAL;
	}
	ret = wait_free(ESPI_STS_VWIRE_FREE);
	if (ret) {
		return ret;
	}

	pkt[0] = ESPI_OP_PUT_VWIRE;
	pkt[1] = (uint8_t)(n - 1); /* 0-based count */
	for (size_t i = 0; i < n; i++) {
		pkt[2 + 2 * i] = pairs[i][0];
		pkt[3 + 2 * i] = pairs[i][1];
	}
	return send(pkt, 2 + 2 * n, rsp);
}

int espi_get_vw(struct espi_rsp *rsp)
{
	uint8_t pkt[2] = { ESPI_OP_GET_VWIRE };

	return send(pkt, 1, rsp);
}

/* ---- OOB channel -------------------------------------------------------- */

int espi_put_oob(const uint8_t *data, size_t len, struct espi_rsp *rsp)
{
	uint8_t pkt[1 + 3 + ESPI_MAX_PAYLOAD + 1];
	int ret;

	if (!len || len > ESPI_MAX_PAYLOAD) {
		return -EINVAL;
	}
	ret = wait_free(ESPI_STS_OOB_FREE);
	if (ret) {
		return ret;
	}

	pkt[0] = ESPI_OP_PUT_OOB;
	espi_hdr_set(&pkt[1], ESPI_CT_OOB_SMBUS, espi_host.tag, len);
	memcpy(&pkt[4], data, len);
	return send(pkt, 4 + len, rsp);
}

int espi_get_oob(struct espi_rsp *rsp)
{
	uint8_t pkt[2] = { ESPI_OP_GET_OOB };

	return send(pkt, 1, rsp);
}

/* ---- Flash channel ------------------------------------------------------ */

int espi_put_flash_np(uint8_t cycle, uint32_t addr, size_t len, const uint8_t *data,
		      struct espi_rsp *rsp)
{
	uint8_t pkt[1 + 7 + ESPI_MAX_PAYLOAD + 1];
	size_t dlen = (cycle == ESPI_CT_FLASH_WRITE) ? len : 0;
	int ret;

	if (!len || len > 4096u || dlen > ESPI_MAX_PAYLOAD) {
		return -EINVAL;
	}
	ret = wait_free(ESPI_STS_FLASH_NP_FREE);
	if (ret) {
		return ret;
	}

	pkt[0] = ESPI_OP_PUT_FLASH_NP;
	espi_hdr_set(&pkt[1], cycle, espi_host.tag, len);
	espi_put_be32(&pkt[4], addr);
	if (dlen) {
		memcpy(&pkt[8], data, dlen);
	}
	return send(pkt, 8 + dlen, rsp);
}

int espi_put_flash_c(uint8_t tag, const uint8_t *data, size_t len, struct espi_rsp *rsp)
{
	uint8_t pkt[1 + 3 + ESPI_MAX_PAYLOAD + 1];
	int ret;

	if (len > ESPI_MAX_PAYLOAD) {
		return -EINVAL;
	}
	ret = wait_free(ESPI_STS_FLASH_C_FREE);
	if (ret) {
		return ret;
	}

	pkt[0] = ESPI_OP_PUT_FLASH_C;
	if (len) {
		/* successful completion with data, "only" (first+last) */
		espi_hdr_set(&pkt[1], ESPI_CT_CMPL_DATA | 0x06u, tag, len);
		memcpy(&pkt[4], data, len);
	} else {
		espi_hdr_set(&pkt[1], ESPI_CT_CMPL_NO_DATA, tag, 0);
	}
	return send(pkt, 4 + len, rsp);
}

int espi_get_flash_c(struct espi_rsp *rsp)
{
	uint8_t pkt[2] = { ESPI_OP_GET_FLASH_C };

	return send(pkt, 1, rsp);
}

int espi_get_flash_np(struct espi_rsp *rsp)
{
	uint8_t pkt[2] = { ESPI_OP_GET_FLASH_NP };

	return send(pkt, 1, rsp);
}
