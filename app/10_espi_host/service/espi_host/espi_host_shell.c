/*
 * eSPI Host emulator - shell interaction layer
 *
 * Parses CLI arguments, prints TX/RX hex dumps and decodes response code,
 * payload and the 16-bit status word into human readable form.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/shell/shell.h>

#include <interface/espi.h>
#include "espi_host_proto.h"
#include <interface/espi_phy.h>

static struct espi_rsp rsp;
static bool verbose = true;

/* ---- helpers ------------------------------------------------------------ */

static int parse_ul(const struct shell *sh, const char *s, unsigned long max, unsigned long *v)
{
	char *end;

	*v = strtoul(s, &end, 0);
	if (*end != '\0' || *v > max) {
		shell_error(sh, "invalid value: %s", s);
		return -EINVAL;
	}
	return 0;
}

static int parse_bytes(const struct shell *sh, size_t argc, char **argv, uint8_t *out,
		       size_t max)
{
	unsigned long v;

	if (argc > max) {
		shell_error(sh, "too many bytes (max %u)", (unsigned int)max);
		return -EINVAL;
	}
	for (size_t i = 0; i < argc; i++) {
		if (parse_ul(sh, argv[i], 0xff, &v)) {
			return -EINVAL;
		}
		out[i] = (uint8_t)v;
	}
	return (int)argc;
}

static void print_hex(const struct shell *sh, const char *tag, const uint8_t *b, size_t n)
{
	shell_fprintf(sh, SHELL_NORMAL, "%s", tag);
	for (size_t i = 0; i < n; i++) {
		if (i && (i % 16) == 0) {
			shell_fprintf(sh, SHELL_NORMAL, "\n%*s", (int)strlen(tag), "");
		}
		shell_fprintf(sh, SHELL_NORMAL, " %02x", b[i]);
	}
	shell_fprintf(sh, SHELL_NORMAL, "\n");
}

static void print_status(const struct shell *sh, uint16_t st)
{
	static const struct {
		uint16_t bit;
		const char *name;
	} bits[] = {
		{ ESPI_STS_PC_FREE, "PC_FREE" },
		{ ESPI_STS_NP_FREE, "NP_FREE" },
		{ ESPI_STS_VWIRE_FREE, "VWIRE_FREE" },
		{ ESPI_STS_OOB_FREE, "OOB_FREE" },
		{ ESPI_STS_PC_AVAIL, "PC_AVAIL" },
		{ ESPI_STS_NP_AVAIL, "NP_AVAIL" },
		{ ESPI_STS_VWIRE_AVAIL, "VWIRE_AVAIL" },
		{ ESPI_STS_OOB_AVAIL, "OOB_AVAIL" },
		{ ESPI_STS_FLASH_C_FREE, "FLASH_C_FREE" },
		{ ESPI_STS_FLASH_NP_FREE, "FLASH_NP_FREE" },
		{ ESPI_STS_FLASH_C_AVAIL, "FLASH_C_AVAIL" },
		{ ESPI_STS_FLASH_NP_AVAIL, "FLASH_NP_AVAIL" },
	};

	shell_fprintf(sh, SHELL_NORMAL, "STATUS 0x%04x [", st);
	for (size_t i = 0; i < ARRAY_SIZE(bits); i++) {
		if (st & bits[i].bit) {
			shell_fprintf(sh, SHELL_NORMAL, " %s", bits[i].name);
		}
	}
	shell_fprintf(sh, SHELL_NORMAL, " ]\n");
}

static const char *cycle_str(uint8_t ct, bool flash_req)
{
	if (flash_req) {
		switch (ct) {
		case ESPI_CT_FLASH_READ:
			return "FLASH_READ";
		case ESPI_CT_FLASH_WRITE:
			return "FLASH_WRITE";
		case ESPI_CT_FLASH_ERASE:
			return "FLASH_ERASE";
		default:
			return "FLASH_?";
		}
	}
	switch (ct) {
	case ESPI_CT_MEM_RD32:
		return "MEM_RD32";
	case ESPI_CT_MEM_WR32:
		return "MEM_WR32";
	case ESPI_CT_MEM_RD64:
		return "MEM_RD64";
	case ESPI_CT_MEM_WR64:
		return "MEM_WR64";
	case ESPI_CT_CMPL_NO_DATA:
		return "CMPL";
	case ESPI_CT_OOB_SMBUS:
		return "OOB_SMBUS";
	default:
		break;
	}
	if ((ct & 0xf1u) == ESPI_CT_MSG) {
		return "MSG";
	}
	if ((ct & 0xf1u) == ESPI_CT_MSG_DATA) {
		return "MSG_DATA";
	}
	if ((ct & 0xf9u) == ESPI_CT_CMPL_DATA) {
		return "CMPL_DATA";
	}
	if ((ct & 0xf9u) == ESPI_CT_CMPL_UNSUCCESS) {
		return "CMPL_UNSUCCESSFUL";
	}
	return "?";
}

