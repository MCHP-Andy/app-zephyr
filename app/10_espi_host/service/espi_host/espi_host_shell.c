/*
 * eSPI Host emulator - shell interaction layer
 *
 * Parses CLI arguments, packs them into a struct espi_request, calls
 * espi_transfer() and decodes the captured trace (TX/RX hex dump, response
 * code, payload and the 16-bit status word) into human readable form.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/shell/shell.h>

#include <interface/espi.h>
#include <interface/espi_host.h>
#include <interface/espi_phy.h>

/* shell is single threaded: one trace + read buffer for all commands */
static struct espi_rsp rsp;
static uint8_t rdata[CONFIG_ESPI_HOST_RSP_BUF_SIZE];
static bool verbose = true;
static uint8_t cli_tag;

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

	/* completions without data carry no meaningful length */
	if (!flash_req && (p[0] == ESPI_CT_CMPL_NO_DATA ||
			   (p[0] & 0xf9u) == ESPI_CT_CMPL_UNSUCCESS)) {
		shell_print(sh, "  %s (0x%02x) tag=%u", cycle_str(p[0], false), p[0], p[1] >> 4);
	} else {
		shell_print(sh, "  %s (0x%02x) tag=%u len=%u", cycle_str(p[0], flash_req), p[0],
			    p[1] >> 4, (unsigned int)espi_hdr_len(p));
	}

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

/* Run a request with the shell trace / read buffer attached */
static int xfer(struct espi_request *req)
{
	req->tag = cli_tag;
	req->trace = &rsp;
	if (!req->read) {
		req->read = rdata;
		req->read_size = sizeof(rdata);
	}
	return espi_transfer(req);
}

/* Build a request from designated initializers, run it, print the result */
#define RUN(...)                                                                           \
	do {                                                                               \
		struct espi_request _req = { __VA_ARGS__ };                                \
		return report(sh, xfer(&_req));                                            \
	} while (0)

static int cfg_get(uint16_t ofs, uint32_t *val)
{
	uint8_t d[4];
	struct espi_request req = {
		.cmd = ESPI_REQ_GET_CONFIG, .addr = ofs, .read = d, .read_size = sizeof(d),
	};
	int ret = xfer(&req);

	if (!ret && (req.rsp_code != ESPI_RSP_ACCEPT || req.read_len < 4)) {
		return -EIO;
	}
	if (!ret) {
		*val = espi_get_le32(d);
	}
	return ret;
}

static int cfg_set(uint16_t ofs, uint32_t val)
{
	uint8_t d[4];
	struct espi_request req = {
		.cmd = ESPI_REQ_SET_CONFIG, .addr = ofs, .write = d, .len = sizeof(d),
	};
	int ret;

	espi_put_le32(d, val);
	ret = xfer(&req);
	if (!ret && req.rsp_code != ESPI_RSP_ACCEPT) {
		return -EIO;
	}
	return ret;
}

/* ---- link / phy --------------------------------------------------------- */

static int cmd_phy(const struct shell *sh, size_t argc, char **argv)
{
	struct espi_host_info info;

	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	espi_host_get_info(&info);
	shell_print(sh, "phy=%s freq=%u Hz io=x%u", espi_phy_name(), espi_phy_get_freq(),
		    info.io_width);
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
	struct espi_host_info info;
	unsigned long v;

	if (argc > 1) {
		if (parse_ul(sh, argv[1], 4, &v) || espi_host_set_io_width((uint8_t)v)) {
			shell_error(sh, "usage: espi io [1|2|4]");
			return -EINVAL;
		}
		shell_warn(sh, "host side only - target must be set via 'espi setcfg 0x08'");
	}
	espi_host_get_info(&info);
	shell_print(sh, "io=x%u", info.io_width);
	return 0;
}

static int cmd_reset(const struct shell *sh, size_t argc, char **argv)
{
	if (argc > 1) {
		if (!strcmp(argv[1], "pulse")) {
			espi_host_reset(false);
			k_msleep(10);
			espi_host_reset(true);
		} else {
			espi_host_reset(argv[1][0] != '0');
		}
	}
	shell_print(sh, "ESPI_RESET# = %d", espi_phy_reset_get());
	return 0;
}

