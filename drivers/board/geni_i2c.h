/*
 * I2C through a serial engine (Qualcomm's GENI) in its FIFO mode: the phone's touch bus (qupv3_se7, the engine at
 * 0xa84000), as the STM FTS driver uses it (board/stm_fts.c). The engine's own I2C master drives the two lines, so
 * the pins are never touched by hand and the TLMM block is not written.
 *
 * The file that includes this one has defined first: `se', where the engine is mapped; rd(), wr(), sleep_us()
 * and say() (board/log.h). Register layout: Linux drivers/i2c/busses/i2c-qcom-geni.c and include/linux/qcom-geni-se.h
 * (Debian linux 6.1.8-1, read in this session). The I2C protocol value (3) is GENI_SE_I2C in the enum of
 * qcom-geni-se.h; the rate table for 100 kHz is geni_i2c_clk_map's entry for KHZ(100) (clk_div 7, high 10,
 * low 11, cycle 26 at the 19.2 MHz source).
 *
 * An engine whose FIFO interface is disabled (GENI_IF_DISABLE_RO bit 0: the firmware gave it to the GSI) is
 * driven through GPI DMA instead (board/gpi.c): geni_i2c_init() says so without writing anything, the caller
 * starts the GPI path (hakios_gpi_i2c_start) and sets geni_i2c_gpi_mode; geni_i2c_xfer() then goes through it.
 */
#ifndef HAKIOS_GENI_I2C_H
#define HAKIOS_GENI_I2C_H

#include "gpi.h"

#define GENI_I2C_PROTOCOL       3u              /* GENI_SE_I2C: enum geni_se_protocol_type in qcom-geni-se.h */

#define GENI_I2C_FW_REVISION_RO (se + 0x068)    /* [15:8] protocol */
#define GENI_I2C_IF_DISABLE_RO  (se + 0x064)    /* bit 0: no FIFO interface */
#define GENI_I2C_CLK_SEL        (se + 0x07c)
#define GENI_I2C_CLK_CFG        (se + 0x048)    /* bit 0 enable, [15:4] divider */
#define GENI_I2C_FORCE_DEFAULT  (se + 0x020)
#define GENI_I2C_OUTPUT_CTRL    (se + 0x024)
#define GENI_I2C_CGC_CTRL       (se + 0x028)
#define GENI_I2C_DMA_MODE_EN    (se + 0x258)
#define GENI_I2C_TX_PACKING0    (se + 0x260)
#define GENI_I2C_TX_PACKING1    (se + 0x264)
#define GENI_I2C_RX_PACKING0    (se + 0x284)
#define GENI_I2C_RX_PACKING1    (se + 0x288)
#define GENI_I2C_TX_TRANS_LEN   (se + 0x26c)    /* SE_I2C_TX_TRANS_LEN */
#define GENI_I2C_RX_TRANS_LEN   (se + 0x270)    /* SE_I2C_RX_TRANS_LEN */
#define GENI_I2C_SCL_COUNTERS   (se + 0x278)    /* SE_I2C_SCL_COUNTERS: high at bit 20, low at 10, cycle [9:0] */
#define GENI_I2C_M_CMD0         (se + 0x600)    /* SE_GENI_M_CMD0: [31:27] opcode, [15:9] address */
#define GENI_I2C_M_IRQ_STATUS   (se + 0x610)
#define GENI_I2C_M_IRQ_EN       (se + 0x614)
#define GENI_I2C_M_IRQ_CLEAR    (se + 0x618)
#define GENI_I2C_TX_FIFO0       (se + 0x700)    /* SE_GENI_TX_FIFOn: one word per n */
#define GENI_I2C_RX_FIFO0       (se + 0x780)    /* SE_GENI_RX_FIFOn */
#define GENI_I2C_TX_WATERMARK   (se + 0x80c)    /* SE_GENI_TX_WATERMARK_REG */
#define GENI_I2C_RX_WATERMARK   (se + 0x810)    /* SE_GENI_RX_WATERMARK_REG */
#define GENI_I2C_RX_FIFO_STATUS (se + 0x804)    /* [24:0] words in the RX FIFO (RX_FIFO_WC_MSK) */
#define GENI_I2C_HW_PARAM_0     (se + 0xe24)    /* [21:16] FIFO depth in words */
#define GENI_I2C_SE_IRQ_EN      (se + 0xe1c)

#define GENI_I2C_OP_WRITE       0x1u            /* I2C_WRITE */
#define GENI_I2C_OP_READ        0x2u            /* I2C_READ */
#define GENI_I2C_STOP_STRETCH   (1u << 2)       /* the transfer is not stopped: a read follows (repeated start) */

