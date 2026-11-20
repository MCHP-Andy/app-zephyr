/*
 * eSPI Host emulator - simulator PHY driver (QEMU / no hardware)
 *
 * Implements the PHY interface with a software model of an eSPI *target*,
 * so the whole stack (shell -> proto -> xfer -> PHY) can be exercised on
 * qemu_cortex_m3:
 *
 *   phy_tx()              collects the command bytes
 *   phy_tar_turnaround()  decodes the command and builds the response
 *   phy_rx()              returns WAIT_STATE bytes, then the response,
 *                         0xFF (no response / floating bus) afterwards
 *   phy_cs_set(1)         ends the transaction (in-band RESET detection,
 *                         pending I/O mode switch)
 *
 * Target model
 *   - Capabilities & configuration registers 0x04/0x08/0x10/0x20/0x30/0x40,
 *     channel READY follows ENABLE, I/O mode switch after SET_CONFIGURATION
 *   - CRC-8 check (always logged, FATAL_ERROR when general cfg b[31] = 1)
 *   - Peripheral: I/O ports 0x00-0xFF (port 0x80 = POST code), 256 bytes of
 *     memory at SIM_MEM_BASE. Short cycles are ACCEPTed with data, PUT_NP
 *     MemRd32 is DEFERred and completed through GET_PC
 *   - Virtual wires: logs host wires, answers OOB_RST_WARN / HOST_RST_WARN /
 *     SUS_WARN# with the matching ACK, TARGET_BOOT_LOAD_DONE on VW enable
 *   - OOB: loop-back (PUT_OOB packet is returned by GET_OOB)
 *   - Flash: 1 KB RAM backed flash, read / write / erase DEFERred and
 *     completed through GET_FLASH_C; target requests (MAF) injected from the
 *     "espi_sim" shell are fetched with GET_FLASH_NP
 *   - Side-band: ESPI_RESET# (target silent while low), ALERT# asserted
 *     while any *_AVAIL bit is set
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <string.h>

#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include <interface/espi.h>
#include <interface/espi_phy.h>

LOG_MODULE_REGISTER(espi_sim, LOG_LEVEL_INF);

#define SIM_MEM_BASE    0x10000000u
#define SIM_MEM_SIZE    256u
#define SIM_IO_SIZE     256u
#define SIM_FLASH_SIZE  1024u
#define SIM_MAX_PAYLOAD 64u
#define SIM_QUEUE_DEPTH 8u
#define SIM_VW_MAX      16u

#define SIM_IN_MAX      (1u + 11u + 4096u + 1u)
#define SIM_OUT_MAX     (1u + 3u + SIM_MAX_PAYLOAD + 2u * 64u + 3u)

/* ---- configuration register model --------------------------------------- */

#define GEN_DEFAULT  ((3u << ESPI_GEN_IO_MODE_SUP_POS) | (3u << 16) | 0x0fu)
#define GEN_WR_MASK  (BIT(31) | BIT(30) | BIT(28) | ESPI_GEN_IO_MODE_SEL_MSK | \
		      (0x7u << ESPI_GEN_OP_FREQ_SEL_POS) | BIT(19) | (0xfu << 12))
#define PC_DEFAULT   (1u << 4)        /* max payload supported 64 B */
#define PC_WR_MASK   (BIT(0) | BIT(2) | (0x7u << 8) | (0x7u << 12))
#define VW_DEFAULT   (0x3fu << 8)     /* max VW count supported 64 */
#define VW_WR_MASK   (BIT(0) | (0x3fu << 16))
#define OOB_DEFAULT  (1u << 4)
#define OOB_WR_MASK  (BIT(0) | (0x7u << 8))
#define FC_DEFAULT   (1u << 5)
#define FC_WR_MASK   (BIT(0) | (0x7u << 2) | (0x7u << 8) | BIT(11) | (0x7u << 12))

struct sim_pkt {
	uint16_t len;
	uint8_t b[3 + 8 + SIM_MAX_PAYLOAD];
};

struct sim_queue {
	struct sim_pkt pkt[SIM_QUEUE_DEPTH];
	uint8_t head;
	uint8_t count;
};

static struct {
	/* side-band */
	bool reset_level;

	/* link */
	uint8_t io_width;
	uint8_t io_width_pending;
	uint32_t freq;
	uint16_t wait_states;

	/* registers */
	uint32_t gen;
	uint32_t ch[4]; /* PC, VW, OOB, FLASH */

	/* storage */
	uint8_t io[SIM_IO_SIZE];
	uint8_t mem[SIM_MEM_SIZE];
	uint8_t flash[SIM_FLASH_SIZE];