static int cmd_inband_reset(const struct shell *sh, size_t argc, char **argv)
{
	struct espi_request req = { .cmd = ESPI_REQ_INBAND_RESET };
	int ret;

	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	ret = espi_transfer(&req);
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
	struct espi_host_info info;

	if (argc > 1) {
		espi_host_set_flow_ctrl(!strcmp(argv[1], "on") || argv[1][0] == '1');
	}
	espi_host_get_info(&info);
	shell_print(sh, "flow control=%s", info.flow_ctrl ? "on" : "off");
	return 0;
}

static int cmd_tag(const struct shell *sh, size_t argc, char **argv)
{
	unsigned long v;

	if (argc > 1) {
		if (parse_ul(sh, argv[1], 15, &v)) {
			return -EINVAL;
		}
		cli_tag = (uint8_t)v;
	}
	shell_print(sh, "tag=%u", cli_tag);
	return 0;
}

/* ---- channel independent ------------------------------------------------ */

static int cmd_status(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);
	RUN(.cmd = ESPI_REQ_GET_STATUS);
}

static int cmd_getcfg(const struct shell *sh, size_t argc, char **argv)
{
	unsigned long ofs;

	ARG_UNUSED(argc);
	if (parse_ul(sh, argv[1], 0xffff, &ofs)) {
		return -EINVAL;
	}
	RUN(.cmd = ESPI_REQ_GET_CONFIG, .addr = ofs);
}

static int cmd_setcfg(const struct shell *sh, size_t argc, char **argv)
{
	unsigned long ofs, val;
	uint8_t d[4];

	ARG_UNUSED(argc);
	if (parse_ul(sh, argv[1], 0xffff, &ofs) || parse_ul(sh, argv[2], UINT32_MAX, &val)) {
		return -EINVAL;
	}
	espi_put_le32(d, (uint32_t)val);
	RUN(.cmd = ESPI_REQ_SET_CONFIG, .addr = ofs, .write = d, .len = sizeof(d));
}

static int cmd_raw(const struct shell *sh, size_t argc, char **argv)
{
	uint8_t buf[ESPI_CMD_MAX_LEN];
	uint16_t flags = 0;
	int n;

	argc--;
	argv++;
	if (argc && !strcmp(argv[0], "-n")) {
		flags = ESPI_REQ_F_NO_CRC;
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
	RUN(.cmd = ESPI_REQ_RAW, .write = buf, .len = n, .flags = flags);
}

/* Simple bring-up: release reset, read capabilities, enable channels */
static int cmd_init(const struct shell *sh, size_t argc, char **argv)
{
	static const uint16_t chs[] = { ESPI_CFG_CH0_PC, ESPI_CFG_CH1_VW, ESPI_CFG_CH2_OOB,
					ESPI_CFG_CH3_FLASH };
	static const char *const names[] = { "PC", "VW", "OOB", "FLASH" };
	struct espi_request st = { .cmd = ESPI_REQ_GET_STATUS };
	unsigned long io = 1;
	uint32_t v;
	int ret;

	if (argc > 1 && (parse_ul(sh, argv[1], 4, &io) || io == 0 || io == 3)) {
		shell_error(sh, "usage: espi init [1|2|4]");
		return -EINVAL;
	}

	espi_host_reset(false);
	k_msleep(10);
	espi_host_reset(true);
	k_msleep(50);

	ret = cfg_get(ESPI_CFG_DEVICE_ID, &v);
	if (ret) {
		shell_error(sh, "GET_CONFIGURATION(0x04) failed");
		return report(sh, ret);
	}
	shell_print(sh, "Device ID     = 0x%08x", v);

	ret = cfg_get(ESPI_CFG_GENERAL, &v);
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
			ret = cfg_set(ESPI_CFG_GENERAL, v);
			if (ret) {
				return report(sh, ret);
			}
		}
	}

	for (size_t i = 0; i < ARRAY_SIZE(chs); i++) {
		uint32_t en = ESPI_CFG_CH_EN | ((chs[i] == ESPI_CFG_CH0_PC) ? BIT(2) : 0);

		ret = cfg_get(chs[i], &v);
		if (ret) {
			return report(sh, ret);
		}
		ret = cfg_set(chs[i], v | en);
		if (ret) {
			shell_warn(sh, "%-5s enable failed", names[i]);
			continue;
		}
		for (int t = 0; t < 100; t++) {
			if (!cfg_get(chs[i], &v) && (v & ESPI_CFG_CH_RDY)) {
				break;
			}
			k_msleep(1);
		}
		shell_print(sh, "CH %-5s cfg  = 0x%08x %s", names[i], v,
			    (v & ESPI_CFG_CH_RDY) ? "READY" : "not ready");
	}

	ret = xfer(&st);
	if (!ret) {
		print_status(sh, st.status);
	}
	return ret;
}

