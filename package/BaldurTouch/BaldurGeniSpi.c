/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Qualcomm GENI QUPv3 polled FIFO SPI master driver for BALDUR (SM8850P). */
#include "BaldurGeniSpi.h"

#define GENI_M_CMD_ACTIVE          (1u << 0)
#define GENI_SER_CLK_EN            (1u << 0)
#define GENI_CLK_DIV_SHIFT         4u
#define GENI_CLK_DIV_MAX           0xfffu
#define GENI_FIFO_IF_DISABLE       (1u << 0)
#define GENI_FW_PROTO_SPI          1u

#define GENI_SPI_CPHA_BIT          (1u << 0)
#define GENI_SPI_CPOL_BIT          (1u << 2)
#define GENI_SPI_MIN_WORD_LEN      4u

#define GENI_M_OPCODE_SHIFT        27u
#define GENI_M_CMD_DONE            (1u << 0)
#define GENI_M_CMD_OVERRUN         (1u << 1)
#define GENI_M_ILLEGAL_CMD         (1u << 2)
#define GENI_M_CMD_FAILURE         (1u << 3)
#define GENI_M_CMD_CANCEL          (1u << 4)
#define GENI_M_CMD_ABORT           (1u << 5)
#define GENI_M_RX_FIFO_WR_ERR      (1u << 22)
#define GENI_M_RX_FIFO_RD_ERR      (1u << 23)
#define GENI_M_TX_FIFO_WR_ERR      (1u << 24)
#define GENI_M_TX_FIFO_RD_ERR      (1u << 25)
#define GENI_M_RX_FIFO_WATERMARK   (1u << 26)
#define GENI_M_RX_FIFO_LAST        (1u << 27)
#define GENI_M_TX_FIFO_WATERMARK   (1u << 30)

#define GENI_M_ERR_MASK            (GENI_M_CMD_OVERRUN | GENI_M_ILLEGAL_CMD | GENI_M_CMD_FAILURE | \
                                    GENI_M_RX_FIFO_WR_ERR | GENI_M_RX_FIFO_RD_ERR | \
                                    GENI_M_TX_FIFO_WR_ERR | GENI_M_TX_FIFO_RD_ERR)
#define GENI_M_COMMON_EN           (0x7eu | (1u << 22) | (1u << 23) | (1u << 24) | (1u << 25) | \
                                    (1u << 28) | (1u << 29))

#define GENI_M_CMD_ABORT_BIT       (1u << 1)
#define GENI_M_CMD_CANCEL_BIT      (1u << 2)

#define GENI_TX_FIFO_WC_MASK       0x0fffffffu
#define GENI_RX_FIFO_WC_MASK       0x01ffffffu

/* Four 8-bit words per 32-bit FIFO word, LSB byte first (byte 0 in bits 7:0). */
#define GENI_PACK8_CFG0            0x0004380eu
#define GENI_PACK8_CFG1            0x000c3e0eu

static uint32_t se_rd(const struct baldur_geni_spi *spi, uint32_t reg)
{
    return spi->se.rd(spi->se.ctx, reg);
}

static void se_wr(const struct baldur_geni_spi *spi, uint32_t reg, uint32_t val)
{
    spi->se.wr(spi->se.ctx, reg, val);
}

static void se_delay_us(const struct baldur_geni_spi *spi, unsigned us)
{
    if (spi->se.delay_us) {
        spi->se.delay_us(spi->se.ctx, us);
    }
}

static int wait_cmd_idle(const struct baldur_geni_spi *spi, uint32_t limit)
{
    uint32_t i;
    for (i = 0; i < limit; ++i) {
        if ((se_rd(spi, BALDUR_SE_GENI_STATUS) & GENI_M_CMD_ACTIVE) == 0u) {
            return 0;
        }
        se_delay_us(spi, 1u);
    }
    return -1;
}

