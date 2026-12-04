/*
 * GPI DMA ("GSI") for one Qualcomm serial engine in I2C mode: the touch bus of the a52q, whose engine has its
 * FIFO interface disabled by the firmware (GENI_IF_DISABLE_RO bit 0), so that its transfers can only go through
 * the QUP's GSI block. Spec: Documentation/specs/012-touch-gpi-dma.md. Interface and levels: board/gpi.h.
 *
 * Sources (read 2026-12-01): Linux drivers/dma/qcom/gpi.c (mainline) and the downstream msm gpi.c with
 * msm_gpi_mmio.h (the same register map; the downstream xlate reads the client's dmas cells as channel, serial
 * engine, protocol, TREs, priority, and both subtract qcom,gpi-ee-offset from the register block's address);
 * drivers/i2c/busses/i2c-qcom-geni.c (geni_i2c_gpi_xfer: the TREs of a write and of a write-then-read);
 * drivers/soc/qcom/qcom-geni-se.c (geni_se_select_gpi_mode).
 *
 * What is done differently from Linux:
 *  - completion is polled (the GPII's interrupt is set up as Linux sets it, but the GIC line is never enabled
 *    here): commands wait for the channel's state, transfers for the event ring's read pointer, each for a
 *    bounded time; nothing loops without a limit, every failure is returned and said;
 *  - one GPII, both its channels, one event ring; one transaction at a time (the caller's single thread);
 *  - the rings and the data buffers are one physically contiguous piece of memory, seen through a second,
 *    uncached mapping (as board/lx.c does), so no cache maintenance is needed per transfer;
 *  - the GPI block reaches memory with physical addresses: that is only so when the SMMU lets its stream
 *    through untranslated, which the survey checks (read only) before anything is written.
 *
 * Safety (spec 012, "Risks"): the clocks are read in the GCC before the GPI block is read at all (an unclocked
 * block stalls the bus); the SMMU's verdict is read before a TRE is given to the block; the GPII must be one of
 * the qcom,gpii-mask set and unallocated; the serial engine must be idle. Each group of writes is said first.
 */
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <pexpert/pexpert.h>
#include <vm/memory_types.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>  /* xnu-12377: the KMA flags and kmem_alloc moved to the internal header */

#include "cache.h"
#include "gpi.h"
#include "kernel.h"
#include "log.h"
#include "mmio.h"
#include "time.h"

HAKIOS_DEFINE_SAY(true)

/* ---- the GPI block: register offsets from gpi-top (gpi.c / msm_gpi_mmio.h), less the EE offset ----------- */

#define CH_CNTXT_0(n, k)        (0x20000u + 0x4000u * (n) + 0x80u * (k))
#define CH_DOORBELL_0(n, k)     (0x22000u + 0x4000u * (n) + 0x8u * (k))
#define CH_CMD(n)               (0x23008u + 0x4000u * (n))
#define EV_CNTXT_0(n)           (0x21000u + 0x4000u * (n))
#define EV_DOORBELL_0(n)        (0x22100u + 0x4000u * (n))
#define EV_CMD(n)               (0x23010u + 0x4000u * (n))
#define TYPE_IRQ(n)             (0x23080u + 0x4000u * (n))
#define TYPE_IRQ_MSK(n)         (0x23088u + 0x4000u * (n))
#define SRC_CH_IRQ(n)           (0x23090u + 0x4000u * (n))
#define SRC_EV_IRQ(n)           (0x23094u + 0x4000u * (n))
#define SRC_CH_IRQ_MSK(n)       (0x23098u + 0x4000u * (n))
#define SRC_EV_IRQ_MSK(n)       (0x2309cu + 0x4000u * (n))
#define SRC_CH_IRQ_CLR(n)       (0x230a0u + 0x4000u * (n))
#define SRC_EV_IRQ_CLR(n)       (0x230a4u + 0x4000u * (n))
#define SRC_IEOB_IRQ_MSK(n)     (0x230b8u + 0x4000u * (n))
#define SRC_IEOB_IRQ_CLR(n)     (0x230c0u + 0x4000u * (n))
#define GLOB_IRQ_STTS(n)        (0x23100u + 0x4000u * (n))
#define GLOB_IRQ_EN(n)          (0x23108u + 0x4000u * (n))
#define GLOB_IRQ_CLR(n)         (0x23110u + 0x4000u * (n))
#define GPII_IRQ_STTS(n)        (0x23118u + 0x4000u * (n))
#define GPII_IRQ_EN(n)          (0x23120u + 0x4000u * (n))
#define GPII_IRQ_CLR(n)         (0x23128u + 0x4000u * (n))
#define INTSET(n)               (0x23180u + 0x4000u * (n))
#define MSI_BASE_LSB(n)         (0x23188u + 0x4000u * (n))
#define MSI_BASE_MSB(n)         (0x2318cu + 0x4000u * (n))
#define ERROR_LOG(n)            (0x23200u + 0x4000u * (n))
#define CNTXT_SCRATCH_0(n)      (0x23400u + 0x4000u * (n))
#define CNTXT_SCRATCH_1(n)      (0x23404u + 0x4000u * (n))
#define CH_QOS(n, k)            (0x2005cu + 0x4000u * (n) + 0x80u * (k))
#define CH_SCRATCH(n, k, i)     (0x20060u + 0x4000u * (n) + 0x80u * (k) + 4u * (i))

/* within a channel's or the event ring's context */
#define CNTXT_CONFIG            0x00    /* [31:24] element size, [23:20] state, [7:4] EE (read), [3] dir, [2:0] proto */
#define CNTXT_R_LENGTH          0x04
#define CNTXT_BASE_LSB          0x08
#define CNTXT_BASE_MSB          0x0c
#define CNTXT_RP_LSB            0x10
#define CNTXT_RP_MSB            0x14
#define CNTXT_WP_LSB            0x18
#define CNTXT_INT_MOD           0x20
#define CNTXT_MSI_LSB           0x28
#define CNTXT_MSI_MSB           0x2c
#define CNTXT_RP_UPDATE_LSB     0x30
#define CNTXT_RP_UPDATE_MSB     0x34

#define STATE(config)           (((config) >> 20) & 0xf)
#define CH_NOT_ALLOCATED        0
#define CH_ALLOCATED            1
#define CH_STARTED              2
#define CH_STOPPED              3
#define CH_STOP_IN_PROC         4
#define CH_ERROR                0xf
#define EV_ALLOCATED            1

#define OP_ALLOCATE             0
#define OP_START                1
#define OP_STOP                 2
#define OP_RESET                9
#define OP_DE_ALLOC             10

#define DIR_OUT                 1       /* channel 0, TX */
#define DIR_IN                  0       /* channel 1, RX */
#define PROTO_GPI               2
#define EV_TYPE_GPI             2
#define PROTOCOL_I2C            3       /* QCOM_GPI_I2C (dt-bindings/dma/qcom-gpi.h); the client's dmas, third cell */

#define TYPE_IRQ_ALL            0x4fu   /* GENERAL | IEOB | GLOB | EV_CTRL | CH_CTRL, as Linux enables them */