/* Decode a PC / OOB / flash packet located in the response payload */
static void print_pkt(const struct shell *sh, const uint8_t *p, size_t n, bool flash_req)
{
	size_t hlen;

	if (n < 3) {
		print_hex(sh, "  DATA:", p, n);
		return;
	}

	shell_print(sh, "  %s (0x%02x) tag=%u len=%u", cycle_str(p[0], flash_req), p[0],
		    p[1] >> 4, (unsigned int)espi_hdr_len(p));

	if (flash_req || p[0] <= ESPI_CT_MEM_WR32) {
		hlen = 7;
	} else if (p[0] <= ESPI_CT_MEM_WR64) {
		hlen = 11;
	} else if ((p[0] & 0xf0u) == ESPI_CT_MSG) {
		hlen = 8;
	} else {
		hlen = 3;
	}

	if (hlen == 7 && n >= 7) {
		shell_print(sh, "  addr=0x%02x%02x%02x%02x", p[3], p[4], p[5], p[6]);
	} else if (hlen == 11 && n >= 11) {
		shell_print(sh, "  addr=0x%02x%02x%02x%02x%02x%02x%02x%02x", p[3], p[4], p[5],
			    p[6], p[7], p[8], p[9], p[10]);
	} else if (hlen == 8 && n >= 8) {
		shell_print(sh, "  msg_code=0x%02x specific=%02x %02x %02x %02x", p[3], p[4],
			    p[5], p[6], p[7]);
	}
	if (n > hlen) {
		print_hex(sh, "  DATA:", p + hlen, n - hlen);
	}
}

static void print_payload(const struct shell *sh, const struct espi_rsp *r)
{
	const uint8_t *d = espi_rsp_data(r);
	uint8_t op = r->tx[0];
	uint8_t mod = espi_rsp_mod(r);

	if (!r->data_len) {
		return;
	}

	if (op == ESPI_OP_GET_CONFIGURATION && espi_rsp_code(r) == ESPI_RSP_ACCEPT) {
		shell_print(sh, "  CONFIG = 0x%08x", espi_get_le32(d));
		return;
	}
	if (op == ESPI_OP_GET_VWIRE || mod == ESPI_RSP_MOD_VW) {
		size_t cnt = (d[0] & 0x3fu) + 1u;

		shell_print(sh, "  VW groups=%u", (unsigned int)cnt);
		for (size_t i = 0; i < cnt && 2 + 2 * i < r->data_len; i++) {
			uint8_t v = d[2 + 2 * i];

			shell_print(sh, "    idx 0x%02x data 0x%02x (valid 0x%x level 0x%x)",
				    d[1 + 2 * i], v, v >> 4, v & 0xf);
		}
		return;
	}
	if (op == ESPI_OP_GET_PC || op == ESPI_OP_GET_NP || op == ESPI_OP_GET_OOB ||
	    op == ESPI_OP_GET_FLASH_C || op == ESPI_OP_GET_FLASH_NP || mod != ESPI_RSP_MOD_NONE) {
		print_pkt(sh, d, r->data_len, op == ESPI_OP_GET_FLASH_NP);
		return;
	}
	print_hex(sh, "  DATA:", d, r->data_len);
}