static void abort_cmd(const struct baldur_geni_spi *spi)
{
    uint32_t i;
    se_wr(spi, BALDUR_SE_GENI_M_CMD_CTRL_REG, GENI_M_CMD_CANCEL_BIT);
    for (i = 0; i < 500u; ++i) {
        if ((se_rd(spi, BALDUR_SE_GENI_M_IRQ_STATUS) & GENI_M_CMD_CANCEL) != 0u ||
            (se_rd(spi, BALDUR_SE_GENI_STATUS) & GENI_M_CMD_ACTIVE) == 0u) {
            break;
        }
        se_delay_us(spi, 2u);
    }
    if ((se_rd(spi, BALDUR_SE_GENI_STATUS) & GENI_M_CMD_ACTIVE) != 0u) {
        se_wr(spi, BALDUR_SE_GENI_M_CMD_CTRL_REG, GENI_M_CMD_ABORT_BIT);
        for (i = 0; i < 500u; ++i) {
            if ((se_rd(spi, BALDUR_SE_GENI_M_IRQ_STATUS) & GENI_M_CMD_ABORT) != 0u ||
                (se_rd(spi, BALDUR_SE_GENI_STATUS) & GENI_M_CMD_ACTIVE) == 0u) {
                break;
            }
            se_delay_us(spi, 2u);
        }
    }
    se_wr(spi, BALDUR_SE_GENI_M_IRQ_CLEAR, 0xffffffffu);
    se_wr(spi, BALDUR_SE_GENI_S_IRQ_CLEAR, 0xffffffffu);
}

static uint32_t pack_tx_word(const uint8_t *tx, size_t off, size_t len)
{
    uint32_t w = 0u;
    size_t i;
    if (!tx) {
        return 0xffffffffu;
    }
    for (i = 0; i < 4u && (off + i) < len; ++i) {
        w |= ((uint32_t)tx[off + i]) << (8u * i);
    }
    return w;
}

static void unpack_rx_word(uint32_t w, uint8_t *rx, size_t off, size_t len)
{
    size_t i;
    for (i = 0; i < 4u && (off + i) < len; ++i) {
        rx[off + i] = (uint8_t)(w >> (8u * i));
    }
}

int baldur_geni_spi_init(struct baldur_geni_spi *spi)
{
    uint32_t hw0;
    uint32_t hw1;
    uint32_t qup_ver = 0u;
    uint32_t depth_mask;
    uint32_t cgc;

    if (!spi || !spi->se.rd || !spi->se.wr) {
        return -22;
    }
    if (!spi->poll_limit) {
        spi->poll_limit = 500000u;
    }

    spi->info.fw_revision = se_rd(spi, BALDUR_GENI_FW_REVISION_RO);
    spi->info.protocol = (uint8_t)((spi->info.fw_revision >> 8) & 0xffu);
    spi->info.fifo_disabled = (uint8_t)(se_rd(spi, BALDUR_GENI_IF_DISABLE_RO) & GENI_FIFO_IF_DISABLE);
    if (spi->wrapper.rd) {
        qup_ver = spi->wrapper.rd(spi->wrapper.ctx, BALDUR_QUP_HW_VER_REG);
    }
    spi->info.qup_hw_version = qup_ver;

    if (spi->info.protocol != GENI_FW_PROTO_SPI) {
        return -19;
    }
    if (spi->info.fifo_disabled && !spi->allow_fifo_disabled) {
        return -95;
    }

    hw0 = se_rd(spi, BALDUR_SE_HW_PARAM_0);
    hw1 = se_rd(spi, BALDUR_SE_HW_PARAM_1);
    {
        const uint32_t maj = qup_ver >> 28;
        const uint32_t min = (qup_ver >> 16) & 0xfffu;
        const int wide = (maj > 3u) || (maj == 3u && min >= 10u);
        depth_mask = wide ? 0xffu : 0x3fu;
    }
    spi->info.tx_fifo_depth = (hw0 >> 16) & depth_mask;
    spi->info.rx_fifo_depth = (hw1 >> 16) & depth_mask;
    spi->info.fifo_width_bits = (hw0 >> 24) & 0x3fu;
    if (!spi->info.tx_fifo_depth) {
        spi->info.tx_fifo_depth = 16u;
    }
    if (!spi->info.rx_fifo_depth) {
        spi->info.rx_fifo_depth = 16u;
    }

    if (wait_cmd_idle(spi, 10000u) != 0) {
        abort_cmd(spi);
    }

    se_wr(spi, BALDUR_SE_GSI_EVENT_EN, 0u);
    se_wr(spi, BALDUR_SE_IRQ_EN, 0u);
    se_wr(spi, BALDUR_SE_GENI_M_IRQ_CLEAR, 0xffffffffu);
    se_wr(spi, BALDUR_SE_GENI_S_IRQ_CLEAR, 0xffffffffu);

    cgc = se_rd(spi, BALDUR_GENI_CGC_CTRL);
    se_wr(spi, BALDUR_GENI_CGC_CTRL, cgc | 0x7fu);
    se_wr(spi, BALDUR_SE_DMA_GENERAL_CFG, se_rd(spi, BALDUR_SE_DMA_GENERAL_CFG) | 0xfu);
    se_wr(spi, BALDUR_GENI_OUTPUT_CTRL, 0x7fu);
    se_wr(spi, BALDUR_GENI_FORCE_DEFAULT_REG, 1u);

    /* Polled FIFO mode: enable status bits in M_IRQ_EN, keep SE_IRQ_EN at 0. */
    se_wr(spi, BALDUR_SE_GENI_DMA_MODE_EN, 0u);
    se_wr(spi, BALDUR_SE_GENI_S_IRQ_EN, 0u);
    se_wr(spi, BALDUR_SE_GENI_M_IRQ_EN,
          GENI_M_COMMON_EN | GENI_M_CMD_DONE | GENI_M_RX_FIFO_WATERMARK |
          GENI_M_RX_FIFO_LAST | GENI_M_TX_FIFO_WATERMARK);

    /* 8-bit words, 4 bytes per FIFO word, LSB byte first. */
    se_wr(spi, BALDUR_SE_GENI_TX_PACKING_CFG0, GENI_PACK8_CFG0);
    se_wr(spi, BALDUR_SE_GENI_TX_PACKING_CFG1, GENI_PACK8_CFG1);
    se_wr(spi, BALDUR_SE_GENI_RX_PACKING_CFG0, GENI_PACK8_CFG0);
    se_wr(spi, BALDUR_SE_GENI_RX_PACKING_CFG1, GENI_PACK8_CFG1);
    se_wr(spi, BALDUR_SE_GENI_BYTE_GRAN, 0u);
    se_wr(spi, BALDUR_SE_GENI_TX_WATERMARK_REG, 1u);
    se_wr(spi, BALDUR_SE_GENI_RX_WATERMARK_REG, 1u);
    se_wr(spi, BALDUR_SE_GENI_RX_RFR_WM_REG,
          spi->info.rx_fifo_depth > 2u ? (spi->info.rx_fifo_depth - 2u) : 1u);

    se_wr(spi, BALDUR_SE_SPI_LOOPBACK, 0u);
    se_wr(spi, BALDUR_SE_SPI_WORD_LEN, 8u - GENI_SPI_MIN_WORD_LEN);
    se_wr(spi, BALDUR_SE_SPI_PRE_POST_CMD_DLY, 0u);
    se_wr(spi, BALDUR_SE_SPI_DELAY_COUNTERS, 0u);
    return 0;
}