/* TREs (16 bytes) */
#define TRE_DMA                 0x10u
#define TRE_GO                  0x20u
#define TRE_CONFIG0             0x22u
#define TRE_CHAIN               (1u << 0)
#define TRE_IEOT                (1u << 9)
#define TRE_LINK                (1u << 11)
#define TRE_TYPE(t)             ((uint32_t)(t) << 16)
#define I2C_GO_WRITE            1u
#define I2C_GO_READ             2u
#define I2C_GO_STRETCH          (1u << 26)

/* the bus at 100 kHz from the 19.2 MHz source: geni_i2c_clk_map_19p2mhz (divider 7, high 10, low 12, cycle 26) */
#define I2C_CLK_DIV             7u
#define I2C_T_HIGH              10u
#define I2C_T_LOW               12u
#define I2C_T_CYCLE             26u

/* events (16 bytes): dword 2 [23:0] length, [31:24] code; dword 3 [15:0] status, [23:16] type, [31:24] channel */
#define EV_XFER_COMPLETE        0x22u
#define EV_IMMEDIATE            0x30u
#define EV_QUP_NOTIF            0x31u
#define EV_STALE                0xffu
#define CODE_SUCCESS            1u
#define CODE_EOT                2u
#define CODE_EOB                4u
#define CODE_UNEXP_ERR          16u

/* ---- the serial engine (qcom-geni-se.h) ----------------------------------------------------------------- */

#define SE_GENI_STATUS          0x040   /* bit 0: a command is active */
#define SE_M_CLK_CFG            0x048
#define SE_IF_DISABLE_RO        0x064
#define SE_FW_REVISION_RO       0x068
#define SE_CLK_SEL              0x07c
#define SE_DMA_MODE_EN          0x258
#define SE_M_IRQ_STATUS         0x610
#define SE_M_IRQ_EN             0x614
#define SE_M_IRQ_CLEAR          0x618
#define SE_S_IRQ_STATUS         0x640
#define SE_S_IRQ_CLEAR          0x648
#define SE_DMA_TX_IRQ_CLR       0xc44
#define SE_DMA_RX_IRQ_CLR       0xd44
#define SE_GSI_EVENT_EN         0xe18
#define SE_IRQ_EN               0xe1c
#define M_CMD_DONE_EN           (1u << 0)
#define M_RX_FIFO_LAST_EN       (1u << 27)
#define M_RX_FIFO_WATERMARK_EN  (1u << 26)
#define M_TX_FIFO_WATERMARK_EN  (1u << 30)
#define GSI_EVENTS              0xfu    /* DMA RX, DMA TX, GENI M, GENI S */

/* ---- the SMMU (MMU-500; board/smmu.h names the same registers) ------------------------------------------- */

#define SMMU_SCR0               0x000   /* bit 0 the SMMU off for clients, bit 3 extended IDs, bit 10 unmatched faults */
#define SMMU_IDR0               0x020   /* [7:0] stream match groups, bit 27 stream matching */
#define SMMU_IDR1               0x024   /* bit 31 64K pages, [30:28] log2(pages) - 1 */
#define SMMU_SMR(i)             (0x800u + 4u * (i))
#define SMMU_S2CR(i)            (0xc00u + 4u * (i))
#define SMMU_SGFSR              0x048   /* the global fault status (Linux arm-smmu.h ARM_SMMU_GR0_sGFSR) */
#define SMMU_SGFSYNR0           0x050
#define SMMU_SGFSYNR1           0x054
#define SMMU_SGFSYNR2           0x058
#define SMMU_GR1                0x1000u /* page 1 of the global space (4 KB pages: IDR1 bit 31 clear) */
#define SMMU_CBAR(n)            (SMMU_GR1 + 4u * (n))   /* [17:16] type, [7:0] VMID (arm-smmu.h ARM_SMMU_GR1_CBAR) */
#define SMMU_CB_SCTLR           0x000   /* in a context bank's page: bit 0 M (translation on) */
#define SMMU_CB_FSR             0x058   /* in a context bank's page: its fault status */
#define SMMU_UEFI_MAPPED        0xd0000u        /* how much of the SMMU the UEFI maps (uefiplat.cfg "SMMU"): nothing beyond is read */

/* ---- the GCC ------------------------------------------------------------------------------------------- */

#define GCC_SIZE                0x100000u
#define CLOCK_OFF               (1u << 31)
#define CLOCK_HW_CTL            (1u << 1)
static const char *const clock_name[5] = { "QUP core 2x", "QUP core", "QUP master AHB", "QUP slave AHB", "engine" };

/* ---- the memory the block reads and writes ------------------------------------------------------------- */

#define EV_RING_OFF             0x0000u
#define EV_RING_LEN             0x1000u /* 256 events (Linux: 64 TREs << ev-factor 2), aligned to its length */
#define TX_RING_OFF             0x1000u
#define RX_RING_OFF             0x1400u
#define CH_RING_LEN             0x400u  /* 64 TREs each (CHAN_TRES) */
#define TX_BUF_OFF              0x2000u
#define RX_BUF_OFF              0x2400u
#define MEMORY_BYTES            0x2800u
#define ELEMENT                 16u

#define CMD_TIMEOUT_US          250000u /* CMD_TIMEOUT_MS */
#define XFER_TIMEOUT_US         200000u /* 512 bytes at 100 kHz are about 50 ms */
#define POLL_US                 50u     /* (one core: a busy wait would starve the rest) */

struct ring {
	volatile uint8_t *va;   /* uncached */
	uint64_t pa;
	uint32_t len;
	uint32_t wp, rp;        /* offsets */
};

static const struct hakios_gpi_bus *bus;
static vm_offset_t gpi, se, gcc, smmu;
static unsigned gpii;
static bool started, dead, quiet;
static unsigned failures;
static struct ring ev_ring, ch_ring[2];
static volatile uint8_t *tx_buf, *rx_buf;
static uint64_t tx_buf_pa, rx_buf_pa;

/* a GPII register: the offsets are from gpi-top less the EE offset (both Linux drivers subtract it) */
static inline vm_offset_t
reg(uint32_t offset)
{
	return gpi + offset - bus->ee_offset;
}

static vm_offset_t
ch_cntxt(unsigned k)
{
	return reg(CH_CNTXT_0(gpii, k));
}

static vm_offset_t
ev_cntxt(void)
{
	return reg(EV_CNTXT_0(gpii));
}

static void
update(vm_offset_t address, uint32_t mask, uint32_t value)
{
	wr(address, (rd(address) & ~mask) | (value & mask));
}

/* a failure is said in full the first few times; quietly counted after that, with one line every hundred */
static bool
loud(void)
{
	failures++;
	return !quiet || failures <= 5 || failures % 100 == 0;
}

void
hakios_gpi_quiet(bool q)
{
	quiet = q;
}

static bool
map_all(const struct hakios_gpi_bus *b)
{
	if (bus == NULL) {
		bus = b;
	}
	if (gcc == 0) {
		gcc = ml_io_map((vm_offset_t)b->gcc_phys, GCC_SIZE);
	}
	if (se == 0) {
		se = ml_io_map((vm_offset_t)b->se_phys, 0x4000);
	}
	return gcc != 0 && se != 0;
}