/* Print the result of a transaction; returns shell status */
static int report(const struct shell *sh, int ret)
{
	if (verbose && rsp.tx_len) {
		print_hex(sh, "TX:", rsp.tx, rsp.tx_len);
	}
	if (verbose && rsp.len) {
		print_hex(sh, "RX:", rsp.buf, rsp.len);
	}

	switch (ret) {
	case 0:
	case -EBADMSG:
	case -EIO:
		break;
	case -ENODEV:
		shell_error(sh, "NO_RESPONSE (0xFF) - target not present / not out of reset?");
		return ret;
	case -ETIMEDOUT:
		shell_error(sh, "timeout: %u WAIT_STATE bytes", rsp.wait_states);
		return ret;
	case -EPROTO:
		shell_error(sh, "invalid response byte 0x%02x", rsp.code);
		return ret;
	case -EBUSY:
		shell_error(sh, "channel not free (flow control), see 'espi status'");
		return ret;
	default:
		shell_error(sh, "error %d", ret);
		return ret;
	}

	if (!rsp.len) {
		shell_error(sh, "no response (%d)", ret);
		return ret;
	}

	shell_print(sh, "RSP 0x%02x %s%s%s%s wait=%u", rsp.code, espi_rsp_code_str(rsp.code),
		    espi_rsp_mod(&rsp) == ESPI_RSP_MOD_PC ? " +PC" : "",
		    espi_rsp_mod(&rsp) == ESPI_RSP_MOD_VW ? " +VW" : "",
		    espi_rsp_mod(&rsp) == ESPI_RSP_MOD_FC ? " +FC" : "", rsp.wait_states);
	print_payload(sh, &rsp);
	if (rsp.has_status) {
		print_status(sh, rsp.status);
	}
	if (ret == -EBADMSG) {
		shell_error(sh, "CRC error: rx=0x%02x calc=0x%02x", rsp.crc_rx, rsp.crc_calc);
		return ret;
	}
	return 0;
}

#define RUN(expr)                                                                          \
	do {                                                                               \
		memset(&rsp, 0, offsetof(struct espi_rsp, buf));                           \
		return report(sh, (expr));                                                 \
	} while (0)

/* ---- link / phy --------------------------------------------------------- */

static int cmd_phy(const struct shell *sh, size_t argc, char **argv)
{
	if (argc > 1) {
		enum espi_phy_type t;

		if (!strcmp(argv[1], "qmspi")) {
			t = ESPI_PHY_QMSPI;
		} else if (!strcmp(argv[1], "gpio")) {
			t = ESPI_PHY_GPIO;
		} else {
			shell_error(sh, "usage: espi phy [qmspi|gpio]");
			return -EINVAL;
		}
		int ret = espi_phy_select(t);

		if (ret) {
			shell_error(sh, "select %s failed (%d)", argv[1], ret);
			return ret;
		}
	}
	shell_print(sh, "phy=%s freq=%u Hz io=x%u", espi_phy_name(espi_phy_current()),
		    espi_phy_get_freq(), espi_host.io_width);
	return 0;
}

static int cmd_freq(const struct shell *sh, size_t argc, char **argv)
{
	unsigned long v;

	if (argc > 1) {
		if (parse_ul(sh, argv[1], 48000000, &v)) {
			return -EINVAL;
		}
		if (espi_phy_set_freq(v)) {
			shell_error(sh, "unsupported frequency");
			return -EINVAL;
		}
	}
	shell_print(sh, "freq=%u Hz", espi_phy_get_freq());
	return 0;
}

static int cmd_io(const struct shell *sh, size_t argc, char **argv)
{
	unsigned long v;

	if (argc > 1) {
		if (parse_ul(sh, argv[1], 4, &v) || v == 0 || v == 3) {
			shell_error(sh, "usage: espi io [1|2|4]");
			return -EINVAL;
		}
		espi_host.io_width = (uint8_t)v;
		shell_warn(sh, "host side only - target must be set via 'espi setcfg 0x08'");
	}
	shell_print(sh, "io=x%u", espi_host.io_width);
	return 0;
}

static int cmd_reset(const struct shell *sh, size_t argc, char **argv)
{
	if (argc > 1) {
		if (!strcmp(argv[1], "pulse")) {
			espi_phy_reset_set(false);
			k_msleep(10);
			espi_phy_reset_set(true);
		} else {
			espi_phy_reset_set(argv[1][0] != '0');
		}
		/* eSPI_RESET# returns the target to x1 / default config */
		espi_host.io_width = 1;
		espi_host.status_valid = false;
	}
	shell_print(sh, "ESPI_RESET# = %d", espi_phy_reset_get());
	return 0;
}