	/* target -> host traffic */
	struct sim_queue pc;
	struct sim_queue oob;
	struct sim_queue fc;
	struct sim_queue fnp;
	uint8_t vw_idx[SIM_VW_MAX];
	uint8_t vw_val[SIM_VW_MAX];
	uint8_t vw_count;

	/* current transaction */
	uint8_t in[SIM_IN_MAX];
	size_t in_len;
	uint8_t in_width;
	bool in_overflow;
	bool tar_done;
	uint8_t out[SIM_OUT_MAX];
	size_t out_len;
	size_t out_pos;
	uint16_t wait_left;

	uint32_t xfer_count;
} sim;

enum { CH_PC, CH_VW, CH_OOB, CH_FC };

static bool ch_en(int ch)
{
	return sim.ch[ch] & ESPI_CFG_CH_EN;
}

/* ---- queues ------------------------------------------------------------- */

static bool q_push(struct sim_queue *q, const uint8_t *b, size_t len)
{
	if (q->count >= SIM_QUEUE_DEPTH || len > sizeof(q->pkt[0].b)) {
		return false;
	}
	struct sim_pkt *p = &q->pkt[(q->head + q->count) % SIM_QUEUE_DEPTH];

	memcpy(p->b, b, len);
	p->len = (uint16_t)len;
	q->count++;
	return true;
}

static const struct sim_pkt *q_pop(struct sim_queue *q)
{
	const struct sim_pkt *p;

	if (!q->count) {
		return NULL;
	}
	p = &q->pkt[q->head];
	q->head = (q->head + 1) % SIM_QUEUE_DEPTH;
	q->count--;
	return p;
}

static void vw_push(uint8_t idx, uint8_t val)
{
	for (uint8_t i = 0; i < sim.vw_count; i++) {
		if (sim.vw_idx[i] == idx) {
			/* merge: wires marked valid in the new value override */
			uint8_t vmask = val >> 4;
			uint8_t valid = (sim.vw_val[i] >> 4) | vmask;
			uint8_t level = (sim.vw_val[i] & ~vmask & 0xf) | (val & vmask & 0xf);

			sim.vw_val[i] = (uint8_t)((valid << 4) | level);
			return;
		}
	}
	if (sim.vw_count < SIM_VW_MAX) {
		sim.vw_idx[sim.vw_count] = idx;
		sim.vw_val[sim.vw_count] = val;
		sim.vw_count++;
	}
}

static uint16_t sim_status(void)
{
	uint16_t st = ESPI_STS_PC_FREE | ESPI_STS_NP_FREE | ESPI_STS_VWIRE_FREE |
		      ESPI_STS_OOB_FREE | ESPI_STS_FLASH_C_FREE | ESPI_STS_FLASH_NP_FREE;

	if (sim.pc.count) {
		st |= ESPI_STS_PC_AVAIL;
	}
	if (sim.vw_count) {
		st |= ESPI_STS_VWIRE_AVAIL;
	}
	if (sim.oob.count) {
		st |= ESPI_STS_OOB_AVAIL;
	}
	if (sim.fc.count) {
		st |= ESPI_STS_FLASH_C_AVAIL;
	}
	if (sim.fnp.count) {
		st |= ESPI_STS_FLASH_NP_AVAIL;
	}
	return st;
}

/* ---- target reset ------------------------------------------------------- */

static void sim_target_reset(void)
{
	sim.io_width = 1;
	sim.io_width_pending = 0;
	sim.gen = GEN_DEFAULT;
	sim.ch[CH_PC] = PC_DEFAULT;
	sim.ch[CH_VW] = VW_DEFAULT;
	sim.ch[CH_OOB] = OOB_DEFAULT;
	sim.ch[CH_FC] = FC_DEFAULT;
	memset(&sim.pc, 0, sizeof(sim.pc));
	memset(&sim.oob, 0, sizeof(sim.oob));
	memset(&sim.fc, 0, sizeof(sim.fc));
	memset(&sim.fnp, 0, sizeof(sim.fnp));
	sim.vw_count = 0;
}

/* ---- response builder --------------------------------------------------- */

static void out_put(const uint8_t *b, size_t n)
{
	if (sim.out_len + n <= sizeof(sim.out)) {
		memcpy(&sim.out[sim.out_len], b, n);
		sim.out_len += n;
	}
}

static void out_byte(uint8_t b)
{
	out_put(&b, 1);
}

/* Finish: status (after any dequeue) + CRC */
static void rsp_end(void)
{
	uint16_t st = sim_status();

	out_byte((uint8_t)st);
	out_byte((uint8_t)(st >> 8));
	out_byte(espi_crc8(sim.out, sim.out_len));
}

static void rsp_simple(uint8_t code)
{
	sim.out_len = 0;
	out_byte(code);
	rsp_end();
}

/* ---- command length check ----------------------------------------------- */