/* ---- clocks -------------------------------------------------------------------------------------------- */

/* the vote bit of clock i (bus->vote_bits holds five bits, in the order of bus->cbcr) */
static uint32_t
vote_bit(unsigned i)
{
	uint32_t bits = bus->vote_bits;

	for (unsigned n = 0; n < i && bits != 0; n++) {
		bits &= bits - 1;
	}
	return bits & -bits;
}

/*
 * A branch in hardware-controlled mode may read "off" while its bus is idle -- but only when it is enabled, that is
 * voted for (board/goodix.c allows it only after its vote). Unvoted, "off" is off.
 */
static bool
clock_running(uint32_t cbcr, bool voted)
{
	return !(cbcr & CLOCK_OFF) || (voted && (cbcr & CLOCK_HW_CTL));
}

static bool
clocks_report(bool say_them)
{
	uint32_t vote = rd(gcc + bus->gcc_vote);
	bool all = true;

	for (unsigned i = 0; i < 5; i++) {
		uint32_t cbcr = rd(gcc + bus->cbcr[i]);
		bool on = clock_running(cbcr, (vote & vote_bit(i)) != 0);

		all = all && on;
		if (say_them) {
			say("gpi: clock %s: GCC+%#x = %#010x (%s)\n", clock_name[i], bus->cbcr[i], cbcr,
			    on ? ((cbcr & CLOCK_OFF) ? "gated by hardware, may run" : "on") : "off");
		}
	}
	if (say_them) {
		/* the engine's rate generator: its command, configuration and preset-rate registers follow its branch */
		say("gpi: votes GCC+%#x = %#010x (the bus needs %#x: %s); engine RCG cfg %#x dfsr %#x\n", bus->gcc_vote, vote,
		    bus->vote_bits, (vote & bus->vote_bits) == bus->vote_bits ? "all taken" : "some missing",
		    rd(gcc + bus->cbcr[4] + 0x08), rd(gcc + bus->cbcr[4] + 0x18));
	}
	return all;
}

/* level 3: the votes OR-ed in (never taken away); true when the five clocks then run */
static bool
clocks_vote(void)
{
	uint32_t vote = rd(gcc + bus->gcc_vote);

	if ((vote & bus->vote_bits) != bus->vote_bits) {
		say("gpi: step: voting the bus's clocks: GCC+%#x |= %#x (was %#x)\n", bus->gcc_vote, bus->vote_bits, vote);
		wr(gcc + bus->gcc_vote, vote | bus->vote_bits);
	}
	for (int i = 0; i < 1000; i++) {
		if (clocks_report(false)) {
			say("gpi: after the vote:\n");
			(void)clocks_report(true);
			return true;
		}
		sleep_us(10);
	}
	say("gpi: after the vote, a clock is still off:\n");
	clocks_report(true);
	return false;
}

bool
hakios_gpi_clocks(const struct hakios_gpi_bus *b, bool vote)
{
	if (!map_all(b)) {
		say("gpi: the GCC or the engine could not be mapped\n");
		return false;
	}
	say("gpi: step: reading the GCC at %#llx (the bus's clocks)\n", bus->gcc_phys);
	if (clocks_report(true)) {
		return true;
	}
	return vote && clocks_vote();
}

/* an RCG's rate from its configuration (as board/geni_spi.h's rcg_rate; sc7180 parent map 1: 0 XO, 1 GPLL0, 6 GPLL0 even) */
static uint32_t
rcg_rate(uint32_t cfg, uint32_t m, uint32_t not_n_minus_m)
{
	static const uint32_t parent[8] = { 19200000, 600000000, 0, 0, 0, 0, 300000000, 0 };
	uint64_t hz = parent[cfg >> 8 & 7];
	uint32_t divider = cfg & 0x1f, mode = cfg >> 12 & 3;

	if (divider) {
		hz = hz * 2 / (divider + 1);
	}
	if (mode) {
		uint32_t n = (~not_n_minus_m & 0xffff) + (m & 0xffff);

		if (n) {
			hz = hz * (m & 0xffff) / n;
		}
	}
	return (uint32_t)hz;
}

/*
 * The engine's clock level (its SE_GENI_CLK_SEL) that gives `hz', as geni_se_clk_freq_match() finds it in the
 * preset ("DFS") rates of the engine's RCG; -1 when none does. Read only. The RCG's registers follow its branch:
 * command +4, configuration +8, M +0xc, N +0x10, DFS +0x18, the levels' configuration +0x20, M +0x60, N +0xa0.
 */
int
hakios_gpi_engine_level(const struct hakios_gpi_bus *b, uint32_t hz)
{
	vm_offset_t rcg;
	uint32_t dfsr;
	int found = -1;

	if (!map_all(b)) {
		return -1;
	}
	rcg = gcc + bus->cbcr[4];
	dfsr = rd(rcg + 0x18);
	if (!(dfsr & 1)) {
		uint32_t rate = rcg_rate(rd(rcg + 0x08), rd(rcg + 0x0c), rd(rcg + 0x10));

		say("gpi: engine clock: one rate, %u Hz (cfg %#x)\n", rate, rd(rcg + 0x08));
		return rate == hz ? 0 : -1;
	}
	for (int level = 0; level < 8; level++) {
		uint32_t cfg = rd(rcg + 0x20 + 4 * level), rate = rcg_rate(cfg, rd(rcg + 0x60 + 4 * level), rd(rcg + 0xa0 + 4 * level));

		say("gpi: engine clock level %d: %u Hz (cfg %#x)\n", level, rate, cfg);
		if (rate == hz && found < 0) {
			found = level;
		}
	}
	return found;
}

/* ---- the SMMU's verdict for a stream, read only ---------------------------------------------------------- */

enum verdict { PASSES, FAULTS, TRANSLATED, UNKNOWN };
static const char *const verdict_name[] = { "untranslated (physical addresses work)", "refused (faults)",
	                                    "translated by a context bank", "not decided" };

static bool
smmu_map(void)
{
	if (smmu == 0) {
		say("gpi: step: reading the SMMU at %#llx (its global registers and stream matches; nothing written)\n",
		    bus->smmu_phys);
		smmu = ml_io_map((vm_offset_t)bus->smmu_phys, bus->smmu_size);
	}
	if (smmu == 0) {
		say("gpi: smmu: could not be mapped\n");
		return false;
	}
	return true;
}

