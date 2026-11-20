/*
 * eSPI Host emulator - common eSPI protocol definitions
 * (Intel eSPI Base Specification rev 1.0)
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef APP_ESPI_HOST_H_
#define APP_ESPI_HOST_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/sys/crc.h>
#include <zephyr/sys/util.h>

/* ---- Command opcodes ---------------------------------------------------- */
#define ESPI_OP_PUT_PC            0x00u
#define ESPI_OP_GET_PC            0x01u
#define ESPI_OP_PUT_NP            0x02u
#define ESPI_OP_GET_NP            0x03u
#define ESPI_OP_PUT_VWIRE         0x04u
#define ESPI_OP_GET_VWIRE         0x05u
#define ESPI_OP_PUT_OOB           0x06u
#define ESPI_OP_GET_OOB           0x07u
#define ESPI_OP_PUT_FLASH_C       0x08u
#define ESPI_OP_GET_FLASH_NP      0x09u
#define ESPI_OP_PUT_FLASH_NP      0x0au
#define ESPI_OP_GET_FLASH_C       0x0bu
#define ESPI_OP_GET_CONFIGURATION 0x21u
#define ESPI_OP_SET_CONFIGURATION 0x22u
#define ESPI_OP_GET_STATUS        0x25u
#define ESPI_OP_PUT_IORD_SHORT(n) (0x40u | ((n) - 1u)) /* n = 1, 2, 4 */
#define ESPI_OP_PUT_IOWR_SHORT(n) (0x44u | ((n) - 1u))
#define ESPI_OP_PUT_MEMRD32_SHORT(n) (0x48u | ((n) - 1u))
#define ESPI_OP_PUT_MEMWR32_SHORT(n) (0x4cu | ((n) - 1u))
#define ESPI_OP_RESET             0xffu

#define ESPI_OP_IS_SHORT(op)      (((op) & 0xf0u) == 0x40u)
#define ESPI_OP_SHORT_IS_READ(op) (((op) & 0x04u) == 0u)
#define ESPI_OP_SHORT_LEN(op)     (((op) & 0x03u) + 1u) /* 1, 2, 4 (3 = rsvd) */
#define ESPI_OP_SHORT_IS_IO(op)   (((op) & 0x08u) == 0u)

/* ---- Response byte ------------------------------------------------------ */
#define ESPI_RSP_CODE_MSK         0x0fu
#define ESPI_RSP_DEFER            0x01u
#define ESPI_RSP_NON_FATAL_ERROR  0x02u
#define ESPI_RSP_FATAL_ERROR      0x03u
#define ESPI_RSP_ACCEPT           0x08u
#define ESPI_RSP_WAIT_STATE       0x0fu /* whole byte == 0x0F */
#define ESPI_RSP_NO_RESPONSE      0xffu /* whole byte == 0xFF */

#define ESPI_RSP_MOD_POS          6
#define ESPI_RSP_MOD_NONE         0u
#define ESPI_RSP_MOD_PC           1u /* Peripheral posted/completion appended */
#define ESPI_RSP_MOD_VW           2u /* Virtual wire appended */
#define ESPI_RSP_MOD_FC           3u /* Flash completion appended */

/* ---- 16-bit Status ------------------------------------------------------ */
#define ESPI_STS_PC_FREE          BIT(0)
#define ESPI_STS_NP_FREE          BIT(1)
#define ESPI_STS_VWIRE_FREE       BIT(2)
#define ESPI_STS_OOB_FREE         BIT(3)
#define ESPI_STS_PC_AVAIL         BIT(4)
#define ESPI_STS_NP_AVAIL         BIT(5)
#define ESPI_STS_VWIRE_AVAIL      BIT(6)
#define ESPI_STS_OOB_AVAIL        BIT(7)
#define ESPI_STS_FLASH_C_FREE     BIT(8)
#define ESPI_STS_FLASH_NP_FREE    BIT(9)
#define ESPI_STS_FLASH_C_AVAIL    BIT(12)
#define ESPI_STS_FLASH_NP_AVAIL   BIT(13)