static int cmd_inband_reset(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	int ret = espi_inband_reset();

	shell_print(sh, "in-band RESET sent (%d), io=x1", ret);
	return ret;
}

static int cmd_alert(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	int v = espi_phy_alert_get();

	if (v < 0) {
		shell_error(sh, "ALERT# pin not configured");
		return v;
	}
	shell_print(sh, "ALERT# = %d%s", v, v ? "" : " (asserted)");
	return 0;
}

static int cmd_verbose(const struct shell *sh, size_t argc, char **argv)
{
	if (argc > 1) {
		verbose = !strcmp(argv[1], "on") || argv[1][0] == '1';
	}
	shell_print(sh, "verbose=%s", verbose ? "on" : "off");
	return 0;
}

static int cmd_fc(const struct shell *sh, size_t argc, char **argv)
{
	if (argc > 1) {
		espi_host.flow_ctrl = !strcmp(argv[1], "on") || argv[1][0] == '1';
	}
	shell_print(sh, "flow control=%s", espi_host.flow_ctrl ? "on" : "off");
	return 0;
}

static int cmd_tag(const struct shell *sh, size_t argc, char **argv)
{
	unsigned long v;

	if (argc > 1) {
		if (parse_ul(sh, argv[1], 15, &v)) {
			return -EINVAL;
		}
		espi_host.tag = (uint8_t)v;
	}
	shell_print(sh, "tag=%u", espi_host.tag);
	return 0;
}

/* ---- channel independent ------------------------------------------------ */

static int cmd_status(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);
	RUN(espi_get_status(&rsp));
}

static int cmd_getcfg(const struct shell *sh, size_t argc, char **argv)
{
	unsigned long ofs;
	uint32_t val;

	ARG_UNUSED(argc);
	if (parse_ul(sh, argv[1], 0xffff, &ofs)) {
		return -EINVAL;
	}
	RUN(espi_get_config((uint16_t)ofs, &val, &rsp));
}

static int cmd_setcfg(const struct shell *sh, size_t argc, char **argv)
{
	unsigned long ofs, val;

	ARG_UNUSED(argc);
	if (parse_ul(sh, argv[1], 0xffff, &ofs) || parse_ul(sh, argv[2], UINT32_MAX, &val)) {
		return -EINVAL;
	}
	RUN(espi_set_config((uint16_t)ofs, (uint32_t)val, &rsp));
}

static int cmd_raw(const struct shell *sh, size_t argc, char **argv)
{
	uint8_t buf[ESPI_CMD_MAX_LEN];
	bool add_crc = true;
	int n;

	argc--;
	argv++;
	if (argc && !strcmp(argv[0], "-n")) {
		add_crc = false;
		argc--;
		argv++;
	}
	if (!argc) {
		shell_error(sh, "usage: espi raw [-n] <b0> [b1 ...]");
		return -EINVAL;
	}
	n = parse_bytes(sh, argc, argv, buf, sizeof(buf) - 1);
	if (n < 0) {
		return n;
	}
	RUN(espi_cmd_raw(buf, n, add_crc, &rsp));
}