#define GENI_I2C_M_CMD_DONE     (1u << 0)       /* M_CMD_DONE_EN */
#define GENI_I2C_M_CMD_FAILURE  (1u << 3)       /* M_CMD_FAILURE_EN */
#define GENI_I2C_M_CMD_ABORT    (1u << 5)       /* M_CMD_ABORT_EN */
#define GENI_I2C_M_ERRORS       ((1u << 1) | (1u << 2) | (1u << 3) | (1u << 5))

static uint32_t geni_i2c_fifo_depth;
static bool geni_i2c_gpi_mode;          /* the transfers go through GPI DMA (board/gpi.c) */
static uint32_t geni_i2c_clk_sel;       /* the engine's clock level giving 19.2 MHz (hakios_gpi_engine_level); 0 by default */

#define GENI_I2C_S_IRQ_CLEAR    (se + 0x648)
#define GENI_I2C_DMA_TX_IRQ_CLR (se + 0xc44)
#define GENI_I2C_DMA_RX_IRQ_CLR (se + 0xd44)
#define GENI_I2C_GSI_EVENT_EN   (se + 0xe18)
#define GENI_I2C_DMA_IF_EN      (se + 0x2004)   /* SE_DMA_IF_EN: written by the firmware loader only */
#define GENI_I2C_FIFO_IF_DISABLE (se + 0x2008)  /* SE_FIFO_IF_DISABLE: what GENI_IF_DISABLE_RO shows (geni_load_se_fw) */
#define GENI_I2C_M_FIFO_IRQS    ((1u << 0) | (1u << 26) | (1u << 27) | (1u << 30))     /* CMD_DONE, RX WM, RX LAST, TX WM */

/* one register write of the reclaim: said before it is done, then read back */
static void
geni_i2c_logged_wr(const char *name, vm_offset_t address, uint32_t value)
{
	uint32_t was = rd(address);

	say("stm: fifo: write %s (+%#lx) = %#x (was %#x)\n", name, (unsigned long)(address - se), value, was);
	wr(address, value);
	say("stm: fifo:   %s reads %#x\n", name, rd(address));
}

/*
 * touch_fifo=N: take an engine the firmware left to the GSI back to FIFO mode, as Linux does it. 1:
 * geni_se_select_fifo_mode() with geni_configure_xfer_mode(FIFO)'s SE_IRQ_EN and GSI_EVENT_EN (interrupts cleared,
 * the FIFO interrupts on, DMA mode off, the GSI's events off). 2: also what geni_load_se_fw() ends with for FIFO
 * mode, the FIFO interface's disable bit (SE_FIFO_IF_DISABLE, +0x2008) cleared: that register lies in the part of
 * the engine the firmware loader writes, which the secure side may guard (a guarded access resets the phone).
 * True when GENI_IF_DISABLE_RO then reads 0.
 */