/* expected command length (incl. CRC), 0 if unknown, -1 if not enough bytes */
static int expected_len(const uint8_t *c, size_t n)
{
	uint8_t op = c[0];

	switch (op) {
	case ESPI_OP_GET_STATUS:
	case ESPI_OP_GET_PC:
	case ESPI_OP_GET_NP:
	case ESPI_OP_GET_VWIRE:
	case ESPI_OP_GET_OOB:
	case ESPI_OP_GET_FLASH_C:
	case ESPI_OP_GET_FLASH_NP:
		return 2;
	case ESPI_OP_GET_CONFIGURATION:
		return 4;
	case ESPI_OP_SET_CONFIGURATION:
		return 8;
	case ESPI_OP_PUT_PC:
		if (n < 4) {
			return -1;
		}
		if (c[1] == ESPI_CT_MEM_WR32) {
			return 1 + 7 + (int)espi_hdr_len(&c[1]) + 1;
		}
		if (c[1] == ESPI_CT_MEM_WR64) {
			return 1 + 11 + (int)espi_hdr_len(&c[1]) + 1;
		}
		if ((c[1] & 0xf1u) == ESPI_CT_MSG) {
			return 1 + 8 + 1;
		}
		if ((c[1] & 0xf1u) == ESPI_CT_MSG_DATA) {
			return 1 + 8 + (int)espi_hdr_len(&c[1]) + 1;
		}
		return 0;
	case ESPI_OP_PUT_NP:
		if (n < 2) {
			return -1;
		}
		return (c[1] == ESPI_CT_MEM_RD64) ? 1 + 11 + 1 : 1 + 7 + 1;
	case ESPI_OP_PUT_VWIRE:
		if (n < 2) {
			return -1;
		}
		return 2 + 2 * ((c[1] & 0x3f) + 1) + 1;
	case ESPI_OP_PUT_OOB:
	case ESPI_OP_PUT_FLASH_C:
		if (n < 4) {
			return -1;
		}
		if (op == ESPI_OP_PUT_FLASH_C && (c[1] & 0xf9u) != ESPI_CT_CMPL_DATA) {
			return 1 + 3 + 1;
		}
		return 1 + 3 + (int)espi_hdr_len(&c[1]) + 1;
	case ESPI_OP_PUT_FLASH_NP:
		if (n < 4) {
			return -1;
		}
		return 1 + 7 + (c[1] == ESPI_CT_FLASH_WRITE ? (int)espi_hdr_len(&c[1]) : 0) + 1;
	default:
		break;
	}

	if (ESPI_OP_IS_SHORT(op) && ESPI_OP_SHORT_LEN(op) != 3) {
		int alen = ESPI_OP_SHORT_IS_IO(op) ? 2 : 4;
		int dlen = ESPI_OP_SHORT_IS_READ(op) ? 0 : (int)ESPI_OP_SHORT_LEN(op);

		return 1 + alen + dlen + 1;
	}
	return 0;
}

/* ---- channel handlers --------------------------------------------------- */

static uint32_t be32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static uint8_t *mem_ptr(uint32_t addr, size_t len)
{
	if (addr < SIM_MEM_BASE || addr - SIM_MEM_BASE + len > SIM_MEM_SIZE) {
		return NULL;
	}
	return &sim.mem[addr - SIM_MEM_BASE];
}

static void io_write(uint16_t port, const uint8_t *d, uint8_t n)
{
	for (uint8_t i = 0; i < n; i++) {
		uint16_t p = port + i;

		if (p < SIM_IO_SIZE) {
			sim.io[p] = d[i];
		}
	}
	if (port == 0x80) {
		LOG_INF("[SIM] POST code 0x%02x", d[0]);
	} else {
		LOG_INF("[SIM] IO wr 0x%04x len %u", port, n);
	}
}

/* Queue `len` bytes as successful completions with data (split by 64 B) */
static bool queue_cmpl_data(struct sim_queue *q, uint8_t tag, const uint8_t *src, size_t len)
{
	size_t nchunk = DIV_ROUND_UP(len, SIM_MAX_PAYLOAD);
	uint8_t pkt[3 + SIM_MAX_PAYLOAD];

	if (q->count + nchunk > SIM_QUEUE_DEPTH) {
		return false;
	}

	for (size_t i = 0; i < nchunk; i++) {
		size_t off = i * SIM_MAX_PAYLOAD;
		size_t n = MIN(SIM_MAX_PAYLOAD, len - off);
		/* b[2:1]: 00 middle, 01 first, 10 last, 11 only */
		uint8_t phase = (nchunk == 1) ? 3 : (i == 0) ? 1 : (i == nchunk - 1) ? 2 : 0;

		espi_hdr_set(pkt, ESPI_CT_CMPL_DATA | (phase << 1), tag, n);
		memcpy(&pkt[3], src + off, n);
		q_push(q, pkt, 3 + n);
	}
	return true;
}