/* Simple bring-up: release reset, read capabilities, enable channels */
static int cmd_init(const struct shell *sh, size_t argc, char **argv)
{
	static const uint16_t chs[] = { ESPI_CFG_CH0_PC, ESPI_CFG_CH1_VW, ESPI_CFG_CH2_OOB,
					ESPI_CFG_CH3_FLASH };
	static const char *const names[] = { "PC", "VW", "OOB", "FLASH" };
	unsigned long io = 1;
	uint32_t v;
	int ret;

	if (argc > 1 && (parse_ul(sh, argv[1], 4, &io) || io == 0 || io == 3)) {
		shell_error(sh, "usage: espi init [1|2|4]");
		return -EINVAL;
	}

	espi_phy_reset_set(false);
	k_msleep(10);
	espi_phy_reset_set(true);
	espi_host.io_width = 1;
	espi_host.status_valid = false;
	k_msleep(50);

	ret = espi_get_config(ESPI_CFG_DEVICE_ID, &v, &rsp);
	if (ret) {
		shell_error(sh, "GET_CONFIGURATION(0x04) failed");
		return report(sh, ret);
	}
	shell_print(sh, "Device ID     = 0x%08x", v);

	ret = espi_get_config(ESPI_CFG_GENERAL, &v, &rsp);
	if (ret) {
		return report(sh, ret);
	}
	shell_print(sh, "General       = 0x%08x", v);

	if (io != 1) {
		uint32_t sup = (v >> ESPI_GEN_IO_MODE_SUP_POS) & 0x3u;
		uint32_t sel = (io == 2) ? 1u : 2u;

		if (!(sup & sel)) {
			shell_warn(sh, "target does not support x%lu (sup=%u)", io, sup);
		} else {
			v = (v & ~ESPI_GEN_IO_MODE_SEL_MSK) | (sel << ESPI_GEN_IO_MODE_SEL_POS);
			ret = espi_set_config(ESPI_CFG_GENERAL, v, &rsp);
			if (ret) {
				return report(sh, ret);
			}
		}
	}

	for (size_t i = 0; i < ARRAY_SIZE(chs); i++) {
		uint32_t en = ESPI_CFG_CH_EN | ((chs[i] == ESPI_CFG_CH0_PC) ? BIT(2) : 0);

		ret = espi_get_config(chs[i], &v, &rsp);
		if (ret) {
			return report(sh, ret);
		}
		ret = espi_set_config(chs[i], v | en, &rsp);
		if (ret) {
			shell_warn(sh, "%-5s enable failed", names[i]);
			continue;
		}
		for (int t = 0; t < 100; t++) {
			if (!espi_get_config(chs[i], &v, &rsp) && (v & ESPI_CFG_CH_RDY)) {
				break;
			}
			k_msleep(1);
		}
		shell_print(sh, "CH %-5s cfg  = 0x%08x %s", names[i], v,
			    (v & ESPI_CFG_CH_RDY) ? "READY" : "not ready");
	}

	ret = espi_get_status(&rsp);
	if (!ret) {
		print_status(sh, rsp.status);
	}
	return ret;
}

/* GET_STATUS and fetch every available packet once */
static int cmd_poll(const struct shell *sh, size_t argc, char **argv)
{
	static const struct {
		uint16_t bit;
		int (*fn)(struct espi_rsp *r);
		const char *name;
	} q[] = {
		{ ESPI_STS_PC_AVAIL, espi_get_pc, "GET_PC" },
		{ ESPI_STS_NP_AVAIL, espi_get_np, "GET_NP" },
		{ ESPI_STS_VWIRE_AVAIL, espi_get_vw, "GET_VWIRE" },
		{ ESPI_STS_OOB_AVAIL, espi_get_oob, "GET_OOB" },
		{ ESPI_STS_FLASH_C_AVAIL, espi_get_flash_c, "GET_FLASH_C" },
		{ ESPI_STS_FLASH_NP_AVAIL, espi_get_flash_np, "GET_FLASH_NP" },
	};
	uint16_t st;
	int ret;

	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	memset(&rsp, 0, offsetof(struct espi_rsp, buf));
	ret = espi_get_status(&rsp);
	if (ret) {
		return report(sh, ret);
	}
	st = rsp.status;
	print_status(sh, st);

	for (size_t i = 0; i < ARRAY_SIZE(q); i++) {
		if (st & q[i].bit) {
			shell_print(sh, "--- %s", q[i].name);
			memset(&rsp, 0, offsetof(struct espi_rsp, buf));
			report(sh, q[i].fn(&rsp));
		}
	}
	return 0;
}

/* ---- peripheral channel ------------------------------------------------- */

static int cmd_pc_iowr(const struct shell *sh, size_t argc, char **argv)
{
	unsigned long port, n, data;

	ARG_UNUSED(argc);
	if (parse_ul(sh, argv[1], 0xffff, &port) || parse_ul(sh, argv[2], 4, &n) ||
	    parse_ul(sh, argv[3], UINT32_MAX, &data)) {
		return -EINVAL;
	}
	RUN(espi_put_iowr_short((uint16_t)port, (uint8_t)n, (uint32_t)data, &rsp));
}