/* GET_STATUS and fetch every available packet once */
static int cmd_poll(const struct shell *sh, size_t argc, char **argv)
{
	static const struct {
		uint16_t bit;
		uint8_t cmd;
		const char *name;
	} q[] = {
		{ ESPI_STS_PC_AVAIL, ESPI_REQ_GET_PC, "GET_PC" },
		{ ESPI_STS_NP_AVAIL, ESPI_REQ_GET_NP, "GET_NP" },
		{ ESPI_STS_VWIRE_AVAIL, ESPI_REQ_GET_VWIRE, "GET_VWIRE" },
		{ ESPI_STS_OOB_AVAIL, ESPI_REQ_GET_OOB, "GET_OOB" },
		{ ESPI_STS_FLASH_C_AVAIL, ESPI_REQ_GET_FLASH_C, "GET_FLASH_C" },
		{ ESPI_STS_FLASH_NP_AVAIL, ESPI_REQ_GET_FLASH_NP, "GET_FLASH_NP" },
	};
	struct espi_request st = { .cmd = ESPI_REQ_GET_STATUS };
	int ret;

	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	ret = xfer(&st);
	if (ret) {
		return report(sh, ret);
	}
	print_status(sh, st.status);

	for (size_t i = 0; i < ARRAY_SIZE(q); i++) {
		if (st.status & q[i].bit) {
			struct espi_request req = { .cmd = q[i].cmd };

			shell_print(sh, "--- %s", q[i].name);
			report(sh, xfer(&req));
		}
	}
	return 0;
}

/* ---- peripheral channel ------------------------------------------------- */

/* short write: value -> 1/2/4 little-endian bytes */
static int short_write(const struct shell *sh, uint8_t cmd, char **argv, unsigned long amax)
{
	unsigned long addr, n, data;
	uint8_t d[4];

	if (parse_ul(sh, argv[1], amax, &addr) || parse_ul(sh, argv[2], 4, &n) ||
	    parse_ul(sh, argv[3], UINT32_MAX, &data)) {
		return -EINVAL;
	}
	espi_put_le32(d, (uint32_t)data);
	RUN(.cmd = cmd, .addr = addr, .write = d, .len = n);
}

static int short_read(const struct shell *sh, uint8_t cmd, char **argv, unsigned long amax,
		      const char *what)
{
	unsigned long addr, n;
	uint8_t d[4] = { 0 };
	struct espi_request req = { .cmd = cmd, .read = d, .read_size = sizeof(d) };
	int ret;

	if (parse_ul(sh, argv[1], amax, &addr) || parse_ul(sh, argv[2], 4, &n)) {
		return -EINVAL;
	}
	req.addr = addr;
	req.len = n;
	ret = report(sh, xfer(&req));
	if (!ret && req.rsp_code == ESPI_RSP_ACCEPT && req.read_len == n) {
		shell_print(sh, "%s[0x%0*lx] = 0x%0*x", what, amax > 0xffff ? 8 : 4, addr,
			    (int)(2 * n), espi_get_le32(d));
	}
	return ret;
}

static int cmd_pc_iowr(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	return short_write(sh, ESPI_REQ_IOWR_SHORT, argv, 0xffff);
}

static int cmd_pc_iord(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	return short_read(sh, ESPI_REQ_IORD_SHORT, argv, 0xffff, "IO");
}

