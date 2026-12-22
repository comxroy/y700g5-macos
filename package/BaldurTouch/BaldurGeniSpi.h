/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Qualcomm GENI QUPv3 polled FIFO SPI master driver for BALDUR (SM8850P). */
#ifndef BALDUR_GENI_SPI_H
#define BALDUR_GENI_SPI_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* QUPv3 wrapper register offsets */
#define BALDUR_QUP_HW_VER_REG             0x0004u

/* GENI serial engine common register offsets */
#define BALDUR_GENI_INIT_CFG_REV_RO       0x0000u
#define BALDUR_GENI_FORCE_DEFAULT_REG     0x0020u
#define BALDUR_GENI_OUTPUT_CTRL           0x0024u
#define BALDUR_GENI_CGC_CTRL              0x0028u
#define BALDUR_SE_GENI_STATUS             0x0040u
#define BALDUR_GENI_SER_M_CLK_CFG         0x0048u
#define BALDUR_GENI_IF_DISABLE_RO         0x0064u
#define BALDUR_GENI_FW_REVISION_RO        0x0068u
#define BALDUR_SE_GENI_CLK_SEL            0x007cu

/* GENI SPI specific register offsets */
#define BALDUR_SE_SPI_CPHA                0x0224u
#define BALDUR_SE_SPI_LOOPBACK            0x022cu
#define BALDUR_SE_SPI_CPOL                0x0230u
#define BALDUR_SE_SPI_DEMUX_OUTPUT_INV    0x024cu
#define BALDUR_SE_SPI_DEMUX_SEL           0x0250u
#define BALDUR_SE_GENI_BYTE_GRAN          0x0254u
#define BALDUR_SE_GENI_DMA_MODE_EN        0x0258u
#define BALDUR_SE_SPI_TRANS_CFG           0x025cu
#define BALDUR_SE_GENI_TX_PACKING_CFG0    0x0260u
#define BALDUR_SE_GENI_TX_PACKING_CFG1    0x0264u
#define BALDUR_SE_SPI_WORD_LEN            0x0268u
#define BALDUR_SE_SPI_TX_TRANS_LEN        0x026cu
#define BALDUR_SE_SPI_RX_TRANS_LEN        0x0270u
#define BALDUR_SE_SPI_PRE_POST_CMD_DLY    0x0274u
#define BALDUR_SE_SPI_DELAY_COUNTERS      0x0278u
#define BALDUR_SE_GENI_RX_PACKING_CFG0    0x0284u
#define BALDUR_SE_GENI_RX_PACKING_CFG1    0x0288u

/* GENI command, IRQ, and FIFO register offsets */
#define BALDUR_SE_GENI_M_CMD0             0x0600u
#define BALDUR_SE_GENI_M_CMD_CTRL_REG     0x0604u
#define BALDUR_SE_GENI_M_IRQ_STATUS       0x0610u
#define BALDUR_SE_GENI_M_IRQ_EN           0x0614u
#define BALDUR_SE_GENI_M_IRQ_CLEAR        0x0618u
#define BALDUR_SE_GENI_S_IRQ_EN           0x0644u
#define BALDUR_SE_GENI_S_IRQ_CLEAR        0x0648u
#define BALDUR_SE_GENI_TX_FIFOn           0x0700u
#define BALDUR_SE_GENI_RX_FIFOn           0x0780u
#define BALDUR_SE_GENI_TX_FIFO_STATUS     0x0800u
#define BALDUR_SE_GENI_RX_FIFO_STATUS     0x0804u
#define BALDUR_SE_GENI_TX_WATERMARK_REG   0x080cu
#define BALDUR_SE_GENI_RX_WATERMARK_REG   0x0810u
#define BALDUR_SE_GENI_RX_RFR_WM_REG      0x0814u
#define BALDUR_SE_GSI_EVENT_EN            0x0e18u
#define BALDUR_SE_IRQ_EN                  0x0e1cu
#define BALDUR_SE_HW_PARAM_0              0x0e24u
#define BALDUR_SE_HW_PARAM_1              0x0e28u
#define BALDUR_SE_DMA_GENERAL_CFG         0x0e30u

/* GENI SPI master command opcodes & parameter bits */
#define BALDUR_SPI_TX_ONLY                1u
#define BALDUR_SPI_RX_ONLY                2u
#define BALDUR_SPI_TX_AND_RX              3u
#define BALDUR_SPI_CS_ASSERT              7u
#define BALDUR_SPI_CS_DEASSERT            8u

#define BALDUR_SPI_CMD_FRAGMENTATION      (1u << 2)
#define BALDUR_SPI_XFER_HOLD_CS           (1u << 0)

struct baldur_geni_io {
    void *ctx;
    uint32_t (*rd)(void *ctx, uint32_t reg);
    void (*wr)(void *ctx, uint32_t reg, uint32_t val);
    void (*delay_us)(void *ctx, unsigned us);
};

struct baldur_geni_info {
    uint32_t fw_revision;
    uint32_t qup_hw_version;
    uint8_t protocol;
    uint8_t fifo_disabled;
    uint32_t tx_fifo_depth;
    uint32_t rx_fifo_depth;
    uint32_t fifo_width_bits;
};

struct baldur_geni_spi {
    struct baldur_geni_io se;
    struct baldur_geni_io wrapper;
    struct baldur_geni_info info;
    uint32_t cur_speed_hz;
    uint32_t poll_limit;
    uint8_t allow_fifo_disabled;
    uint8_t cs_index;
    uint8_t cpol;
    uint8_t cpha;
};

int baldur_geni_spi_init(struct baldur_geni_spi *spi);
int baldur_geni_spi_setup(struct baldur_geni_spi *spi, uint8_t mode, uint8_t cs);
int baldur_geni_spi_set_clock(struct baldur_geni_spi *spi, uint32_t target_hz,
                              uint32_t se_clk_hz, uint32_t clk_sel);
int baldur_geni_spi_transfer(struct baldur_geni_spi *spi, const uint8_t *tx,
                             uint8_t *rx, size_t len, uint32_t flags);

#ifdef __cplusplus
}
#endif

#endif /* BALDUR_GENI_SPI_H */