static void queue_cmpl_nodata(struct sim_queue *q, uint8_t tag)
{
	uint8_t pkt[3];

	espi_hdr_set(pkt, ESPI_CT_CMPL_NO_DATA, tag, 0);
	q_push(q, pkt, 3);
}

static uint32_t *cfg_reg(uint16_t ofs)
{
	switch (ofs) {
	case ESPI_CFG_GENERAL:
		return &sim.gen;
	case ESPI_CFG_CH0_PC:
		return &sim.ch[CH_PC];
	case ESPI_CFG_CH1_VW:
		return &sim.ch[CH_VW];
	case ESPI_CFG_CH2_OOB:
		return &sim.ch[CH_OOB];
	case ESPI_CFG_CH3_FLASH:
		return &sim.ch[CH_FC];
	default:
		return NULL;
	}
}

static void do_set_config(uint16_t ofs, uint32_t val)
{
	static const uint32_t wmask[] = { PC_WR_MASK, VW_WR_MASK, OOB_WR_MASK, FC_WR_MASK };
	uint32_t *reg = cfg_reg(ofs);

	if (!reg) {
		LOG_WRN("[SIM] SET_CONFIG to read-only/unknown 0x%04x", ofs);
		return;
	}

	if (ofs == ESPI_CFG_GENERAL) {
		uint32_t sel = (val & ESPI_GEN_IO_MODE_SEL_MSK) >> ESPI_GEN_IO_MODE_SEL_POS;

		sim.gen = (sim.gen & ~GEN_WR_MASK) | (val & GEN_WR_MASK);
		/* takes effect after this transaction */
		sim.io_width_pending = (sel == 1) ? 2 : (sel == 2) ? 4 : 1;
		LOG_INF("[SIM] general cfg 0x%08x (x%u)", sim.gen, sim.io_width_pending);
		return;
	}

	int ch = (ofs >> 4) - 1;
	bool was_en = ch_en(ch);

	*reg = (*reg & ~wmask[ch]) | (val & wmask[ch]);
	/* READY follows ENABLE */
	*reg = (*reg & ~ESPI_CFG_CH_RDY) | ((*reg & ESPI_CFG_CH_EN) ? ESPI_CFG_CH_RDY : 0);

	if (!was_en && ch_en(ch)) {
		static const char *const names[] = { "PC", "VW", "OOB", "FLASH" };

		LOG_INF("[SIM] channel %s enabled", names[ch]);
		if (ch == CH_VW) {
			/* TARGET_BOOT_LOAD_DONE + TARGET_BOOT_LOAD_STATUS */
			vw_push(0x05, 0x99);
		}
	}
}

/* Host-to-target VW: log, answer the usual handshakes */
static void do_host_vw(uint8_t idx, uint8_t data)
{
	uint8_t valid = data >> 4;
	uint8_t level = data & 0xf;

	LOG_INF("[SIM] VW idx 0x%02x valid 0x%x level 0x%x", idx, valid, level);

	switch (idx) {
	case 0x03: /* b[2] OOB_RST_WARN -> idx 0x04 b[0] OOB_RST_ACK */
		if (valid & BIT(2)) {
			vw_push(0x04, BIT(4) | ((level >> 2) & 1));
		}
		break;
	case 0x07: /* b[0] HOST_RST_WARN -> idx 0x06 b[3] HOST_RST_ACK */
		if (valid & BIT(0)) {
			vw_push(0x06, BIT(7) | ((level & 1) << 3));
		}
		break;
	case 0x41: /* b[0] SUS_WARN# -> idx 0x40 b[0] SUS_ACK# */
		if (valid & BIT(0)) {
			vw_push(0x40, BIT(4) | (level & 1));
		}
		break;
	default:
		break;
	}
}