static enum verdict
smmu_verdict(uint32_t stream, const char *who)
{
	uint32_t scr0, idr0, idr1, groups, page, pages;

	if (!smmu_map()) {
		return UNKNOWN;
	}
	scr0 = rd(smmu + SMMU_SCR0);
	idr0 = rd(smmu + SMMU_IDR0);
	idr1 = rd(smmu + SMMU_IDR1);
	say("gpi: smmu: scr0 %#x idr0 %#x idr1 %#x (%s stream %#x)\n", scr0, idr0, idr1, who, stream);
	if (scr0 & 1) {
		say("gpi: smmu: clients bypass the whole SMMU\n");
		return PASSES;
	}
	if (idr0 == 0 || (scr0 & (1u << 3)) || !(idr0 & (1u << 27))) {
		say("gpi: smmu: zero, extended stream IDs or no stream matching: the verdict is not made here\n");
		return UNKNOWN;
	}
	groups = idr0 & 0xff;
	page = (idr1 & (1u << 31)) ? 0x10000 : 0x1000;
	pages = 1u << (((idr1 >> 28) & 7) + 1);
	for (uint32_t i = 0; i < groups; i++) {
		uint32_t smr = rd(smmu + SMMU_SMR(i)), id = smr & 0x7fff, mask = (smr >> 16) & 0x7fff, s2cr, type;

		if (!(smr & (1u << 31)) || ((stream ^ id) & ~mask & 0x7fff) != 0) {
			continue;
		}
		s2cr = rd(smmu + SMMU_S2CR(i));
		type = (s2cr >> 16) & 3;
		say("gpi: smmu: %s matched by group %u: smr %#x s2cr %#x\n", who, i, smr, s2cr);
		if (type == 1) {
			return PASSES;
		}
		if (type == 2) {
			return FAULTS;
		}
		if (type == 0) {
			uint64_t cb = (uint64_t)(pages + (s2cr & 0xff)) * page;
			uint32_t sctlr;

			if (cb + 4 > bus->smmu_size) {
				return UNKNOWN;
			}
			sctlr = rd(smmu + (vm_offset_t)cb);
			say("gpi: smmu: context bank %u sctlr %#x\n", s2cr & 0xff, sctlr);
			return (sctlr & 1) ? TRANSLATED : PASSES;
		}
		return UNKNOWN;
	}
	say("gpi: smmu: %s matched by no group: unmatched streams %s\n", who, (scr0 & (1u << 10)) ? "fault" : "bypass");
	return (scr0 & (1u << 10)) ? FAULTS : PASSES;
}

/* a stream the SoC's device trees name (the stock tree's and mainline sc7180.dtsi's iommus), for the dump's lines */
static const char *
stream_name(uint32_t id, uint32_t mask)
{
	static const struct { uint16_t id; const char *name; } known[] = {
		{ 0x4d6, "gpi_dma1 (the touch bus's GPI)" }, { 0x56, "gpi_dma0" }, { 0x4c3, "qupv3_1 (QUP 1)" },
		{ 0x43, "qupv3_0 (QUP 0)" }, { 0xa0, "UFS (mainline sc7180)" }, { 0x540, "USB (dwc3)" },
		{ 0x60, "sdhc_1" }, { 0x80, "sdhc_2 (SD card)" }, { 0x800, "display (mdss)" },
	};

	for (unsigned i = 0; i < sizeof(known) / sizeof(known[0]); i++) {
		if (((known[i].id ^ id) & ~mask & 0x7fff) == 0) {
			return known[i].name;
		}
	}
	return "";
}

/*
 * touch_gpi=1 (the survey): every stream-match group, the context banks the valid ones use, and the global fault
 * registers, read and said; nothing written (spec 027, experiment X1). What the next step needs: a free group (SMR
 * VALID 0, below the last), and a bank the firmware left translating nothing (CBAR type 1, SCTLR.M 0) that UFS/USB/SD
 * already reach memory through. Needs no QUP clock: the SMMU is the one UFS's DMA goes through.
 */
static void
smmu_dump(void)
{
	uint32_t idr0, idr1, groups, banks, page, pages, valid = 0, free_count = 0, first_free = ~0u, free_s2cr = 0;
	uint8_t bank_seen[256] = { 0 };

	if (!smmu_map()) {
		return;
	}
	say("gpi: step: smmu dump: reading the global fault registers (sGFSR, sGFSYNR0..2)\n");
	idr0 = rd(smmu + SMMU_IDR0);
	idr1 = rd(smmu + SMMU_IDR1);
	say("gpi: smmu: scr0 %#x idr0 %#x idr1 %#x sgfsr %#x sgfsynr0 %#x sgfsynr1 %#x sgfsynr2 %#x\n",
	    rd(smmu + SMMU_SCR0), idr0, idr1, rd(smmu + SMMU_SGFSR), rd(smmu + SMMU_SGFSYNR0), rd(smmu + SMMU_SGFSYNR1),
	    rd(smmu + SMMU_SGFSYNR2));
	groups = idr0 & 0xff;                           /* NUMSMRG */
	banks = idr1 & 0xff;                            /* NUMCB */
	page = (idr1 & (1u << 31)) ? 0x10000 : 0x1000;
	pages = 1u << (((idr1 >> 28) & 7) + 1);         /* NUMPAGENDXB: the global space's pages; the banks follow */
	if ((rd(smmu + SMMU_SCR0) & (1u << 3)) || !(idr0 & (1u << 27)) || groups == 0 || page != 0x1000) {
		say("gpi: smmu: extended stream IDs, no stream matching, no groups or 64 KB pages: not dumped\n");
		return;
	}
	say("gpi: smmu: %u stream-match groups, %u context banks (from %#x, %#x each); bank pages past %#x are not read\n",
	    groups, banks, pages * page, page, SMMU_UEFI_MAPPED);
	say("gpi: step: smmu dump: reading SMR and S2CR 0..%u\n", groups - 1);
	for (uint32_t i = 0; i < groups && i < 128; i++) {
		uint32_t smr = rd(smmu + SMMU_SMR(i)), s2cr = rd(smmu + SMMU_S2CR(i));
		uint32_t type = (s2cr >> 16) & 3, cb = s2cr & 0xff;
		static const char *const type_name[4] = { "TRANS", "BYPASS", "FAULT", "reserved" };

		if (!(smr & (1u << 31))) {
			if (free_count++ == 0) {
				free_s2cr = s2cr;
			}
			if (first_free == ~0u && i + 1 < groups) {
				first_free = i;
			}
			if (s2cr != free_s2cr || smr != 0) {
				/* a group not in use that differs from the first free one: said, so that a slot is not picked blind */
				say("gpi: smmu: group %u free: smr %#x s2cr %#x (%s, cb %u)\n", i, smr, s2cr, type_name[type], cb);
			}
			continue;
		}
		valid++;
		say("gpi: smmu: group %u smr %#x (id %#x mask %#x) s2cr %#x (%s, cb %u, privcfg %u) %s\n", i, smr,
		    smr & 0x7fff, (smr >> 16) & 0x7fff, s2cr, type_name[type], cb, (s2cr >> 24) & 3,
		    stream_name(smr & 0x7fff, (smr >> 16) & 0x7fff));
		if (type == 0) {
			bank_seen[cb] = 1;
		}
	}
	say("gpi: smmu: %u groups valid, %u free (the first free one's s2cr %#x; others said above only where they "
	    "differ); the lowest free below the last: %d\n", valid, free_count, free_s2cr,
	    first_free == ~0u ? -1 : (int)first_free);
	say("gpi: step: smmu dump: reading CBAR 0..%u (global space page 1)\n", banks ? banks - 1 : 0);
	for (uint32_t n = 0; n < banks && n < 256; n++) {
		uint32_t cbar = rd(smmu + SMMU_CBAR(n));

		if (cbar != 0 || bank_seen[n]) {
			say("gpi: smmu: cb %u cbar %#x (type %u, vmid %#x)%s\n", n, cbar, (cbar >> 16) & 3, cbar & 0xff,
			    bank_seen[n] ? " used by a valid group" : "");
		}
	}
	for (uint32_t n = 0; n < banks && n < 256; n++) {
		uint64_t at = (uint64_t)(pages + n) * page;
		uint32_t sctlr, fsr;

		if (!bank_seen[n]) {
			continue;
		}
		if (at + page > bus->smmu_size || at + page > SMMU_UEFI_MAPPED) {
			say("gpi: smmu: cb %u is past what the UEFI maps: not read\n", n);
			continue;
		}
		say("gpi: step: smmu dump: reading cb %u's SCTLR and FSR at %#llx\n", n, bus->smmu_phys + at);
		sctlr = rd(smmu + (vm_offset_t)at + SMMU_CB_SCTLR);
		fsr = rd(smmu + (vm_offset_t)at + SMMU_CB_FSR);
		say("gpi: smmu: cb %u sctlr %#x (M %u: %s) fsr %#x\n", n, sctlr, sctlr & 1,
		    (sctlr & 1) ? "translates" : "passes physical addresses", fsr);
	}
	say("gpi: smmu dump: done (nothing written)\n");
}

