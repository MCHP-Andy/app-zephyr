/*
 * eSPI Host emulator - transport entry point
 *
 * espi_transfer() is the single API towards the application:
 *
 *   lock (semaphore)
 *     -> espi_proto_build()   request -> command bytes + CRC
 *     -> flow control         *_FREE check, GET_STATUS refresh if needed
 *     -> espi_xfer()          wire transaction (PHY)
 *     -> status / config / I/O mode bookkeeping
 *     -> espi_proto_extract() response payload -> req->read
 *   unlock
 *
 * The semaphore serializes the link and the host context; the internal
 * flow-control GET_STATUS runs inside the same critical section.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <string.h>

#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include <interface/espi.h>
#include <interface/espi_host.h>
#include <interface/espi_phy.h>

#include "espi_host_proto.h"
#include "espi_host_xfer.h"

LOG_MODULE_REGISTER(espi_host, CONFIG_ESPI_HOST_LOG_LEVEL);

static K_SEM_DEFINE(espi_sem, 1, 1);

static struct espi_host_info ctx;

/* used when the caller passes no trace, and for flow-control GET_STATUS */
static struct espi_rsp scratch_rsp;
static struct espi_rsp fc_rsp;

/* ---- locking ------------------------------------------------------------ */

static int lock(void)
{
	if (k_is_in_isr()) {
		return -EWOULDBLOCK;
	}
	if (k_sem_take(&espi_sem, K_MSEC(CONFIG_ESPI_HOST_LOCK_TIMEOUT_MS))) {
		LOG_WRN("transport busy (lock timeout)");
		return -EAGAIN;
	}
	return 0;
}

static void unlock(void)
{
	k_sem_give(&espi_sem);
}

/* ---- helpers (lock held) ------------------------------------------------ */

static void link_reset_locked(void)
{
	ctx.io_width = 1;
	ctx.status_valid = false;
}

static void trace_clear(struct espi_rsp *rsp)
{
	memset(rsp, 0, offsetof(struct espi_rsp, buf));
	rsp->code = ESPI_RSP_NO_RESPONSE;
}

static int run_locked(const uint8_t *pkt, size_t len, struct espi_rsp *rsp)
{
	int ret = espi_xfer(pkt, len, ctx.io_width, rsp);

	if (rsp->has_status && ret != -EBADMSG) {
		ctx.status = rsp->status;
		ctx.status_valid = true;
	}
	return ret;
}