/* ---- Capabilities & configuration register offsets ---------------------- */
#define ESPI_CFG_DEVICE_ID        0x0004u
#define ESPI_CFG_GENERAL          0x0008u
#define ESPI_CFG_CH0_PC           0x0010u
#define ESPI_CFG_CH1_VW           0x0020u
#define ESPI_CFG_CH2_OOB          0x0030u
#define ESPI_CFG_CH3_FLASH        0x0040u

/* Channel N capabilities: b[0] = channel enable, b[1] = channel ready */
#define ESPI_CFG_CH_EN            BIT(0)
#define ESPI_CFG_CH_RDY           BIT(1)

/* General capabilities & configuration (offset 0x08) */
#define ESPI_GEN_IO_MODE_SEL_POS  26 /* b[27:26] 00=x1 01=x2 10=x4 */
#define ESPI_GEN_IO_MODE_SEL_MSK  (0x3u << ESPI_GEN_IO_MODE_SEL_POS)
#define ESPI_GEN_IO_MODE_SUP_POS  24 /* b[25:24] 00=x1 01=x1/x2 10=x1/x4 11=all */
#define ESPI_GEN_OP_FREQ_SEL_POS  20 /* b[22:20] */
#define ESPI_GEN_ALERT_MODE       BIT(28) /* 0 = IO[1], 1 = ALERT# pin */
#define ESPI_GEN_CRC_CHECK_EN     BIT(31)

/* ---- Cycle types ------------------------------------------------------- */
#define ESPI_CT_MEM_RD32          0x00u
#define ESPI_CT_MEM_WR32          0x01u
#define ESPI_CT_MEM_RD64          0x02u
#define ESPI_CT_MEM_WR64          0x03u
#define ESPI_CT_MSG               0x10u /* 0b0001_xxx0, r[2:0] in b[3:1] */
#define ESPI_CT_MSG_DATA          0x11u /* 0b0001_xxx1 */
#define ESPI_CT_CMPL_NO_DATA      0x06u
#define ESPI_CT_CMPL_DATA         0x09u /* 0b0000_1xx1 (xx = first/middle/last) */
#define ESPI_CT_CMPL_UNSUCCESS    0x08u /* 0b0000_1xx0 */
#define ESPI_CT_OOB_SMBUS         0x21u
#define ESPI_CT_FLASH_READ        0x00u
#define ESPI_CT_FLASH_WRITE       0x01u
#define ESPI_CT_FLASH_ERASE       0x02u

/* 12-bit length field, 0 means 4096 */
static inline size_t espi_hdr_len(const uint8_t *hdr)
{
	size_t len = ((size_t)(hdr[1] & 0x0fu) << 8) | hdr[2];

	return len ? len : 4096u;
}

static inline void espi_hdr_set(uint8_t *hdr, uint8_t cycle, uint8_t tag, size_t len)
{
	len &= 0xfffu; /* 4096 -> 0 */
	hdr[0] = cycle;
	hdr[1] = (uint8_t)(((tag & 0x0fu) << 4) | ((len >> 8) & 0x0fu));
	hdr[2] = (uint8_t)(len & 0xffu);
}

/* eSPI CRC-8: poly x^8 + x^2 + x + 1 (0x07), init 0, not reflected */
static inline uint8_t espi_crc8(const uint8_t *buf, size_t len)
{
	return crc8(buf, len, 0x07u, 0x00u, false);
}

static inline void espi_put_le32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
	p[2] = (uint8_t)(v >> 16);
	p[3] = (uint8_t)(v >> 24);
}

static inline uint32_t espi_get_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
	       ((uint32_t)p[3] << 24);
}

/* addresses in eSPI headers are big-endian */
static inline void espi_put_be32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 24);
	p[1] = (uint8_t)(v >> 16);
	p[2] = (uint8_t)(v >> 8);
	p[3] = (uint8_t)v;
}

#endif /* APP_ESPI_HOST_H_ */