static int cmd_pc_iord(const struct shell *sh, size_t argc, char **argv)
{
	unsigned long port, n;
	uint32_t val;
	int ret;

	ARG_UNUSED(argc);
	if (parse_ul(sh, argv[1], 0xffff, &port) || parse_ul(sh, argv[2], 4, &n)) {
		return -EINVAL;
	}
	memset(&rsp, 0, offsetof(struct espi_rsp, buf));
	ret = report(sh, espi_put_iord_short((uint16_t)port, (uint8_t)n, &rsp));
	if (!ret && espi_rsp_code(&rsp) == ESPI_RSP_ACCEPT &&
	    !espi_rsp_short_data(&rsp, (uint8_t)n, &val)) {
		shell_print(sh, "IO[0x%04lx] = 0x%0*x", port, (int)(2 * n), val);
	}
	return ret;
}

static int cmd_pc_memwr_s(const struct shell *sh, size_t argc, char **argv)
{
	unsigned long addr, n, data;

	ARG_UNUSED(argc);
	if (parse_ul(sh, argv[1], UINT32_MAX, &addr) || parse_ul(sh, argv[2], 4, &n) ||
	    parse_ul(sh, argv[3], UINT32_MAX, &data)) {
		return -EINVAL;
	}
	RUN(espi_put_memwr32_short((uint32_t)addr, (uint8_t)n, (uint32_t)data, &rsp));
}

static int cmd_pc_memrd_s(const struct shell *sh, size_t argc, char **argv)
{
	unsigned long addr, n;
	uint32_t val;
	int ret;

	ARG_UNUSED(argc);
	if (parse_ul(sh, argv[1], UINT32_MAX, &addr) || parse_ul(sh, argv[2], 4, &n)) {
		return -EINVAL;
	}
	memset(&rsp, 0, offsetof(struct espi_rsp, buf));
	ret = report(sh, espi_put_memrd32_short((uint32_t)addr, (uint8_t)n, &rsp));
	if (!ret && espi_rsp_code(&rsp) == ESPI_RSP_ACCEPT &&
	    !espi_rsp_short_data(&rsp, (uint8_t)n, &val)) {
		shell_print(sh, "MEM[0x%08lx] = 0x%0*x", addr, (int)(2 * n), val);
	}
	return ret;
}

static int cmd_pc_memwr(const struct shell *sh, size_t argc, char **argv)
{
	uint8_t data[ESPI_MAX_PAYLOAD];
	unsigned long addr;
	int n;

	if (parse_ul(sh, argv[1], UINT32_MAX, &addr)) {
		return -EINVAL;
	}
	n = parse_bytes(sh, argc - 2, argv + 2, data, sizeof(data));
	if (n < 0) {
		return n;
	}
	RUN(espi_put_memwr32((uint32_t)addr, data, n, &rsp));
}

static int cmd_pc_memrd(const struct shell *sh, size_t argc, char **argv)
{
	unsigned long addr, len;

	ARG_UNUSED(argc);
	if (parse_ul(sh, argv[1], UINT32_MAX, &addr) || parse_ul(sh, argv[2], 4096, &len)) {
		return -EINVAL;
	}
	RUN(espi_put_memrd32((uint32_t)addr, len, &rsp));
}

static int cmd_pc_get(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);
	RUN(espi_get_pc(&rsp));
}

static int cmd_np_get(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);
	RUN(espi_get_np(&rsp));
}

/* ---- virtual wire channel ----------------------------------------------- */

static int cmd_vw_put(const struct shell *sh, size_t argc, char **argv)
{
	uint8_t pairs[32][2];
	uint8_t flat[64];
	int n;

	if ((argc - 1) % 2) {
		shell_error(sh, "usage: espi vw put <idx> <data> [<idx> <data> ...]");
		return -EINVAL;
	}
	n = parse_bytes(sh, argc - 1, argv + 1, flat, sizeof(flat));
	if (n < 0) {
		return n;
	}
	for (int i = 0; i < n / 2; i++) {
		pairs[i][0] = flat[2 * i];
		pairs[i][1] = flat[2 * i + 1];
	}
	RUN(espi_put_vw((const uint8_t(*)[2])pairs, n / 2, &rsp));
}

static int cmd_vw_get(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);
	RUN(espi_get_vw(&rsp));
}

/* ---- OOB channel -------------------------------------------------------- */