int baldur_geni_spi_setup(struct baldur_geni_spi *spi, uint8_t mode, uint8_t cs)
{
    if (!spi || !spi->se.wr || cs > 3u) {
        return -22;
    }
    spi->cpha = (uint8_t)(mode & 1u);
    spi->cpol = (uint8_t)((mode >> 1) & 1u);
    spi->cs_index = cs;

    se_wr(spi, BALDUR_SE_SPI_CPHA, spi->cpha ? GENI_SPI_CPHA_BIT : 0u);
    se_wr(spi, BALDUR_SE_SPI_CPOL, spi->cpol ? GENI_SPI_CPOL_BIT : 0u);
    se_wr(spi, BALDUR_SE_SPI_DEMUX_OUTPUT_INV, 0u);
    se_wr(spi, BALDUR_SE_SPI_DEMUX_SEL, (uint32_t)cs & 3u);
    se_wr(spi, BALDUR_SE_SPI_TRANS_CFG, 0u);
    se_wr(spi, BALDUR_SE_SPI_WORD_LEN, 8u - GENI_SPI_MIN_WORD_LEN);
    return 0;
}

int baldur_geni_spi_set_clock(struct baldur_geni_spi *spi, uint32_t target_hz,
                              uint32_t se_clk_hz, uint32_t clk_sel)
{
    uint32_t div;
    if (!spi || !spi->se.wr || !target_hz || !se_clk_hz) {
        return -22;
    }
    div = (se_clk_hz + target_hz - 1u) / target_hz;
    if (div < 1u) {
        div = 1u;
    }
    if (div > GENI_CLK_DIV_MAX) {
        div = GENI_CLK_DIV_MAX;
    }
    se_wr(spi, BALDUR_SE_GENI_CLK_SEL, clk_sel & 7u);
    se_wr(spi, BALDUR_GENI_SER_M_CLK_CFG, GENI_SER_CLK_EN | (div << GENI_CLK_DIV_SHIFT));
    spi->cur_speed_hz = se_clk_hz / div;
    return 0;
}