/* ---- the survey (read only) ------------------------------------------------------------------------------ */

static void
se_report(void)
{
	say("gpi: engine %#llx: fw %#x if-disable %#x status %#x clk-sel %#x m-clk-cfg %#x dma-mode %#x gsi-events %#x "
	    "irq-en %#x m-irq %#x\n", bus->se_phys, rd(se + SE_FW_REVISION_RO), rd(se + SE_IF_DISABLE_RO),
	    rd(se + SE_GENI_STATUS), rd(se + SE_CLK_SEL), rd(se + SE_M_CLK_CFG), rd(se + SE_DMA_MODE_EN),
	    rd(se + SE_GSI_EVENT_EN), rd(se + SE_IRQ_EN), rd(se + SE_M_IRQ_STATUS));
}

/* the GPII to use: -1 none; each GPII of the mask is said with its channels' and event ring's states */
static int
gpii_choose(int wanted)
{
	int chosen = -1;

	for (unsigned n = 0; n < 16; n++) {
		uint32_t c0, c1, ev;

		if (!(bus->gpii_mask & (1u << n))) {
			continue;
		}
		c0 = rd(gpi + CH_CNTXT_0(n, 0) - bus->ee_offset);
		c1 = rd(gpi + CH_CNTXT_0(n, 1) - bus->ee_offset);
		ev = rd(gpi + EV_CNTXT_0(n) - bus->ee_offset);
		say("gpi: GPII %u (SPI %u): tx %#x (state %u), rx %#x (state %u), events %#x (state %u)\n", n,
		    bus->gpi_spi_base + n, c0, STATE(c0), c1, STATE(c1), ev, STATE(ev));
		if (STATE(c0) == CH_NOT_ALLOCATED && STATE(c1) == CH_NOT_ALLOCATED && STATE(ev) == CH_NOT_ALLOCATED &&
		    chosen < 0 && (wanted < 0 || wanted == (int)n)) {
			chosen = (int)n;
		}
	}
	return chosen;
}

/* what may be done: 0 nothing more (said why), else the GPII chosen + 1 */
static int
look(const struct hakios_gpi_bus *b, unsigned level, int wanted, bool may_vote)
{
	enum verdict v;
	int chosen;

	if (!map_all(b)) {
		say("gpi: the GCC or the engine could not be mapped\n");
		return 0;
	}
	say("gpi: step: reading the GCC at %#llx (the bus's clocks)\n", bus->gcc_phys);
	say("gpi: %s: engine %#llx, seid %u, GPI block %#llx, EE offset %#x (GPII n at %#llx + n * 0x4000), mask %#x\n",
	    bus->name, bus->se_phys, bus->seid, bus->gpi_phys, bus->ee_offset,
	    bus->gpi_phys + CH_CNTXT_0(0, 0) - bus->ee_offset, bus->gpii_mask);
	if (!clocks_report(true)) {
		if (!may_vote || level < HAKIOS_GPI_VOTE_CLOCKS) {
			say("gpi: a clock of the bus is off: the GPI block is not read (an unclocked block stalls the bus); "
			    "touch_gpi=3 votes them\n");
			return 0;
		}
		if (!clocks_vote()) {
			say("gpi: the clocks stay off after the vote: stopped\n");
			return 0;
		}
	}
	se_report();
	if (((rd(se + SE_FW_REVISION_RO) >> 8) & 0xff) != PROTOCOL_I2C) {
		say("gpi: the engine is not loaded with I2C: stopped\n");
		return 0;
	}
	v = smmu_verdict(bus->gpi_stream, "GPI");
	say("gpi: smmu: the GPI block's stream is %s\n", verdict_name[v]);
	(void)smmu_verdict(bus->qup_stream, "QUP");
	if (gpi == 0) {
		say("gpi: step: reading the GPI block at %#llx (the GPIIs' channel states; nothing written)\n", bus->gpi_phys);
		gpi = ml_io_map((vm_offset_t)bus->gpi_phys, bus->gpi_size);
		if (gpi == 0) {
			say("gpi: the GPI block could not be mapped\n");
			return 0;
		}
	}
	chosen = gpii_choose(wanted);
	if (chosen < 0) {
		say("gpi: no free GPII in the mask%s: stopped\n", wanted >= 0 ? " (or the one asked for is taken)" : "");
		return 0;
	}
	say("gpi: GPII %d is free\n", chosen);
	if (v != PASSES && level < HAKIOS_GPI_IGNORE_SMMU) {
		say("gpi: the SMMU would not let the GPI block reach memory by physical address: nothing is written "
		    "(touch_gpi=4 goes on regardless)\n");
		return 0;
	}
	if (rd(se + SE_GENI_STATUS) & 1) {
		say("gpi: the engine is busy with a command of someone else's: stopped\n");
		return 0;
	}
	return chosen + 1;
}

bool
hakios_gpi_survey(const struct hakios_gpi_bus *b, unsigned level, int wanted)
{
	int r;

	if (bus == NULL) {
		bus = b;
	}
	smmu_dump();    /* reads only, and needs no clock of the bus: before look(), which stops at an unclocked bus */
	r = look(b, level, wanted, false);

	say("gpi: survey: %s\n", r > 0 ? "the bus can be run (touch_gpi=2)" : "the bus is not run");
	return r > 0;
}

/* ---- commands ------------------------------------------------------------------------------------------ */

static void
clear_control_irqs(void)
{
	wr(reg(SRC_CH_IRQ_CLR(gpii)), rd(reg(SRC_CH_IRQ(gpii))));
	wr(reg(SRC_EV_IRQ_CLR(gpii)), rd(reg(SRC_EV_IRQ(gpii))));
}