static int cmd_oob_put(const struct shell *sh, size_t argc, char **argv)
{
	uint8_t data[ESPI_MAX_PAYLOAD];
	int n = parse_bytes(sh, argc - 1, argv + 1, data, sizeof(data));

	if (n < 0) {
		return n;
	}
	RUN(espi_put_oob(data, n, &rsp));
}

static int cmd_oob_get(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);
	RUN(espi_get_oob(&rsp));
}

/* ---- flash channel ------------------------------------------------------ */

static int cmd_flash_rd(const struct shell *sh, size_t argc, char **argv)
{
	unsigned long addr, len;

	ARG_UNUSED(argc);
	if (parse_ul(sh, argv[1], UINT32_MAX, &addr) || parse_ul(sh, argv[2], 4096, &len)) {
		return -EINVAL;
	}
	RUN(espi_put_flash_np(ESPI_CT_FLASH_READ, (uint32_t)addr, len, NULL, &rsp));
}

static int cmd_flash_wr(const struct shell *sh, size_t argc, char **argv)
{
	uint8_t data[ESPI_MAX_PAYLOAD];
	unsigned long addr;
	int n;

	if (parse_ul(sh, argv[1], UINT32_MAX, &addr)) {
		return -EINVAL;
	}
	n = parse_bytes(sh, argc - 2, argv + 2, data, sizeof(data));
	if (n < 0) {
		return n;
	}
	RUN(espi_put_flash_np(ESPI_CT_FLASH_WRITE, (uint32_t)addr, n, data, &rsp));
}

static int cmd_flash_er(const struct shell *sh, size_t argc, char **argv)
{
	unsigned long addr, len;

	ARG_UNUSED(argc);
	if (parse_ul(sh, argv[1], UINT32_MAX, &addr) || parse_ul(sh, argv[2], 4096, &len)) {
		return -EINVAL;
	}
	RUN(espi_put_flash_np(ESPI_CT_FLASH_ERASE, (uint32_t)addr, len, NULL, &rsp));
}

static int cmd_flash_putc(const struct shell *sh, size_t argc, char **argv)
{
	uint8_t data[ESPI_MAX_PAYLOAD];
	unsigned long tag;
	int n;

	if (parse_ul(sh, argv[1], 15, &tag)) {
		return -EINVAL;
	}
	n = parse_bytes(sh, argc - 2, argv + 2, data, sizeof(data));
	if (n < 0) {
		return n;
	}
	RUN(espi_put_flash_c((uint8_t)tag, data, n, &rsp));
}

static int cmd_flash_getc(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);
	RUN(espi_get_flash_c(&rsp));
}

static int cmd_flash_getnp(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);
	RUN(espi_get_flash_np(&rsp));
}

/* ---- command tree ------------------------------------------------------- */

SHELL_STATIC_SUBCMD_SET_CREATE(sub_pc,
	SHELL_CMD_ARG(iowr, NULL, "PUT_IOWR_SHORT <port> <1|2|4> <data>", cmd_pc_iowr, 4, 0),
	SHELL_CMD_ARG(iord, NULL, "PUT_IORD_SHORT <port> <1|2|4>", cmd_pc_iord, 3, 0),
	SHELL_CMD_ARG(memwr_s, NULL, "PUT_MEMWR32_SHORT <addr> <1|2|4> <data>",
		      cmd_pc_memwr_s, 4, 0),
	SHELL_CMD_ARG(memrd_s, NULL, "PUT_MEMRD32_SHORT <addr> <1|2|4>", cmd_pc_memrd_s, 3, 0),
	SHELL_CMD_ARG(memwr, NULL, "PUT_PC MemWr32 <addr> <b0> [b1 ...]", cmd_pc_memwr, 3,
		      ESPI_MAX_PAYLOAD - 1),
	SHELL_CMD_ARG(memrd, NULL, "PUT_NP MemRd32 <addr> <len>", cmd_pc_memrd, 3, 0),
	SHELL_CMD(get, NULL, "GET_PC (posted / completion)", cmd_pc_get),
	SHELL_CMD(getnp, NULL, "GET_NP (non-posted)", cmd_np_get),
	SHELL_SUBCMD_SET_END
);

SHELL_STATIC_SUBCMD_SET_CREATE(sub_vw,
	SHELL_CMD_ARG(put, NULL, "PUT_VWIRE <idx> <data> [<idx> <data> ...]\n"
		      "data: b[7:4] valid, b[3:0] level", cmd_vw_put, 3, 62),
	SHELL_CMD(get, NULL, "GET_VWIRE", cmd_vw_get),
	SHELL_SUBCMD_SET_END
);