static bool
geni_i2c_fifo_reclaim(unsigned level)
{
	say("stm: fifo: before: if-disable %#x dma-mode %#x gsi-events %#x irq-en %#x m-irq-en %#x status %#x\n",
	    rd(GENI_I2C_IF_DISABLE_RO), rd(GENI_I2C_DMA_MODE_EN), rd(GENI_I2C_GSI_EVENT_EN), rd(GENI_I2C_SE_IRQ_EN),
	    rd(GENI_I2C_M_IRQ_EN), rd(se + 0x040));
	if (rd(se + 0x040) & 1) {
		say("stm: fifo: the engine is running a command: nothing is written\n");
		return false;
	}
	/* geni_se_irq_clear() */
	geni_i2c_logged_wr("GSI_EVENT_EN", GENI_I2C_GSI_EVENT_EN, 0);
	geni_i2c_logged_wr("M_IRQ_CLEAR", GENI_I2C_M_IRQ_CLEAR, 0xffffffff);
	geni_i2c_logged_wr("S_IRQ_CLEAR", GENI_I2C_S_IRQ_CLEAR, 0xffffffff);
	geni_i2c_logged_wr("DMA_TX_IRQ_CLR", GENI_I2C_DMA_TX_IRQ_CLR, 0xffffffff);
	geni_i2c_logged_wr("DMA_RX_IRQ_CLR", GENI_I2C_DMA_RX_IRQ_CLR, 0xffffffff);
	geni_i2c_logged_wr("SE_IRQ_EN", GENI_I2C_SE_IRQ_EN, 0xffffffff);
	/* geni_se_select_fifo_mode() */
	geni_i2c_logged_wr("M_IRQ_EN", GENI_I2C_M_IRQ_EN, rd(GENI_I2C_M_IRQ_EN) | GENI_I2C_M_FIFO_IRQS);
	geni_i2c_logged_wr("DMA_MODE_EN", GENI_I2C_DMA_MODE_EN, rd(GENI_I2C_DMA_MODE_EN) & ~1u);
	/* geni_configure_xfer_mode(GENI_SE_FIFO) */
	geni_i2c_logged_wr("SE_IRQ_EN", GENI_I2C_SE_IRQ_EN, 0xf);
	geni_i2c_logged_wr("GSI_EVENT_EN", GENI_I2C_GSI_EVENT_EN, 0);
	say("stm: fifo: after the mode switch: if-disable %#x\n", rd(GENI_I2C_IF_DISABLE_RO));
	if (!(rd(GENI_I2C_IF_DISABLE_RO) & 1)) {
		return true;
	}
	if (level < 2) {
		say("stm: fifo: the FIFO interface stays disabled: it is the firmware loader's setting (SE_FIFO_IF_DISABLE, "
		    "+0x2008), not the mode's; touch_fifo=2 clears it (a guarded register would reset the phone)\n");
		return false;
	}
	say("stm: fifo: step: reading the loader's registers +0x2004/+0x2008\n");
	say("stm: fifo: dma-if-en %#x fifo-if-disable %#x\n", rd(GENI_I2C_DMA_IF_EN), rd(GENI_I2C_FIFO_IF_DISABLE));
	geni_i2c_logged_wr("FIFO_IF_DISABLE", GENI_I2C_FIFO_IF_DISABLE, rd(GENI_I2C_FIFO_IF_DISABLE) & ~1u);
	say("stm: fifo: after clearing it: if-disable %#x\n", rd(GENI_I2C_IF_DISABLE_RO));
	if (rd(GENI_I2C_IF_DISABLE_RO) & 1) {
		say("stm: fifo: the FIFO interface stays disabled: fixed by the secure side\n");
		return false;
	}
	return true;
}

/* 0 = ready; otherwise why the engine cannot be used (nothing is written when it says so) */
static const char *
geni_i2c_init(void)
{
	uint32_t status;

	if (((rd(GENI_I2C_FW_REVISION_RO) >> 8) & 0xff) != GENI_I2C_PROTOCOL) {
		return "the serial engine is not set up for I2C (its protocol is not 3)";
	}
	if (rd(GENI_I2C_IF_DISABLE_RO) & 1) {
		return "the serial engine's FIFO interface is disabled";
	}
	geni_i2c_fifo_depth = (rd(GENI_I2C_HW_PARAM_0) >> 16) & 0x3f;
	if (geni_i2c_fifo_depth < 4) {
		return "the serial engine reports no FIFO";
	}
	/* the engine: FIFO mode, its status bits enabled as board/geni_spi.h (the polled engine that works) enables them --
	 * the GIC line stays off, the transfers poll the status -- the clock at 100 kHz */
	wr(GENI_I2C_M_IRQ_CLEAR, 0xffffffff);
	wr(GENI_I2C_M_IRQ_EN, rd(GENI_I2C_M_IRQ_EN) | 0x7fc0007f);
	wr(GENI_I2C_SE_IRQ_EN, rd(GENI_I2C_SE_IRQ_EN) | 0xf);
	wr(GENI_I2C_DMA_MODE_EN, rd(GENI_I2C_DMA_MODE_EN) & ~1u);
	wr(GENI_I2C_CGC_CTRL, rd(GENI_I2C_CGC_CTRL) | 0x7f);
	wr(GENI_I2C_OUTPUT_CTRL, 0x7f);
	wr(GENI_I2C_FORCE_DEFAULT, 1);
	wr(GENI_I2C_TX_WATERMARK, 0);
	wr(GENI_I2C_RX_WATERMARK, geni_i2c_fifo_depth - 3);
	/* the packing: a byte per FIFO slot, four to a word (as the SPI setup does) */
	wr(GENI_I2C_TX_PACKING0, 0x0007f8fe);
	wr(GENI_I2C_TX_PACKING1, 0x000ffefe);
	wr(GENI_I2C_RX_PACKING0, 0x0007f8fe);
	wr(GENI_I2C_RX_PACKING1, 0x000ffefe);
	/* 100 kHz from 19.2 MHz (geni_i2c_clk_map_19p2mhz: divider 7, high 10, low 12, cycle 26; qcom_geni_i2c_conf);
	 * the clock level is the one whose preset rate is 19.2 MHz (geni_se_clk_freq_match) */
	say("stm: i2c: clk-sel %#x -> %#x, m-clk-cfg %#x -> %#x, scl %#x -> %#x\n", rd(GENI_I2C_CLK_SEL), geni_i2c_clk_sel,
	    rd(GENI_I2C_CLK_CFG), (7u << 4) | 1u, rd(GENI_I2C_SCL_COUNTERS), (10u << 20) | (12u << 10) | 26u);
	wr(GENI_I2C_CLK_SEL, geni_i2c_clk_sel);
	wr(GENI_I2C_CLK_CFG, (7u << 4) | 1u);
	wr(GENI_I2C_SCL_COUNTERS, (10u << 20) | (12u << 10) | 26u);
	/* whatever a run before left in the engine is cleared */
	status = rd(GENI_I2C_M_IRQ_STATUS);
	wr(GENI_I2C_M_IRQ_CLEAR, status);
	return 0;
}