static void handle(const uint8_t *c, size_t n)
{
	uint8_t op = c[0];
	uint8_t code = ESPI_RSP_ACCEPT;
	const struct sim_pkt *p;

	sim.out_len = 0;

	switch (op) {
	case ESPI_OP_GET_STATUS:
		break;

	case ESPI_OP_GET_CONFIGURATION: {
		uint16_t ofs = ((uint16_t)c[1] << 8) | c[2];
		uint32_t *reg = cfg_reg(ofs);
		uint32_t v = (ofs == ESPI_CFG_DEVICE_ID) ? 0x00000001u : (reg ? *reg : 0);
		uint8_t d[4];

		out_byte(ESPI_RSP_ACCEPT);
		espi_put_le32(d, v);
		out_put(d, 4);
		rsp_end();
		return;
	}

	case ESPI_OP_SET_CONFIGURATION:
		do_set_config(((uint16_t)c[1] << 8) | c[2], espi_get_le32(&c[3]));
		break;

	case ESPI_OP_GET_PC:
		if (!ch_en(CH_PC) || !(p = q_pop(&sim.pc))) {
			code = ESPI_RSP_NON_FATAL_ERROR;
			break;
		}
		out_byte(ESPI_RSP_ACCEPT);
		out_put(p->b, p->len);
		rsp_end();
		return;

	case ESPI_OP_GET_NP: /* target-initiated non-posted: not modelled */
		code = ESPI_RSP_NON_FATAL_ERROR;
		break;

	case ESPI_OP_PUT_PC: {
		size_t len = espi_hdr_len(&c[1]);
		uint8_t *m;

		if (!ch_en(CH_PC)) {
			code = ESPI_RSP_NON_FATAL_ERROR;
			break;
		}
		if (c[1] == ESPI_CT_MEM_WR32) {
			m = mem_ptr(be32(&c[4]), len);
			if (m) {
				memcpy(m, &c[8], len);
			}
			LOG_INF("[SIM] MemWr32 0x%08x len %u%s", be32(&c[4]), (unsigned int)len,
				m ? "" : " (unmapped)");
		} else {
			LOG_INF("[SIM] PUT_PC cycle 0x%02x len %u", c[1], (unsigned int)len);
		}
		break;
	}

	case ESPI_OP_PUT_NP: {
		size_t len = espi_hdr_len(&c[1]);
		uint8_t tag = c[2] >> 4;
		uint8_t tmp[SIM_MEM_SIZE];
		const uint8_t *m;

		if (!ch_en(CH_PC) || c[1] != ESPI_CT_MEM_RD32 || len > SIM_MEM_SIZE) {
			code = ESPI_RSP_NON_FATAL_ERROR;
			break;
		}
		m = mem_ptr(be32(&c[4]), len);
		if (!m) {
			memset(tmp, 0xff, len); /* unmapped: master abort data */
			m = tmp;
		}
		LOG_INF("[SIM] MemRd32 0x%08x len %u -> DEFER", be32(&c[4]), (unsigned int)len);
		code = queue_cmpl_data(&sim.pc, tag, m, len) ? ESPI_RSP_DEFER
							      : ESPI_RSP_NON_FATAL_ERROR;
		break;
	}

	case ESPI_OP_PUT_VWIRE:
		if (!ch_en(CH_VW)) {
			code = ESPI_RSP_NON_FATAL_ERROR;
			break;
		}
		for (int i = 0; i <= (c[1] & 0x3f); i++) {
			do_host_vw(c[2 + 2 * i], c[3 + 2 * i]);
		}
		break;

	case ESPI_OP_GET_VWIRE:
		if (!ch_en(CH_VW) || !sim.vw_count) {
			code = ESPI_RSP_NON_FATAL_ERROR;
			break;
		}
		out_byte(ESPI_RSP_ACCEPT);
		out_byte(sim.vw_count - 1);
		for (uint8_t i = 0; i < sim.vw_count; i++) {
			out_byte(sim.vw_idx[i]);
			out_byte(sim.vw_val[i]);
		}
		sim.vw_count = 0;
		rsp_end();
		return;

	case ESPI_OP_PUT_OOB:
		if (!ch_en(CH_OOB) || espi_hdr_len(&c[1]) > SIM_MAX_PAYLOAD) {
			code = ESPI_RSP_NON_FATAL_ERROR;
			break;
		}
		LOG_INF("[SIM] OOB rx %u bytes (loop-back)", (unsigned int)espi_hdr_len(&c[1]));
		if (!q_push(&sim.oob, &c[1], 3 + espi_hdr_len(&c[1]))) {
			code = ESPI_RSP_NON_FATAL_ERROR;
		}
		break;

	case ESPI_OP_GET_OOB:
		if (!ch_en(CH_OOB) || !(p = q_pop(&sim.oob))) {
			code = ESPI_RSP_NON_FATAL_ERROR;
			break;
		}
		out_byte(ESPI_RSP_ACCEPT);
		out_put(p->b, p->len);
		rsp_end();
		return;

	case ESPI_OP_PUT_FLASH_NP: {
		uint8_t ct = c[1];
		uint8_t tag = c[2] >> 4;
		size_t len = espi_hdr_len(&c[1]);
		uint32_t addr = be32(&c[4]) % SIM_FLASH_SIZE;

		if (!ch_en(CH_FC) || addr + len > SIM_FLASH_SIZE) {
			code = ESPI_RSP_NON_FATAL_ERROR;
			break;
		}
		code = ESPI_RSP_DEFER;
		if (ct == ESPI_CT_FLASH_READ) {
			LOG_INF("[SIM] flash rd 0x%03x len %u", addr, (unsigned int)len);
			if (!queue_cmpl_data(&sim.fc, tag, &sim.flash[addr], len)) {
				code = ESPI_RSP_NON_FATAL_ERROR;
			}
		} else if (ct == ESPI_CT_FLASH_WRITE) {
			LOG_INF("[SIM] flash wr 0x%03x len %u", addr, (unsigned int)len);
			memcpy(&sim.flash[addr], &c[8], len);
			queue_cmpl_nodata(&sim.fc, tag);
		} else if (ct == ESPI_CT_FLASH_ERASE) {
			LOG_INF("[SIM] flash er 0x%03x len %u", addr, (unsigned int)len);
			memset(&sim.flash[addr], 0xff, len);
			queue_cmpl_nodata(&sim.fc, tag);
		} else {
			code = ESPI_RSP_NON_FATAL_ERROR;
		}
		break;
	}

	case ESPI_OP_GET_FLASH_C:
	case ESPI_OP_GET_FLASH_NP:
		p = ch_en(CH_FC) ? q_pop(op == ESPI_OP_GET_FLASH_C ? &sim.fc : &sim.fnp) : NULL;
		if (!p) {
			code = ESPI_RSP_NON_FATAL_ERROR;
			break;
		}
		out_byte(ESPI_RSP_ACCEPT);
		out_put(p->b, p->len);
		rsp_end();
		return;

	case ESPI_OP_PUT_FLASH_C:
		if (!ch_en(CH_FC)) {
			code = ESPI_RSP_NON_FATAL_ERROR;
			break;
		}
		LOG_INF("[SIM] flash completion from host: cycle 0x%02x tag %u", c[1], c[2] >> 4);
		if ((c[1] & 0xf9u) == ESPI_CT_CMPL_DATA) {
			LOG_HEXDUMP_INF(&c[4], espi_hdr_len(&c[1]), "[SIM] data");
		}
		break;

	default: {
		/* short peripheral cycles */
		uint8_t len = ESPI_OP_SHORT_LEN(op);

		if (!ch_en(CH_PC)) {
			code = ESPI_RSP_NON_FATAL_ERROR;
			break;
		}
		if (ESPI_OP_SHORT_IS_IO(op)) {
			uint16_t port = ((uint16_t)c[1] << 8) | c[2];

			if (!ESPI_OP_SHORT_IS_READ(op)) {
				io_write(port, &c[3], len);
				break;
			}
			out_byte(ESPI_RSP_ACCEPT);
			for (uint8_t i = 0; i < len; i++) {
				out_byte((port + i < SIM_IO_SIZE) ? sim.io[port + i] : 0xff);
			}
			rsp_end();
			return;
		}

		uint32_t addr = be32(&c[1]);
		uint8_t *m = mem_ptr(addr, len);

		if (!ESPI_OP_SHORT_IS_READ(op)) {
			if (m) {
				memcpy(m, &c[5], len);
			}
			LOG_INF("[SIM] MemWr32 short 0x%08x len %u%s", addr, len,
				m ? "" : " (unmapped)");
			break;
		}
		out_byte(ESPI_RSP_ACCEPT);
		for (uint8_t i = 0; i < len; i++) {
			out_byte(m ? m[i] : 0xff);
		}
		rsp_end();
		return;
	}
	}

	rsp_simple(code);
}