/* a channel command; true when its state is `expect' within 250 ms (DE_ALLOC changes no state: its interrupt) */
static bool
ch_command(unsigned k, uint32_t op, uint32_t expect, const char *what)
{
	wr(reg(CH_CMD(gpii)), (op << 24) | k);
	for (uint32_t t = 0; t < CMD_TIMEOUT_US; t += POLL_US) {
		uint32_t state = STATE(rd(ch_cntxt(k) + CNTXT_CONFIG));

		if (op == OP_DE_ALLOC ? (rd(reg(SRC_CH_IRQ(gpii))) & (1u << k)) != 0 : state == expect) {
			clear_control_irqs();
			return true;
		}
		sleep_us(POLL_US);
	}
	say("gpi: channel %u %s: no answer in 250 ms (config %#x, ch-irq %#x, type-irq %#x)\n", k, what,
	    rd(ch_cntxt(k) + CNTXT_CONFIG), rd(reg(SRC_CH_IRQ(gpii))), rd(reg(TYPE_IRQ(gpii))));
	clear_control_irqs();
	return false;
}

static bool
ev_command(uint32_t op, uint32_t expect, const char *what)
{
	wr(reg(EV_CMD(gpii)), op << 24);
	for (uint32_t t = 0; t < CMD_TIMEOUT_US; t += POLL_US) {
		if (op == OP_DE_ALLOC ? (rd(reg(SRC_EV_IRQ(gpii))) & 1) != 0 : STATE(rd(ev_cntxt() + CNTXT_CONFIG)) == expect) {
			clear_control_irqs();
			return true;
		}
		sleep_us(POLL_US);
	}
	say("gpi: event ring %s: no answer in 250 ms (config %#x, ev-irq %#x, type-irq %#x)\n", what,
	    rd(ev_cntxt() + CNTXT_CONFIG), rd(reg(SRC_EV_IRQ(gpii))), rd(reg(TYPE_IRQ(gpii))));
	clear_control_irqs();
	return false;
}

/* a channel's context, as gpi_alloc_chan() writes it after ALLOCATE (and after a RESET) */
static void
ch_program(unsigned k)
{
	struct ring *r = &ch_ring[k];
	vm_offset_t c = ch_cntxt(k);

	wr(c + CNTXT_CONFIG, (ELEMENT << 24) | (0u << 14) | ((k == 0 ? DIR_OUT : DIR_IN) << 3) | PROTO_GPI);
	wr(c + CNTXT_R_LENGTH, r->len);
	wr(c + CNTXT_BASE_LSB, (uint32_t)r->pa);
	wr(c + CNTXT_BASE_MSB, (uint32_t)(r->pa >> 32));
	wr(reg(CH_DOORBELL_0(gpii, k)) + 4, (uint32_t)(r->pa >> 32));
	wr(reg(CH_SCRATCH(gpii, k, 0)), ((k ^ 1u) << 16) | (PROTOCOL_I2C << 4) | (bus->seid & 7));
	wr(reg(CH_SCRATCH(gpii, k, 1)), 0);
	wr(reg(CH_SCRATCH(gpii, k, 2)), 0);
	wr(reg(CH_SCRATCH(gpii, k, 3)), 0);
	wr(reg(CH_QOS(gpii, k)), 1);
	r->wp = r->rp = 0;
	hakios_barrier();
}

/* ---- set-up -------------------------------------------------------------------------------------------- */