/* the command is done (or refused): true when the engine says so within about 50 ms */
static uint32_t geni_i2c_last_status;  /* M_IRQ_STATUS when the last command ended or timed out (bit 3: failure, e.g. no ACK) */

static bool
geni_i2c_wait(void)
{
	for (int i = 0; i < 5000; i++) {
		uint32_t status = rd(GENI_I2C_M_IRQ_STATUS);

		geni_i2c_last_status = status;
		if (status & GENI_I2C_M_ERRORS) {
			wr(GENI_I2C_M_IRQ_CLEAR, status);
			return false;
		}
		if (status & GENI_I2C_M_CMD_DONE) {
			wr(GENI_I2C_M_IRQ_CLEAR, status);
			return true;
		}
		sleep_us(10);
	}
	return false;
}

/* `count' bytes to the device at `addr' (7 bits); `stop' false leaves the bus held for a read (repeated start) */
static bool
geni_i2c_write(uint8_t addr, const uint8_t *data, unsigned count, bool stop)
{
	uint32_t word;

	if (count == 0 || count > geni_i2c_fifo_depth * 4) {
		return false;
	}
	wr(GENI_I2C_TX_TRANS_LEN, count);
	wr(GENI_I2C_M_CMD0, (GENI_I2C_OP_WRITE << 27) | ((uint32_t)addr << 9) | (stop ? 0 : GENI_I2C_STOP_STRETCH));
	for (unsigned i = 0; i < count; i += 4) {
		word = 0;
		for (unsigned j = 0; j < 4 && i + j < count; j++) {
			word |= (uint32_t)data[i + j] << (j * 8);
		}
		wr(GENI_I2C_TX_FIFO0 + (i / 4) * 4, word);
	}
	return geni_i2c_wait();
}

/* `count' bytes from the device at `addr' (after a write that left the bus held) */
static bool
geni_i2c_read(uint8_t addr, uint8_t *out, unsigned count)
{
	uint32_t words;

	if (count == 0 || count > geni_i2c_fifo_depth * 4) {
		return false;
	}
	wr(GENI_I2C_RX_TRANS_LEN, count);
	wr(GENI_I2C_M_CMD0, (GENI_I2C_OP_READ << 27) | ((uint32_t)addr << 9));
	if (!geni_i2c_wait()) {
		return false;
	}
	words = (count + 3) / 4;
	for (unsigned i = 0; i < words; i++) {
		uint32_t word = rd(GENI_I2C_RX_FIFO0 + i * 4);

		for (unsigned j = 0; j < 4 && i * 4 + j < count; j++) {
			out[i * 4 + j] = (uint8_t)(word >> (j * 8));
		}
	}
	return true;
}
/*
 * One transaction with the device at `addr': `wlen' bytes written, then `rlen' read after a repeated start
 * (none when rlen is 0). Through GPI DMA when the engine's FIFO is disabled, otherwise through the FIFO.
 */
static bool
geni_i2c_xfer(uint8_t addr, const uint8_t *w, unsigned wlen, uint8_t *r, unsigned rlen)
{
	if (geni_i2c_gpi_mode) {
		return hakios_gpi_i2c_xfer(addr, w, wlen, r, rlen);
	}
	if (!geni_i2c_write(addr, w, wlen, rlen == 0)) {
		return false;
	}
	return rlen == 0 || geni_i2c_read(addr, r, rlen);
}
#endif /* HAKIOS_GENI_I2C_H */