/* Decode the collected command (called on TAR) */
static void process(void)
{
	const uint8_t *c = sim.in;
	size_t n = sim.in_len;
	int exp;

	sim.out_len = 0;
	sim.out_pos = 0;
	sim.wait_left = 0;
	sim.xfer_count++;

	/* target held in reset, or host on the wrong I/O mode: nobody answers */
	if (!sim.reset_level) {
		return;
	}
	if (sim.in_width != sim.io_width) {
		LOG_WRN("[SIM] host x%u but target x%u -> no response", sim.in_width,
			sim.io_width);
		return;
	}
	if (n < 2 || sim.in_overflow) {
		return;
	}

	exp = expected_len(c, n);
	if (exp == 0) {
		LOG_WRN("[SIM] unknown opcode 0x%02x -> no response", c[0]);
		return;
	}
	if (exp < 0 || (size_t)exp != n) {
		LOG_ERR("[SIM] opcode 0x%02x length %u, expected %d", c[0], (unsigned int)n, exp);
		rsp_simple(ESPI_RSP_FATAL_ERROR);
		return;
	}

	if (espi_crc8(c, n - 1) != c[n - 1]) {
		LOG_WRN("[SIM] command CRC error: rx 0x%02x calc 0x%02x", c[n - 1],
			espi_crc8(c, n - 1));
		if (sim.gen & ESPI_GEN_CRC_CHECK_EN) {
			rsp_simple(ESPI_RSP_FATAL_ERROR);
			return;
		}
	}

	handle(c, n);
	sim.wait_left = sim.wait_states;
}