static int wait_free_locked(uint16_t mask)
{
	static const uint8_t get_status[2] = { ESPI_OP_GET_STATUS, 0xfb }; /* CRC */
	int ret;

	if (ctx.status_valid && (ctx.status & mask)) {
		return 0;
	}

	/* refresh status once */
	trace_clear(&fc_rsp);
	ret = run_locked(get_status, sizeof(get_status), &fc_rsp);
	if (ret) {
		return ret;
	}
	if (!(ctx.status & mask)) {
		LOG_WRN("target not free (status 0x%04x, need 0x%04x)", ctx.status, mask);
		return -EBUSY;
	}
	return 0;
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

static void cache_cfg(uint32_t ofs, uint32_t val)
{
	switch (ofs) {
	case ESPI_CFG_DEVICE_ID:
		ctx.cfg_dev_id = val;
		break;
	case ESPI_CFG_GENERAL:
		ctx.cfg_general = val;
		break;
	case ESPI_CFG_CH0_PC:
	case ESPI_CFG_CH1_VW:
	case ESPI_CFG_CH2_OOB:
	case ESPI_CFG_CH3_FLASH:
		ctx.cfg_ch[(ofs >> 4) - 1] = val;
		break;
	default:
		break;
	}
}

/* Bookkeeping after an ACCEPTed request */
static void post_accept_locked(const struct espi_request *req, const struct espi_rsp *rsp)
{
	if (req->cmd == ESPI_REQ_GET_CONFIG && rsp->data_len >= 4) {
		cache_cfg(req->addr, espi_get_le32(espi_rsp_data(rsp)));
	} else if (req->cmd == ESPI_REQ_SET_CONFIG) {
		uint32_t val = espi_get_le32(req->write);

		cache_cfg(req->addr, val);
		/* new I/O mode takes effect from the next transaction */
		if (req->addr == ESPI_CFG_GENERAL) {
			uint8_t w = io_width_from_general(val);

			if (w != ctx.io_width) {
				LOG_INF("I/O mode x%u -> x%u", ctx.io_width, w);
				ctx.io_width = w;
			}
		}
	}
}

static int inband_reset_locked(struct espi_rsp *rsp)
{
	/* 16 clocks with all I/O lines high */
	static const uint8_t ones[8] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
	size_t n = 2u * ctx.io_width;
	int ret;

	memcpy(rsp->tx, ones, n);
	rsp->tx_len = n;
	ret = espi_xfer_no_rsp(ones, n, ctx.io_width);
	link_reset_locked();
	return ret;
}

/* ---- API ---------------------------------------------------------------- */

int espi_transfer(struct espi_request *req)
{
	struct espi_rsp *rsp;
	uint8_t pkt[ESPI_CMD_MAX_LEN];
	uint16_t need_free = 0;
	int len;
	int ret;

	if (!req || req->cmd >= ESPI_REQ_COUNT || (req->read_size && !req->read)) {
		return -EINVAL;
	}

	req->read_len = 0;
	req->rsp_code = ESPI_RSP_NO_RESPONSE;
	req->rsp_mod = 0;
	req->status = 0;
	req->wait_states = 0;

	ret = lock();
	if (ret) {
		return ret;
	}

	rsp = req->trace ? req->trace : &scratch_rsp;
	trace_clear(rsp);

	if (req->cmd == ESPI_REQ_INBAND_RESET) {
		ret = inband_reset_locked(rsp);
		goto out;
	}

	len = espi_proto_build(req, pkt, sizeof(pkt), &need_free);
	if (len < 0) {
		ret = len;
		goto out;
	}

	if (need_free && ctx.flow_ctrl && !(req->flags & ESPI_REQ_F_NO_FC)) {
		ret = wait_free_locked(need_free);
		if (ret) {
			goto out;
		}
	}

	ret = run_locked(pkt, (size_t)len, rsp);

	if (rsp->len) {
		req->rsp_code = (rsp->code == ESPI_RSP_NO_RESPONSE) ? ESPI_RSP_NO_RESPONSE
								     : espi_rsp_code(rsp);
		req->rsp_mod = espi_rsp_mod(rsp);
		req->wait_states = rsp->wait_states;
	}
	if (rsp->has_status) {
		req->status = rsp->status;
	}

	if (!ret) {
		if (req->rsp_code == ESPI_RSP_ACCEPT) {
			post_accept_locked(req, rsp);
		}
		ret = espi_proto_extract(req, rsp);
	}

out:
	unlock();
	return ret;
}

void espi_host_get_info(struct espi_host_info *info)
{
	bool locked = (lock() == 0);

	*info = ctx;
	if (locked) {
		unlock();
	}
}

int espi_host_set_io_width(uint8_t io_width)
{
	int ret;

	if (io_width != 1 && io_width != 2 && io_width != 4) {
		return -EINVAL;
	}
	ret = lock();
	if (ret) {
		return ret;
	}
	ctx.io_width = io_width;
	unlock();
	return 0;
}

void espi_host_set_flow_ctrl(bool on)
{
	if (!lock()) {
		ctx.flow_ctrl = on;
		unlock();
	}
}

int espi_host_reset(bool level)
{
	int ret = lock();

	if (ret) {
		return ret;
	}
	ret = espi_phy_reset_set(level);
	/* ESPI_RESET# returns the target to x1 / default configuration */
	link_reset_locked();
	unlock();
	return ret;
}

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

static int espi_host_init(void)
{
	memset(&ctx, 0, sizeof(ctx));
	ctx.io_width = 1;
	ctx.flow_ctrl = true;
	return 0;
}

SYS_INIT(espi_host_init, APPLICATION, ESPI_INIT_PRIO_PROTO);