static bool
memory_get(void)
{
	vm_offset_t cached = 0, uncached;
	vm_size_t size = round_page(MEMORY_BYTES);
	uint64_t pa;

	if (kmem_alloc_contig(kernel_map, &cached, size, 0, 0, 0, KMA_KOBJECT | KMA_ZERO | KMA_DATA,
	    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		say("gpi: no %lu bytes of memory in one piece\n", (unsigned long)size);
		return false;
	}
	pa = kvtophys(cached);
	bzero((void *)cached, size);
	hakios_cache_flush(cached, cached + size);      /* the cached view is written out and never used again */
	uncached = ml_io_map_unmappable((vm_offset_t)pa, size, VM_WIMG_WCOMB);
	if (pa == 0 || uncached == 0) {
		say("gpi: the rings' memory could not be mapped uncached\n");
		return false;
	}
	ev_ring = (struct ring){ (volatile uint8_t *)(uncached + EV_RING_OFF), pa + EV_RING_OFF, EV_RING_LEN, 0, 0 };
	ch_ring[0] = (struct ring){ (volatile uint8_t *)(uncached + TX_RING_OFF), pa + TX_RING_OFF, CH_RING_LEN, 0, 0 };
	ch_ring[1] = (struct ring){ (volatile uint8_t *)(uncached + RX_RING_OFF), pa + RX_RING_OFF, CH_RING_LEN, 0, 0 };
	tx_buf = (volatile uint8_t *)(uncached + TX_BUF_OFF);
	rx_buf = (volatile uint8_t *)(uncached + RX_BUF_OFF);
	tx_buf_pa = pa + TX_BUF_OFF;
	rx_buf_pa = pa + RX_BUF_OFF;
	say("gpi: rings and buffers at physical %#llx (events +%#x, tx +%#x, rx +%#x, data +%#x/+%#x)\n", pa, EV_RING_OFF,
	    TX_RING_OFF, RX_RING_OFF, TX_BUF_OFF, RX_BUF_OFF);
	return true;
}

/* best effort, after a failed set-up: the channels and the event ring given back (bounded, said) */
static void
release(bool channels, bool events)
{
	say("gpi: step: giving GPII %u back\n", gpii);
	if (channels) {
		for (unsigned k = 0; k < 2; k++) {
			uint32_t state = STATE(rd(ch_cntxt(k) + CNTXT_CONFIG));

			if (state == CH_STARTED) {
				(void)ch_command(k, OP_STOP, CH_STOPPED, "STOP");
			}
			if (state != CH_NOT_ALLOCATED) {
				(void)ch_command(k, OP_RESET, CH_ALLOCATED, "RESET");
				(void)ch_command(k, OP_DE_ALLOC, CH_NOT_ALLOCATED, "DE_ALLOC");
			}
		}
	}
	if (events) {
		(void)ev_command(OP_DE_ALLOC, CH_NOT_ALLOCATED, "DE_ALLOC");
	}
}

const char *
hakios_gpi_i2c_start(const struct hakios_gpi_bus *b, unsigned level, int wanted)
{
	int chosen;
	uint32_t m_irq_en;

	if (started) {
		return NULL;
	}
	if (level < HAKIOS_GPI_RUN) {
		return "the GPI path is only surveyed at this level";
	}
	chosen = look(b, level, wanted, true);
	if (chosen == 0) {
		return "the survey said no (see the lines before)";
	}
	gpii = (unsigned)(chosen - 1);
	if (!memory_get()) {
		return "no memory for the rings";
	}

	/* the engine: GSI mode (geni_se_irq_clear, then geni_se_select_gpi_mode) */
	say("gpi: step: engine %#llx to GSI mode (irq clear, SE_IRQ_EN 0, DMA_MODE_EN 1, GSI_EVENT_EN |= 0xf)\n",
	    bus->se_phys);
	wr(se + SE_GSI_EVENT_EN, 0);
	wr(se + SE_M_IRQ_CLEAR, 0xffffffff);
	wr(se + SE_S_IRQ_CLEAR, 0xffffffff);
	wr(se + SE_DMA_TX_IRQ_CLR, 0xffffffff);
	wr(se + SE_DMA_RX_IRQ_CLR, 0xffffffff);
	wr(se + SE_IRQ_EN, 0xffffffff);
	wr(se + SE_IRQ_EN, 0);
	m_irq_en = rd(se + SE_M_IRQ_EN) & ~(M_CMD_DONE_EN | M_TX_FIFO_WATERMARK_EN | M_RX_FIFO_WATERMARK_EN | M_RX_FIFO_LAST_EN);
	wr(se + SE_M_IRQ_EN, m_irq_en);
	wr(se + SE_DMA_MODE_EN, 1);
	wr(se + SE_GSI_EVENT_EN, rd(se + SE_GSI_EVENT_EN) | GSI_EVENTS);
	se_report();

	/* the GPII's interrupts as gpi_config_interrupts(DEFAULT) sets them: IRQ mode, no MSI (the GIC line stays off) */
	say("gpi: step: GPII %u interrupt registers (masks on, IRQ mode, MSI 0, error log 0)\n", gpii);
	update(reg(TYPE_IRQ_MSK(gpii)), 0x7f, TYPE_IRQ_ALL);
	update(reg(SRC_IEOB_IRQ_MSK(gpii)), 1, 1);
	update(reg(SRC_CH_IRQ_MSK(gpii)), 3, 3);
	update(reg(SRC_EV_IRQ_MSK(gpii)), 1, 1);
	update(reg(GLOB_IRQ_EN(gpii)), 0xf, 0xf);
	update(reg(GPII_IRQ_EN(gpii)), 0xf, 0xf);
	wr(reg(MSI_BASE_LSB(gpii)), 0);
	wr(reg(MSI_BASE_MSB(gpii)), 0);
	wr(reg(CNTXT_SCRATCH_0(gpii)), 0);
	wr(reg(CNTXT_SCRATCH_1(gpii)), 0);
	update(reg(INTSET(gpii)), 1, 1);
	wr(reg(ERROR_LOG(gpii)), 0);

	/* the event ring (gpi_alloc_ev_chan) */
	say("gpi: step: GPII %u event ring ALLOCATE\n", gpii);
	if (!ev_command(OP_ALLOCATE, EV_ALLOCATED, "ALLOCATE")) {
		return "the event ring was not allocated";
	}
	wr(ev_cntxt() + CNTXT_CONFIG, (ELEMENT << 24) | (1u << 16) | EV_TYPE_GPI);
	wr(ev_cntxt() + CNTXT_R_LENGTH, ev_ring.len);
	wr(ev_cntxt() + CNTXT_BASE_LSB, (uint32_t)ev_ring.pa);
	wr(ev_cntxt() + CNTXT_BASE_MSB, (uint32_t)(ev_ring.pa >> 32));
	wr(reg(EV_DOORBELL_0(gpii)) + 4, (uint32_t)(ev_ring.pa >> 32));
	wr(ev_cntxt() + CNTXT_INT_MOD, 0);
	wr(ev_cntxt() + CNTXT_MSI_LSB, 0);
	wr(ev_cntxt() + CNTXT_MSI_MSB, 0);
	wr(ev_cntxt() + CNTXT_RP_UPDATE_LSB, 0);
	wr(ev_cntxt() + CNTXT_RP_UPDATE_MSB, 0);
	ev_ring.rp = 0;
	ev_ring.wp = ev_ring.len - ELEMENT;     /* every element but one given to the block */
	hakios_barrier();
	wr(reg(EV_DOORBELL_0(gpii)), (uint32_t)(ev_ring.pa + ev_ring.wp));

	/* both channels (gpi_alloc_chan, then gpi_start_chan) */
	for (unsigned k = 0; k < 2; k++) {
		say("gpi: step: GPII %u channel %u ALLOCATE and context\n", gpii, k);
		if (!ch_command(k, OP_ALLOCATE, CH_ALLOCATED, "ALLOCATE")) {
			release(k > 0, true);
			return "a channel was not allocated";
		}
		ch_program(k);
	}
	for (unsigned k = 0; k < 2; k++) {
		say("gpi: step: GPII %u channel %u START\n", gpii, k);
		if (!ch_command(k, OP_START, CH_STARTED, "START")) {
			release(true, true);
			return "a channel did not start";
		}
	}
	started = true;
	say("gpi: GPII %u ready: tx and rx started, events at %#llx\n", gpii, ev_ring.pa);
	return NULL;
}

/* ---- transfers ----------------------------------------------------------------------------------------- */

static void
tre_put(unsigned k, uint32_t d0, uint32_t d1, uint32_t d2, uint32_t d3)
{
	struct ring *r = &ch_ring[k];
	volatile uint32_t *t = (volatile uint32_t *)(r->va + r->wp);

	t[0] = d0;
	t[1] = d1;
	t[2] = d2;
	t[3] = d3;
	r->wp = (r->wp + ELEMENT) % r->len;
}

static void
doorbell(unsigned k)
{
	hakios_barrier();       /* the TREs are in memory before the block is told */
	wr(reg(CH_DOORBELL_0(gpii, k)), (uint32_t)(ch_ring[k].pa + ch_ring[k].wp));
}

static void
diagnose(const char *what)
{
	say("gpi: %s: engine status %#x m-irq %#x s-irq %#x; GPII type-irq %#x ch-irq %#x ev-irq %#x glob %#x gpii %#x "
	    "error-log %#x\n", what, rd(se + SE_GENI_STATUS), rd(se + SE_M_IRQ_STATUS), rd(se + SE_S_IRQ_STATUS),
	    rd(reg(TYPE_IRQ(gpii))), rd(reg(SRC_CH_IRQ(gpii))), rd(reg(SRC_EV_IRQ(gpii))), rd(reg(GLOB_IRQ_STTS(gpii))),
	    rd(reg(GPII_IRQ_STTS(gpii))), rd(reg(ERROR_LOG(gpii))));
	for (unsigned k = 0; k < 2; k++) {
		say("gpi:   channel %u config %#x rp %#x (ours: wp +%#x rp +%#x of %#llx)\n", k, rd(ch_cntxt(k) + CNTXT_CONFIG),
		    rd(ch_cntxt(k) + CNTXT_RP_LSB), ch_ring[k].wp, ch_ring[k].rp, ch_ring[k].pa);
	}
	say("gpi:   events config %#x rp %#x (ours: rp +%#x wp +%#x of %#llx)\n", rd(ev_cntxt() + CNTXT_CONFIG),
	    rd(ev_cntxt() + CNTXT_RP_LSB), ev_ring.rp, ev_ring.wp, ev_ring.pa);
}

/*
 * The events the block has written since the last look. `want' >= 0: the channel whose completion is waited on;
 * the result: 1 its completion (success), -1 its completion with an error, 0 not yet. QUP notifications (where
 * the engine's errors, a refused address among them, are reported) are said and set *notified.
 */
static int
events_take(int want, bool *notified)
{
	int result = 0;
	unsigned taken = 0;
	uint32_t hw = rd(ev_cntxt() + CNTXT_RP_LSB), base = (uint32_t)ev_ring.pa;

	/* (a read pointer outside the ring is said, never followed; at most one ring's worth is taken per look) */
	if (hw < base || hw >= base + ev_ring.len || (hw - base) % ELEMENT != 0) {
		if (loud()) {
			say("gpi: the event ring's read pointer %#x is outside the ring at %#x\n", hw, base);
		}
		return 0;
	}
	while ((uint32_t)(ev_ring.pa + ev_ring.rp) != hw && taken++ < ev_ring.len / ELEMENT) {
		volatile uint32_t *e = (volatile uint32_t *)(ev_ring.va + ev_ring.rp);
		uint32_t d0, d1, d2, d3, type, chid, code;

		__asm__ volatile ("dmb sy" ::: "memory");
		d0 = e[0];
		d1 = e[1];
		d2 = e[2];
		d3 = e[3];
		type = (d3 >> 16) & 0xff;
		chid = d3 >> 24;
		code = d2 >> 24;
		if (type == EV_XFER_COMPLETE || type == EV_IMMEDIATE) {
			if (chid < 2) {
				ch_ring[chid].rp = ch_ring[chid].wp;    /* (one transaction at a time: everything queued is done) */
			}
			if ((int)chid == want && result == 0) {
				result = (code == CODE_EOT || code == CODE_SUCCESS || code == CODE_EOB) ? 1 : -1;
			}
			if ((int)chid != want || result < 0) {
				if (loud()) {
					say("gpi: event %08x %08x %08x %08x (channel %u, code %u%s)\n", d0, d1, d2, d3, chid, code,
					    (int)chid == want ? "" : ", not waited for");
				}
			}
		} else if (type == EV_QUP_NOTIF) {
			*notified = true;
			if (loud()) {
				say("gpi: QUP notification %08x %08x %08x %08x (status %#x)\n", d0, d1, d2, d3, d0);
			}
		} else if (type != EV_STALE) {
			if (loud()) {
				say("gpi: event of type %#x: %08x %08x %08x %08x\n", type, d0, d1, d2, d3);
			}
		}
		ev_ring.rp = (ev_ring.rp + ELEMENT) % ev_ring.len;
		ev_ring.wp = (ev_ring.wp + ELEMENT) % ev_ring.len;
		hw = rd(ev_cntxt() + CNTXT_RP_LSB);
		if (hw < base || hw >= base + ev_ring.len) {
			break;
		}
	}
	hakios_barrier();
	wr(reg(EV_DOORBELL_0(gpii)), (uint32_t)(ev_ring.pa + ev_ring.wp));
	wr(reg(SRC_IEOB_IRQ_CLR(gpii)), 1);
	return result;
}

static bool
wait_for(unsigned k, const char *what)
{
	bool notified = false;

	for (uint32_t t = 0; t < XFER_TIMEOUT_US; t += POLL_US) {
		int r = events_take((int)k, &notified);

		if (r > 0) {
			return true;
		}
		if (r < 0) {
			if (loud()) {
				diagnose(what);
			}
			return false;
		}
		sleep_us(POLL_US);
	}
	if (loud()) {
		say("gpi: %s: no completion in %u ms%s\n", what, XFER_TIMEOUT_US / 1000,
		    notified ? " (the engine sent a notification: an address nobody acknowledged, or a bus error)" : "");
		diagnose(what);
	}
	return false;
}

/* after a failure: both channels stopped, reset, set up again and started (gpi_terminate_all) */
static bool
recover(void)
{
	bool ok = true, notified = false;

	for (unsigned k = 0; k < 2; k++) {
		if (STATE(rd(ch_cntxt(k) + CNTXT_CONFIG)) == CH_STARTED) {
			(void)ch_command(k, OP_STOP, CH_STOPPED, "STOP");
		}
	}
	for (unsigned k = 0; k < 2; k++) {
		ok = ch_command(k, OP_RESET, CH_ALLOCATED, "RESET") && ok;
		ch_program(k);
	}
	(void)events_take(-1, &notified);         /* (what the reset left in the ring is read and dropped) */
	for (unsigned k = 0; k < 2 && ok; k++) {
		ok = ch_command(k, OP_START, CH_STARTED, "START");
	}
	if (!ok) {
		dead = true;
		say("gpi: the channels could not be restarted: the bus is given up until the next boot\n");
	}
	return ok;
}

bool
hakios_gpi_i2c_xfer(uint8_t addr, const uint8_t *w, unsigned wlen, uint8_t *r, unsigned rlen)
{
	bool notified = false;
	const uint32_t config0 = I2C_T_LOW | (I2C_T_HIGH << 8) | (I2C_T_CYCLE << 16) | (1u << 24) | (1u << 25);

	if (!started || dead || wlen == 0 || wlen > HAKIOS_GPI_MAX_BYTES || rlen > HAKIOS_GPI_MAX_BYTES) {
		return false;
	}
	(void)events_take(-1, &notified);       /* nothing should be pending; whatever is, is said and dropped */

	/* the write: CONFIG0, GO (write; the clock stretched when a read follows), DMA of the bytes */
	for (unsigned i = 0; i < wlen; i++) {
		tx_buf[i] = w[i];
	}
	tre_put(0, config0, 0, I2C_CLK_DIV & 0xfff, TRE_TYPE(TRE_CONFIG0) | TRE_CHAIN);
	tre_put(0, I2C_GO_WRITE | ((uint32_t)addr << 8) | (rlen > 0 ? I2C_GO_STRETCH : 0), 0, wlen,
	    TRE_TYPE(TRE_GO) | TRE_CHAIN);
	tre_put(0, (uint32_t)tx_buf_pa, (uint32_t)(tx_buf_pa >> 32), wlen, TRE_TYPE(TRE_DMA) | TRE_IEOT);
	doorbell(0);
	if (!wait_for(0, "write")) {
		recover();
		return false;
	}
	if (rlen == 0) {
		return true;
	}

	/* the read: GO (read) linked on the tx channel, the DMA of the bytes on the rx channel; rx rung first */
	tre_put(1, (uint32_t)rx_buf_pa, (uint32_t)(rx_buf_pa >> 32), rlen, TRE_TYPE(TRE_DMA) | TRE_IEOT);
	tre_put(0, I2C_GO_READ | ((uint32_t)addr << 8), 0, rlen, TRE_TYPE(TRE_GO) | TRE_LINK);
	doorbell(1);
	doorbell(0);
	if (!wait_for(1, "read")) {
		recover();
		return false;
	}
	for (unsigned i = 0; i < rlen; i++) {
		r[i] = rx_buf[i];
	}
	return true;
}