/* ---- PHY interface ------------------------------------------------------ */

const char *espi_phy_name(void)
{
	return "simulator";
}

int espi_phy_set_freq(uint32_t freq_hz)
{
	if (!freq_hz) {
		return -EINVAL;
	}
	sim.freq = freq_hz;
	return 0;
}

uint32_t espi_phy_get_freq(void)
{
	return sim.freq;
}

void phy_cs_set(bool level)
{
	if (!level) {
		sim.in_len = 0;
		sim.in_overflow = false;
		sim.in_width = 0;
		sim.tar_done = false;
		sim.out_len = 0;
		sim.out_pos = 0;
		return;
	}

	/* CS# de-asserted without TAR: in-band RESET (all ones) */
	if (!sim.tar_done && sim.in_len) {
		bool ones = true;

		for (size_t i = 0; i < sim.in_len; i++) {
			ones &= (sim.in[i] == 0xff);
		}
		if (ones && sim.reset_level) {
			LOG_INF("[SIM] in-band RESET");
			sim_target_reset();
		}
	}

	if (sim.io_width_pending) {
		sim.io_width = sim.io_width_pending;
		sim.io_width_pending = 0;
	}
}

int phy_tx(const uint8_t *buf, size_t len, uint8_t io_width)
{
	if (!sim.in_width) {
		sim.in_width = io_width;
	}
	if (sim.in_len + len > sizeof(sim.in)) {
		sim.in_overflow = true;
		return 0;
	}
	memcpy(&sim.in[sim.in_len], buf, len);
	sim.in_len += len;
	return 0;
}

int phy_tar_turnaround(uint8_t io_width)
{
	ARG_UNUSED(io_width);

	sim.tar_done = true;
	process();
	return 0;
}

int phy_rx(uint8_t *buf, size_t len, uint8_t io_width)
{
	ARG_UNUSED(io_width);

	for (size_t i = 0; i < len; i++) {
		if (sim.wait_left && sim.out_len) {
			sim.wait_left--;
			buf[i] = ESPI_RSP_WAIT_STATE;
		} else if (sim.out_pos < sim.out_len) {
			buf[i] = sim.out[sim.out_pos++];
		} else {
			buf[i] = 0xff; /* floating bus */
		}
	}
	return 0;
}

/* ---- side-band ---------------------------------------------------------- */

int espi_phy_reset_set(bool level)
{
	if (!level || !sim.reset_level) {
		/* assert, or de-assert after assert: target back to defaults */
		sim_target_reset();
	}
	if (level != sim.reset_level) {
		LOG_INF("[SIM] ESPI_RESET# %s", level ? "de-asserted" : "asserted");
	}
	sim.reset_level = level;
	return 0;
}

int espi_phy_reset_get(void)
{
	return sim.reset_level ? 1 : 0;
}

int espi_phy_alert_get(void)
{
	/* active low, asserted while the target has something to send */
	return (sim.reset_level && (sim_status() & (ESPI_STS_PC_AVAIL | ESPI_STS_NP_AVAIL |
						     ESPI_STS_VWIRE_AVAIL | ESPI_STS_OOB_AVAIL |
						     ESPI_STS_FLASH_C_AVAIL |
						     ESPI_STS_FLASH_NP_AVAIL)))
		       ? 0
		       : 1;
}

static int espi_phy_simulator_init(void)
{
	memset(&sim, 0, sizeof(sim));
	memset(sim.flash, 0xff, sizeof(sim.flash));
	for (size_t i = 0; i < SIM_MEM_SIZE; i++) {
		sim.mem[i] = (uint8_t)i;
	}
	sim.freq = CONFIG_ESPI_HOST_DEFAULT_FREQ_HZ;
	sim_target_reset();
	sim.reset_level = false; /* held in reset, like real hardware */

	LOG_INF("PHY simulator: mem @0x%08x (%u B), flash %u B", SIM_MEM_BASE, SIM_MEM_SIZE,
		SIM_FLASH_SIZE);
	return 0;
}

SYS_INIT(espi_phy_simulator_init, APPLICATION, ESPI_INIT_PRIO_DRIVER);

/* ---- simulator control shell (target-side stimulus) --------------------- */

#ifdef CONFIG_SHELL
#include <stdlib.h>
#include <zephyr/shell/shell.h>

static int sim_parse(const struct shell *sh, const char *s, unsigned long max, unsigned long *v)
{
	char *end;

	*v = strtoul(s, &end, 0);
	if (*end || *v > max) {
		shell_error(sh, "invalid value: %s", s);
		return -EINVAL;
	}
	return 0;
}