static int cmd_pc_memwr_s(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	return short_write(sh, ESPI_REQ_MEMWR32_SHORT, argv, UINT32_MAX);
}

static int cmd_pc_memrd_s(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	return short_read(sh, ESPI_REQ_MEMRD32_SHORT, argv, UINT32_MAX, "MEM");
}

/* <addr> <b0> [b1 ...] -> request with write payload */
static int addr_bytes(const struct shell *sh, uint8_t cmd, size_t argc, char **argv)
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
	RUN(.cmd = cmd, .addr = addr, .write = data, .len = n);
}

/* <addr> <len> -> request without payload */
static int addr_len(const struct shell *sh, uint8_t cmd, char **argv)
{
	unsigned long addr, len;

	if (parse_ul(sh, argv[1], UINT32_MAX, &addr) || parse_ul(sh, argv[2], 4096, &len)) {
		return -EINVAL;
	}
	RUN(.cmd = cmd, .addr = addr, .len = len);
}

static int cmd_pc_memwr(const struct shell *sh, size_t argc, char **argv)
{
	return addr_bytes(sh, ESPI_REQ_MEMWR32, argc, argv);
}

static int cmd_pc_memrd(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	return addr_len(sh, ESPI_REQ_MEMRD32, argv);
}

static int cmd_pc_get(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);
	RUN(.cmd = ESPI_REQ_GET_PC);
}

static int cmd_np_get(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);
	RUN(.cmd = ESPI_REQ_GET_NP);
}

/* ---- virtual wire channel ----------------------------------------------- */

static int cmd_vw_put(const struct shell *sh, size_t argc, char **argv)
{
	uint8_t pairs[ESPI_MAX_PAYLOAD];
	int n;

	if ((argc - 1) % 2) {
		shell_error(sh, "usage: espi vw put <idx> <data> [<idx> <data> ...]");
		return -EINVAL;
	}
	n = parse_bytes(sh, argc - 1, argv + 1, pairs, sizeof(pairs));
	if (n < 0) {
		return n;
	}
	RUN(.cmd = ESPI_REQ_PUT_VWIRE, .write = pairs, .len = n);
}

static int cmd_vw_get(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);
	RUN(.cmd = ESPI_REQ_GET_VWIRE);
}

/* ---- OOB channel -------------------------------------------------------- */

static int cmd_oob_put(const struct shell *sh, size_t argc, char **argv)
{
	uint8_t data[ESPI_MAX_PAYLOAD];
	int n = parse_bytes(sh, argc - 1, argv + 1, data, sizeof(data));

	if (n < 0) {
		return n;
	}
	RUN(.cmd = ESPI_REQ_PUT_OOB, .write = data, .len = n);
}

static int cmd_oob_get(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);
	RUN(.cmd = ESPI_REQ_GET_OOB);
}

/* ---- flash channel ------------------------------------------------------ */

static int cmd_flash_rd(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	return addr_len(sh, ESPI_REQ_FLASH_READ, argv);
}

static int cmd_flash_wr(const struct shell *sh, size_t argc, char **argv)
{
	return addr_bytes(sh, ESPI_REQ_FLASH_WRITE, argc, argv);
}

static int cmd_flash_er(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	return addr_len(sh, ESPI_REQ_FLASH_ERASE, argv);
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

	/* completion carries the tag of the target's request, not cli_tag */
	struct espi_request req = {
		.cmd = ESPI_REQ_PUT_FLASH_C, .write = n ? data : NULL, .len = n,
	};

	req.trace = &rsp;
	req.read = rdata;
	req.read_size = sizeof(rdata);
	req.tag = (uint8_t)tag;
	return report(sh, espi_transfer(&req));
}

static int cmd_flash_getc(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);
	RUN(.cmd = ESPI_REQ_GET_FLASH_C);
}

static int cmd_flash_getnp(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);
	RUN(.cmd = ESPI_REQ_GET_FLASH_NP);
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
	SHELL_CMD(phy, NULL, "Show PHY driver (Kconfig), SCLK and I/O width", cmd_phy),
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
