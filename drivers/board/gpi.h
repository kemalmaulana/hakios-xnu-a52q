/*
 * I2C through a Qualcomm serial engine whose FIFO interface is disabled: the transfers go through the
 * engine's GSI ("GPI DMA") block, as Linux drivers/dma/qcom/gpi.c and drivers/i2c/busses/i2c-qcom-geni.c
 * do it (geni_i2c_gpi_xfer). board/gpi.c is the driver; the bus it drives is described by the caller.
 *
 * Levels (the caller's boot argument, board/stm_fts.c: touch_gpi):
 *   1  survey: the clocks (GCC), the SMMU's verdict for the GPI block's stream, the serial engine and the
 *      GPII's channel states are read and said. Nothing is written.
 *   2  run: the survey, then the GPII is set up and transfers go through it -- only when the clocks are on,
 *      the SMMU lets the stream through to physical memory and the GPII is free.
 *   3  as 2, and the bus's clocks are voted on when the survey found them off.
 *   4  as 3, and the SMMU's verdict is not waited on (when it could not be read or said "no").
 * Every group of writes is said before it is done: after a reset, the last line of the log names it.
 */
#ifndef HAKIOS_GPI_H
#define HAKIOS_GPI_H

#include <stdbool.h>
#include <stdint.h>

#define HAKIOS_GPI_SURVEY       1
#define HAKIOS_GPI_RUN          2
#define HAKIOS_GPI_VOTE_CLOCKS  3
#define HAKIOS_GPI_IGNORE_SMMU  4

/* One serial engine on a GPI block: the numbers are the SoC's device tree's (spec 012, "Pre-check results"). */
struct hakios_gpi_bus {
	const char *name;               /* for the log */
	uint64_t se_phys;               /* the serial engine (its reg) */
	uint64_t gpi_phys;              /* the GPI block (qcom,gpi-dma: reg "gpi-top") */
	uint32_t gpi_size;
	uint32_t ee_offset;             /* qcom,gpi-ee-offset: subtracted from the GPII register offsets */
	uint32_t gpii_mask;             /* qcom,gpii-mask: the GPIIs this execution environment may use */
	uint32_t seid;                  /* the engine's index in its QUP (the client's dmas, second cell) */
	uint32_t gpi_spi_base;          /* the GIC SPI of GPII 0 (interrupts, first entry); GPII n is base + n */
	uint64_t gcc_phys;              /* the global clock controller */
	uint32_t gcc_vote;              /* the application processor's branch vote register (offset in GCC) */
	uint32_t vote_bits;             /* the QUP's core, core 2x, master/slave AHB and the engine's clock */
	uint32_t cbcr[5];               /* their branch registers: core 2x, core, m-ahb, s-ahb, engine */
	uint64_t smmu_phys;             /* the application processor's SMMU (MMU-500) */
	uint32_t smmu_size;
	uint32_t gpi_stream;            /* the GPI block's stream ID (iommus of qcom,gpi-dma) */
	uint32_t qup_stream;            /* the QUP wrapper's (iommus of its geni-se-cb), said only */
};

/* Read only: true when the bus may be run at `level' (what was found is said either way). */
bool hakios_gpi_survey(const struct hakios_gpi_bus *bus, unsigned level, int gpii_wanted);

/* The GPII and the engine set up for I2C (level 2 and more); NULL when ready, else why not. */
const char *hakios_gpi_i2c_start(const struct hakios_gpi_bus *bus, unsigned level, int gpii_wanted);

/*
 * One I2C transaction with the 7-bit address `addr': `wlen' bytes written, then (with a repeated start)
 * `rlen' bytes read when rlen > 0. At most HAKIOS_GPI_MAX_BYTES each way. False on a refusal (no
 * acknowledgement), a timeout or a GPI error, all of which are said; the channels are put back in order.
 */
#define HAKIOS_GPI_MAX_BYTES    512
bool hakios_gpi_i2c_xfer(uint8_t addr, const uint8_t *w, unsigned wlen, uint8_t *r, unsigned rlen);

/* The bus's five clocks read and said; with `vote', the missing votes OR-ed in (and said first). True when all run. */
bool hakios_gpi_clocks(const struct hakios_gpi_bus *bus, bool vote);

/* The engine's clock level (SE_GENI_CLK_SEL) whose preset rate is `hz' (geni_se_clk_freq_match); -1 none. Read only. */
int hakios_gpi_engine_level(const struct hakios_gpi_bus *bus, uint32_t hz);

/* Quiet failures from here on (a polling loop): only the first few are said in full. */
void hakios_gpi_quiet(bool quiet);

#endif /* HAKIOS_GPI_H */