static int cmd_sim_wait(const struct shell *sh, size_t argc, char **argv)
{
	unsigned long v;

	if (argc > 1) {
		if (sim_parse(sh, argv[1], 1000, &v)) {
			return -EINVAL;
		}
		sim.wait_states = (uint16_t)v;
	}
	shell_print(sh, "WAIT_STATE bytes per response: %u", sim.wait_states);
	return 0;
}

static int cmd_sim_vw(const struct shell *sh, size_t argc, char **argv)
{
	unsigned long idx, val;

	ARG_UNUSED(argc);
	if (sim_parse(sh, argv[1], 0xff, &idx) || sim_parse(sh, argv[2], 0xff, &val)) {
		return -EINVAL;
	}
	vw_push((uint8_t)idx, (uint8_t)val);
	shell_print(sh, "queued target VW idx 0x%02lx data 0x%02lx", idx, val);
	return 0;
}

static int cmd_sim_oob(const struct shell *sh, size_t argc, char **argv)
{
	uint8_t pkt[3 + SIM_MAX_PAYLOAD];
	unsigned long v;
	size_t n = argc - 1;

	if (n > SIM_MAX_PAYLOAD) {
		return -EINVAL;
	}
	for (size_t i = 0; i < n; i++) {
		if (sim_parse(sh, argv[1 + i], 0xff, &v)) {
			return -EINVAL;
		}
		pkt[3 + i] = (uint8_t)v;
	}
	espi_hdr_set(pkt, ESPI_CT_OOB_SMBUS, 0, n);
	if (!q_push(&sim.oob, pkt, 3 + n)) {
		shell_error(sh, "OOB queue full");
		return -ENOMEM;
	}
	shell_print(sh, "queued target OOB packet (%u bytes)", (unsigned int)n);
	return 0;
}

static int cmd_sim_flashreq(const struct shell *sh, size_t argc, char **argv)
{
	uint8_t pkt[7];
	unsigned long addr, len, tag = 0;
	uint8_t ct;

	if (!strcmp(argv[1], "rd")) {
		ct = ESPI_CT_FLASH_READ;
	} else if (!strcmp(argv[1], "er")) {
		ct = ESPI_CT_FLASH_ERASE;
	} else {
		shell_error(sh, "usage: espi_sim flashreq <rd|er> <addr> <len> [tag]");
		return -EINVAL;
	}
	if (sim_parse(sh, argv[2], UINT32_MAX, &addr) || sim_parse(sh, argv[3], 4096, &len) ||
	    (argc > 4 && sim_parse(sh, argv[4], 15, &tag))) {
		return -EINVAL;
	}
	espi_hdr_set(pkt, ct, (uint8_t)tag, len);
	espi_put_be32(&pkt[3], (uint32_t)addr);
	if (!q_push(&sim.fnp, pkt, sizeof(pkt))) {
		shell_error(sh, "flash NP queue full");
		return -ENOMEM;
	}
	shell_print(sh, "queued target flash request");
	return 0;
}

static int cmd_sim_dump(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	shell_print(sh, "ESPI_RESET#=%d io=x%u xfers=%u wait=%u", sim.reset_level, sim.io_width,
		    sim.xfer_count, sim.wait_states);
	shell_print(sh, "general=0x%08x pc=0x%08x vw=0x%08x oob=0x%08x flash=0x%08x", sim.gen,
		    sim.ch[CH_PC], sim.ch[CH_VW], sim.ch[CH_OOB], sim.ch[CH_FC]);
	shell_print(sh, "queues: pc=%u vw=%u oob=%u flash_c=%u flash_np=%u status=0x%04x",
		    sim.pc.count, sim.vw_count, sim.oob.count, sim.fc.count, sim.fnp.count,
		    sim_status());
	shell_print(sh, "io[0x80]=0x%02x", sim.io[0x80]);
	shell_hexdump(sh, sim.flash, 32);
	return 0;
}

SHELL_STATIC_SUBCMD_SET_CREATE(sub_sim,
	SHELL_CMD(dump, NULL, "Show simulated target state", cmd_sim_dump),
	SHELL_CMD_ARG(wait, NULL, "WAIT_STATE bytes before each response [n]", cmd_sim_wait,
		      1, 1),
	SHELL_CMD_ARG(vw, NULL, "Queue target->host VW <idx> <data>", cmd_sim_vw, 3, 0),
	SHELL_CMD_ARG(oob, NULL, "Queue target->host OOB packet <bytes...>", cmd_sim_oob, 2,
		      SIM_MAX_PAYLOAD - 1),
	SHELL_CMD_ARG(flashreq, NULL, "Queue target flash request <rd|er> <addr> <len> [tag]",
		      cmd_sim_flashreq, 4, 1),
	SHELL_SUBCMD_SET_END
);

SHELL_CMD_REGISTER(espi_sim, &sub_sim, "eSPI target simulator control", NULL);
#endif /* CONFIG_SHELL */