int baldur_geni_spi_transfer(struct baldur_geni_spi *spi, const uint8_t *tx,
                             uint8_t *rx, size_t len, uint32_t flags)
{
    size_t tx_off = 0u;
    size_t rx_off = 0u;
    uint32_t cmd_op;
    uint32_t cmd_param = 0u;
    uint32_t poll;
    const uint32_t limit = (spi && spi->poll_limit) ? spi->poll_limit : 500000u;

    if (!spi || !spi->se.rd || !spi->se.wr || (!tx && !rx) || !len || len > 0x00ffffffu) {
        return -22;
    }
    if (wait_cmd_idle(spi, 10000u) != 0) {
        abort_cmd(spi);
        if (wait_cmd_idle(spi, 1000u) != 0) {
            return -16;
        }
    }

    se_wr(spi, BALDUR_SE_GENI_M_IRQ_CLEAR, 0xffffffffu);
    se_wr(spi, BALDUR_SE_GENI_S_IRQ_CLEAR, 0xffffffffu);
    se_wr(spi, BALDUR_SE_SPI_TRANS_CFG, 0u);
    se_wr(spi, BALDUR_SE_SPI_WORD_LEN, 8u - GENI_SPI_MIN_WORD_LEN);

    if (flags & BALDUR_SPI_XFER_HOLD_CS) {
        cmd_param |= BALDUR_SPI_CMD_FRAGMENTATION;
    }

    if (tx && rx) {
        cmd_op = BALDUR_SPI_TX_AND_RX;
        se_wr(spi, BALDUR_SE_SPI_TX_TRANS_LEN, (uint32_t)len);
        se_wr(spi, BALDUR_SE_SPI_RX_TRANS_LEN, (uint32_t)len);
    } else if (tx) {
        cmd_op = BALDUR_SPI_TX_ONLY;
        se_wr(spi, BALDUR_SE_SPI_TX_TRANS_LEN, (uint32_t)len);
        se_wr(spi, BALDUR_SE_SPI_RX_TRANS_LEN, 0u);
    } else {
        cmd_op = BALDUR_SPI_RX_ONLY;
        se_wr(spi, BALDUR_SE_SPI_TX_TRANS_LEN, 0u);
        se_wr(spi, BALDUR_SE_SPI_RX_TRANS_LEN, (uint32_t)len);
        tx_off = len;
    }

    se_wr(spi, BALDUR_SE_GENI_M_CMD0, (cmd_op << GENI_M_OPCODE_SHIFT) | cmd_param);

    for (poll = 0; poll < limit; ++poll) {
        uint32_t irq;
        int made_progress = 0;

        while (tx_off < len) {
            const uint32_t used = se_rd(spi, BALDUR_SE_GENI_TX_FIFO_STATUS) & GENI_TX_FIFO_WC_MASK;
            if (used >= spi->info.tx_fifo_depth) {
                break;
            }
            se_wr(spi, BALDUR_SE_GENI_TX_FIFOn, pack_tx_word(tx, tx_off, len));
            tx_off += (len - tx_off > 4u) ? 4u : (len - tx_off);
            made_progress = 1;
        }

        if (rx && rx_off < len) {
            uint32_t words = se_rd(spi, BALDUR_SE_GENI_RX_FIFO_STATUS) & GENI_RX_FIFO_WC_MASK;
            while (words > 0u && rx_off < len) {
                const uint32_t w = se_rd(spi, BALDUR_SE_GENI_RX_FIFOn);
                unpack_rx_word(w, rx, rx_off, len);
                rx_off += (len - rx_off > 4u) ? 4u : (len - rx_off);
                --words;
                made_progress = 1;
            }
        }

        irq = se_rd(spi, BALDUR_SE_GENI_M_IRQ_STATUS);
        if (irq & GENI_M_ERR_MASK) {
            se_wr(spi, BALDUR_SE_GENI_M_IRQ_CLEAR, irq);
            abort_cmd(spi);
            return -5;
        }
        if ((irq & GENI_M_CMD_DONE) != 0u) {
            if (rx && rx_off < len) {
                uint32_t words = se_rd(spi, BALDUR_SE_GENI_RX_FIFO_STATUS) & GENI_RX_FIFO_WC_MASK;
                while (words > 0u && rx_off < len) {
                    const uint32_t w = se_rd(spi, BALDUR_SE_GENI_RX_FIFOn);
                    unpack_rx_word(w, rx, rx_off, len);
                    rx_off += (len - rx_off > 4u) ? 4u : (len - rx_off);
                    --words;
                }
            }
            se_wr(spi, BALDUR_SE_GENI_M_IRQ_CLEAR, irq);
            if (tx_off == len && (!rx || rx_off == len)) {
                return 0;
            }
            return -5;
        }
        if (!made_progress) {
            se_delay_us(spi, 1u);
        }
    }

    abort_cmd(spi);
    return -110;
}