SHELL_STATIC_SUBCMD_SET_CREATE(sub_oob,
	SHELL_CMD_ARG(put, NULL, "PUT_OOB <smbus bytes ...> (dst_addr cmd count data...)",
		      cmd_oob_put, 2, ESPI_MAX_PAYLOAD - 1),
	SHELL_CMD(get, NULL, "GET_OOB", cmd_oob_get),
	SHELL_SUBCMD_SET_END
);

SHELL_STATIC_SUBCMD_SET_CREATE(sub_flash,
	SHELL_CMD_ARG(rd, NULL, "PUT_FLASH_NP read <addr> <len>", cmd_flash_rd, 3, 0),
	SHELL_CMD_ARG(wr, NULL, "PUT_FLASH_NP write <addr> <b0> [b1 ...]", cmd_flash_wr, 3,
		      ESPI_MAX_PAYLOAD - 1),
	SHELL_CMD_ARG(er, NULL, "PUT_FLASH_NP erase <addr> <len>", cmd_flash_er, 3, 0),
	SHELL_CMD_ARG(putc, NULL, "PUT_FLASH_C <tag> [b0 b1 ...] (completion, MAF)",
		      cmd_flash_putc, 2, ESPI_MAX_PAYLOAD),
	SHELL_CMD(getc, NULL, "GET_FLASH_C (completion)", cmd_flash_getc),
	SHELL_CMD(getnp, NULL, "GET_FLASH_NP (target request, MAF)", cmd_flash_getnp),
	SHELL_SUBCMD_SET_END
);

SHELL_STATIC_SUBCMD_SET_CREATE(sub_espi,
	SHELL_CMD_ARG(phy, NULL, "Show / select PHY backend [qmspi|gpio]", cmd_phy, 1, 1),
	SHELL_CMD_ARG(freq, NULL, "Show / set SCLK frequency [hz]", cmd_freq, 1, 1),
	SHELL_CMD_ARG(io, NULL, "Show / set host I/O width [1|2|4]", cmd_io, 1, 1),
	SHELL_CMD_ARG(reset, NULL, "ESPI_RESET# [0|1|pulse]", cmd_reset, 1, 1),
	SHELL_CMD(inband_reset, NULL, "In-band RESET command", cmd_inband_reset),
	SHELL_CMD(alert, NULL, "Read ALERT# pin", cmd_alert),
	SHELL_CMD_ARG(verbose, NULL, "TX/RX hex dump [on|off]", cmd_verbose, 1, 1),
	SHELL_CMD_ARG(fc, NULL, "Flow control check before PUT_* [on|off]", cmd_fc, 1, 1),
	SHELL_CMD_ARG(tag, NULL, "Header tag [0-15]", cmd_tag, 1, 1),
	SHELL_CMD_ARG(init, NULL, "Reset + read caps + enable channels [1|2|4]", cmd_init, 1, 1),
	SHELL_CMD(status, NULL, "GET_STATUS", cmd_status),
	SHELL_CMD_ARG(getcfg, NULL, "GET_CONFIGURATION <offset>", cmd_getcfg, 2, 0),
	SHELL_CMD_ARG(setcfg, NULL, "SET_CONFIGURATION <offset> <value>", cmd_setcfg, 3, 0),
	SHELL_CMD(poll, NULL, "GET_STATUS and fetch all available packets", cmd_poll),
	SHELL_CMD_ARG(raw, NULL, "Raw command [-n: no CRC] <b0> [b1 ...]", cmd_raw, 2,
		      ESPI_CMD_MAX_LEN),
	SHELL_CMD(pc, &sub_pc, "Peripheral channel", NULL),
	SHELL_CMD(vw, &sub_vw, "Virtual wire channel", NULL),
	SHELL_CMD(oob, &sub_oob, "OOB channel", NULL),
	SHELL_CMD(flash, &sub_flash, "Flash access channel", NULL),
	SHELL_SUBCMD_SET_END
);

SHELL_CMD_REGISTER(espi, &sub_espi, "eSPI host emulator (tester)", NULL);
