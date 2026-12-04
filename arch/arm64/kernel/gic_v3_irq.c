/*
 * Minimal GICv3 support for generic (non-Apple) ARMv8 boards.
 *
 * Open-source XNU has no interrupt controller driver: on Apple hardware that
 * is a kext (AppleInterruptController), and the timer arrives as FIQ. Here
 * everything is a Group 1 IRQ, which is what an EL1 guest gets from a stock
 * hypervisor or from QEMU's virt machine:
 *
 *   - the CPU interface is driven through the ICC_*_EL1 system registers
 *   - the EL1 timer's PPI is routed to the kernel's rtclock: the physical one unless boot-arg
 *     vtimer=1, on the INTID ml_timer_intid() says (boot-arg timer_intid=; 18 physical, 19
 *     virtual on a Qualcomm SoC, whose timer PPIs are not the usual 30 and 27)
 *   - with more than one processor (psci_smp.c), two software-generated
 *     interrupts carry the kernel's signals between them: cpu_signal() and
 *     the order to stop when the system goes back to the boot loader
 *   - a shared peripheral interrupt (SPI, numbers 32 to 1019) is a driver's once it
 *     is attached (gic_v3_spi_attach()): configured, routed to the processor that
 *     attaches it, enabled, and its handler called in interrupt context for each
 *     one that arrives, before it is ended
 *   - any other interrupt that fires is masked (an LPI cannot be, here) and
 *     counted, until a real driver registers a handler for it
 *
 * Every processor has its own CPU interface, redistributor frame and timer,
 * and sets them up for itself (gic_v3_irq_cpu_init(), from PE_init_cpu()).
 *
 * Registers come from the device tree node /arm-io/gic:
 *   reg = <distributor offset, size, redistributor offset, size>
 */
#include <mach/mach_types.h>
#include <kern/debug.h>
#include <kern/simple_lock.h>
#include <kern/misc_protos.h>
#include <os/atomic_private.h>
#include <arm/cpu_data_internal.h>
#include <arm/cpu_internal.h>
#include <arm/machine_cpu.h>
#include <arm/machine_routines.h>
#include <arm/rtclock.h>
#include <arm64/psci_smp.h>
#include <arm64/proc_reg.h>
#include <pexpert/pexpert.h>
#include <pexpert/device_tree.h>
#include <pexpert/arm64/board_config.h>

#if defined(GENERIC_GIC_V3_IRQ)

#define GICD_CTLR               0x0000
#define GICD_CTLR_ENABLE_G1NS   (1u << 1)
#define GICD_CTLR_ARE_NS        (1u << 4)
#define GICD_CTLR_RWP           (1u << 31)
#define GICD_IGROUPR(n)         (0x0080 + 4 * (n))
#define GICD_ISENABLER(n)       (0x0100 + 4 * (n))
#define GICD_ICENABLER(n)       (0x0180 + 4 * (n))
#define GICD_ICPENDR(n)         (0x0280 + 4 * (n))
#define GICD_ICACTIVER(n)       (0x0380 + 4 * (n))
#define GICD_IPRIORITYR(n)      (0x0400 + (n))
#define GICD_ICFGR(n)           (0x0c00 + 4 * (n))
#define GICD_IGRPMODR(n)        (0x0d00 + 4 * (n))
#define GICD_IROUTER(n)         (0x6000 + 8 * (n))
#define GICD_ICENABLERE(n)      (0x1400 + 4 * (n))  /* the extended SPIs', from GIC_INTID_ESPI_MIN on */
#define GICD_SIZE_LEAST         0x10000     /* every register above lies in the first 64 KB */

#define GICR_FRAME_SIZE         0x20000     /* RD_base + SGI_base per CPU */
#define GICR_TYPER              0x0008
#define GICR_TYPER_LAST         (1u << 4)
#define GICR_TYPER_VLPIS        (1u << 1)   /* GICv4: two more 64 KB frames (VLPI_base, reserved) */
#define GICR_WAKER              0x0014
#define GICR_WAKER_PROCSLEEP    (1u << 1)
#define GICR_WAKER_CHILDASLEEP  (1u << 2)
#define GICR_SGI_BASE           0x10000
#define GICR_IGROUPR0           (GICR_SGI_BASE + 0x0080)
#define GICR_ISENABLER0         (GICR_SGI_BASE + 0x0100)
#define GICR_ICENABLER0         (GICR_SGI_BASE + 0x0180)
#define GICR_ISPENDR0           (GICR_SGI_BASE + 0x0200)
#define GICR_ISACTIVER0         (GICR_SGI_BASE + 0x0300)
#define GICR_ICPENDR0           (GICR_SGI_BASE + 0x0280)
#define GICR_ICACTIVER0         (GICR_SGI_BASE + 0x0380)
#define GICR_IPRIORITYR(n)      (GICR_SGI_BASE + 0x0400 + (n))
#define GICR_IGRPMODR0          (GICR_SGI_BASE + 0x0d00)

#define GIC_SGI_SIGNAL          0           /* cpu_signal(): another processor wants this one's attention */
#define GIC_SGI_STOP            1           /* psci_smp_stop_here(): the system is going back to the boot loader */
#define GIC_SGI_PROBE           2           /* gic_v3_irq_probe(): sent to itself, taken as an unowned one (masked) */
#define GIC_INTID_VTIMER        gic_timer_intid /* the EL1 timer's PPI (ml_timer_intid()) */
#define GIC_INTID_SPI_MIN       32
#define GIC_INTID_SPURIOUS_MIN  1020
#define GIC_INTID_SPURIOUS_MOST 1023        /* 1020 to 1023 are no interrupt; above them there are others */
#define GIC_INTID_ESPI_MIN      4096        /* extended SPIs (GICv3.1): 4096 to 5119 */
#define GIC_SPI_MOST            48          /* attached at a time */
#define GIC_PRIORITY_DEFAULT    0xa0

static vm_offset_t gicd_base, gicr_base;
extern uint32_t ml_timer_intid(void);   /* osfmk/arm64/machine_routines.c */
extern int ml_timer_physical(void);
static uint32_t gic_timer_intid = 27;   /* set by gic_v3_irq_cpu_init() before the timer is enabled */
#define GICD_TYPER              0x0004  /* [4:0] ITLinesNumber: SPIs up to 32 * (N + 1) - 1 */
#define GICD_TYPER_ESPI         (1u << 8)   /* extended SPIs, up to 32 * (ESPI_range [31:27] + 1) + 4095 */
static uint32_t gic_intid_most = 1019;  /* the last INTID the distributor has, from GICD_TYPER */
static uint32_t gic_espi_most;          /* ... and the last extended SPI; 0: it has none */
static vm_size_t   gicr_size;
static vm_offset_t gicr_cpu_base[MAX_CPUS]; /* each processor's redistributor frame */

/*
 * Acknowledged, not yet EOI'd; 0: none. The signal between processors is interrupt 0 and reads
 * as 0 from ICC_IAR1_EL1, hence the mark: without it a core switched off in the middle of that
 * signal (which is where every core but one is during a panic) kept it active, and with the
 * active priority still set in its CPU interface the next kernel on that core saw no interrupt
 * at all.
 */
#define GIC_IAR_TAKEN           (1ULL << 63)
static uint64_t gic_active_iar[MAX_CPUS];
uint64_t        gic_unhandled_count;
uint32_t        gic_last_unhandled;

/* Bring-up probe (gic_v3_irq_probe()): what the handler has taken, all processors together */
static uint64_t gic_probe_irqs, gic_probe_vtimer, gic_probe_sgi;
extern void loader_log_line(const char *line);

/*
 * The attached SPIs. A slot is filled before its interrupt is enabled and emptied after it has
 * been disabled and no handler of it runs any more (busy), so the handler path reads the table
 * without a lock.
 */
struct gic_spi {
	uint32_t intid;                     /* 0: a free slot */
	void   (*handler)(void *context, uint32_t intid);
	void    *context;
	uint32_t busy;                      /* handlers of it running now */
	uint64_t count;
};
static struct gic_spi gic_spi[GIC_SPI_MOST];
static decl_simple_lock_data(, gic_spi_lock);

void gic_v3_irq_cpu_init(void);
void gic_v3_irq_quiesce(void);
kern_return_t gic_v3_spi_attach(uint32_t intid, bool edge, void (*handler)(void *context, uint32_t intid), void *context);
void gic_v3_spi_mask(uint32_t intid);
void gic_v3_spi_unmask(uint32_t intid);
void gic_v3_spi_detach(uint32_t intid);
uint64_t gic_v3_spi_count(uint32_t intid);
void gic_v3_irq_cpu_shutdown(void);
void gic_v3_irq_signal(uint32_t phys_id);
void gic_v3_irq_signal_stop(uint32_t phys_id);

static inline uint32_t
gic_read32(vm_offset_t addr)
{
	return *(volatile uint32_t *)addr;
}

static inline void
gic_write32(vm_offset_t addr, uint32_t value)
{
	*(volatile uint32_t *)addr = value;
}

static void
gic_mask(uint32_t intid)
{
	if (intid < 32) {
		gic_write32(gicr_cpu_base[cpu_number()] + GICR_ICENABLER0, 1u << intid);
	} else if (intid < GIC_INTID_SPURIOUS_MIN) {
		gic_write32(gicd_base + GICD_ICENABLER(intid / 32), 1u << (intid % 32));
	} else if (intid >= GIC_INTID_ESPI_MIN && intid <= gic_espi_most) {
		gic_write32(gicd_base + GICD_ICENABLERE((intid - GIC_INTID_ESPI_MIN) / 32), 1u << (intid % 32));
	}
	/*
	 * (an extended SPI has registers of its own, which only a distributor that says it has extended SPIs has. An LPI
	 * the firmware left enabled is switched on in a table in memory, not in the distributor: it is only counted.)
	 */
}

/*
 * A software-generated interrupt for the processor with that MPIDR (its two
 * low affinity fields, as in the device tree's "reg").
 * ICC_SGI1R_EL1: Aff1 in [23:16], the interrupt in [27:24], and in [15:0] a
 * bit for every Aff0 addressed within the range of sixteen RS in [47:44] says.
 */
static void
gic_send_sgi(uint32_t phys_id, uint32_t sgi)
{
	uint64_t aff0 = phys_id & 0xff, aff1 = (phys_id >> 8) & 0xff, aff2 = (phys_id >> 16) & 0xff;

	/* (Aff2 in [39:32]: cluster affinity level 2) */
	/* (an Aff0 of 16 or more: its range of sixteen in RS, else the signal goes to another core, or to none) */
	__builtin_arm_wsr64("ICC_SGI1R_EL1", ((aff0 >> 4) << 44) | ((uint64_t)sgi << 24) | (aff2 << 32) | (aff1 << 16) |
	    (1ULL << (aff0 & 15)));
	__builtin_arm_isb(ISB_SY);
}

/* The platform's half of cpu_signal(): interrupt that processor (GenericARMCPU::signalCPU()). */
void
gic_v3_irq_signal(uint32_t phys_id)
{
	gic_send_sgi(phys_id, GIC_SGI_SIGNAL);
}

void
gic_v3_irq_signal_stop(uint32_t phys_id)
{
	gic_send_sgi(phys_id, GIC_SGI_STOP);
}

/* An SPI that a driver has attached: its handler called. false: nobody has it. */
static bool
gic_spi_handle(uint32_t intid)
{
	for (unsigned i = 0; i < GIC_SPI_MOST; i++) {
		struct gic_spi *spi = &gic_spi[i];

		if (os_atomic_load(&spi->intid, acquire) == intid) {
			/*
			 * (sequentially consistent, as gic_v3_spi_detach()'s two: each side writes one word and then
			 * reads the other's, and with acquire and release alone both reads may come before the other
			 * side's write -- the handler called after detach has returned)
			 */
			os_atomic_inc(&spi->busy, seq_cst);
			if (os_atomic_load(&spi->intid, seq_cst) == intid) {
				spi->count++;
				spi->handler(spi->context, intid);
			}
			os_atomic_dec(&spi->busy, release);
			return true;
		}
	}
	return false;
}

static void
gic_distributor_settle(void)
{
	while (gic_read32(gicd_base + GICD_CTLR) & GICD_CTLR_RWP) {
		/* wait for the change to take effect */
	}
}

void
gic_v3_spi_mask(uint32_t intid)
{
	if (gicd_base != 0 && intid >= GIC_INTID_SPI_MIN && intid < GIC_INTID_SPURIOUS_MIN) {
		gic_write32(gicd_base + GICD_ICENABLER(intid / 32), 1u << (intid % 32));
		gic_distributor_settle();
	}
}

void
gic_v3_spi_unmask(uint32_t intid)
{
	if (gicd_base != 0 && intid >= GIC_INTID_SPI_MIN && intid < GIC_INTID_SPURIOUS_MIN) {
		gic_write32(gicd_base + GICD_ISENABLER(intid / 32), 1u << (intid % 32));
	}
}

/*
 * A driver takes an SPI: edge- or level-triggered, Group 1, the default priority, routed to the
 * processor this runs on, and enabled. The handler runs in interrupt context, with interrupts off,
 * before the interrupt is ended; for a level-triggered one it has to quiet the source or mask the
 * interrupt (gic_v3_spi_mask()). Thread context.
 */
kern_return_t
gic_v3_spi_attach(uint32_t intid, bool edge, void (*handler)(void *context, uint32_t intid), void *context)
{
	uint64_t mpidr = __builtin_arm_rsr64("MPIDR_EL1");
	struct gic_spi *slot = NULL;
	uint32_t config;

	if (gicd_base == 0 || intid < GIC_INTID_SPI_MIN || intid >= GIC_INTID_SPURIOUS_MIN || intid > gic_intid_most ||
	    handler == NULL) {
		return KERN_INVALID_ARGUMENT;   /* (past the distributor's lines: never raised, and its registers ignore writes) */
	}
	simple_lock(&gic_spi_lock, LCK_GRP_NULL);
	for (unsigned i = 0; i < GIC_SPI_MOST; i++) {
		if (gic_spi[i].intid == intid) {
			simple_unlock(&gic_spi_lock);
			return KERN_NAME_EXISTS;
		}
		if (slot == NULL && gic_spi[i].intid == 0 && gic_spi[i].busy == 0) {
			slot = &gic_spi[i];
		}
	}
	if (slot == NULL) {
		simple_unlock(&gic_spi_lock);
		return KERN_RESOURCE_SHORTAGE;
	}
	slot->handler = handler;
	slot->context = context;
	slot->count = 0;
	os_atomic_store(&slot->intid, intid, release);

	/*
	 * (the group, its mode and the trigger are bits in words that 32, or 16, interrupts share: read, changed and written
	 * back under the lock, so that two drivers attaching at once on two processors do not undo each other's)
	 */
	gic_v3_spi_mask(intid);
	gic_write32(gicd_base + GICD_ICPENDR(intid / 32), 1u << (intid % 32));
	gic_write32(gicd_base + GICD_ICACTIVER(intid / 32), 1u << (intid % 32));
	gic_write32(gicd_base + GICD_IGROUPR(intid / 32), gic_read32(gicd_base + GICD_IGROUPR(intid / 32)) | 1u << (intid % 32));
	gic_write32(gicd_base + GICD_IGRPMODR(intid / 32), gic_read32(gicd_base + GICD_IGRPMODR(intid / 32)) & ~(1u << (intid % 32)));
	*(volatile uint8_t *)(gicd_base + GICD_IPRIORITYR(intid)) = GIC_PRIORITY_DEFAULT;
	config = gic_read32(gicd_base + GICD_ICFGR(intid / 16)) & ~(3u << (intid % 16 * 2));
	gic_write32(gicd_base + GICD_ICFGR(intid / 16), config | (edge ? 2u : 0u) << (intid % 16 * 2));
	/* GICD_IROUTER: Aff3 in [39:32], Aff2.Aff1.Aff0 in [23:0]; bit 31 (any processor) clear */
	*(volatile uint64_t *)(gicd_base + GICD_IROUTER(intid)) = (mpidr & 0xff00000000ull) | (mpidr & 0xffffff);
	simple_unlock(&gic_spi_lock);
	gic_distributor_settle();
	gic_v3_spi_unmask(intid);
	return KERN_SUCCESS;
}

/* ... and gives it back: disabled, nothing pending, and no handler of it running when this returns. */
void
gic_v3_spi_detach(uint32_t intid)
{
	gic_v3_spi_mask(intid);
	if (gicd_base != 0 && intid >= GIC_INTID_SPI_MIN && intid < GIC_INTID_SPURIOUS_MIN) {
		gic_write32(gicd_base + GICD_ICPENDR(intid / 32), 1u << (intid % 32));
	}
	for (unsigned i = 0; i < GIC_SPI_MOST; i++) {
		if (gic_spi[i].intid == intid) {
			os_atomic_store(&gic_spi[i].intid, 0, seq_cst);
			while (os_atomic_load(&gic_spi[i].busy, seq_cst) != 0) {
				/* a handler of it on another processor is finishing */
			}
		}
	}
}

/* How many have arrived since it was attached. */
uint64_t
gic_v3_spi_count(uint32_t intid)
{
	for (unsigned i = 0; i < GIC_SPI_MOST; i++) {
		if (gic_spi[i].intid == intid) {
			return gic_spi[i].count;
		}
	}
	return 0;
}

static void
gic_irq_handler(__unused void *target, __unused void *refCon, __unused void *nub, __unused int source)
{
	int cpu = cpu_number();

	for (;;) {
		uint64_t iar = __builtin_arm_rsr64("ICC_IAR1_EL1");
		uint32_t intid = (uint32_t)(iar & 0xffffff);

		/*
		 * (only 1020 to 1023 mean there is nothing to take: an extended SPI or an LPI above them has
		 * been acknowledged like any other interrupt, and left without its end it would hold off
		 * everything of its priority and below -- the timer and the signals between processors)
		 */
		if (intid >= GIC_INTID_SPURIOUS_MIN && intid <= GIC_INTID_SPURIOUS_MOST) {
			break;
		}
		gic_active_iar[cpu] = iar | GIC_IAR_TAKEN;

		{
			/* bring-up probe: counted, and the first one and a storm said once each */
			uint64_t n = os_atomic_inc(&gic_probe_irqs, relaxed);

			if (intid == GIC_INTID_VTIMER) {
				os_atomic_inc(&gic_probe_vtimer, relaxed);
			} else if (intid == GIC_SGI_PROBE) {
				os_atomic_inc(&gic_probe_sgi, relaxed);
			}
			if (n == 1 || n == 100000) {
				char line[96];

				snprintf(line, sizeof(line), "hakios: irq %s: intid %u on cpu %d\n",
				    n == 1 ? "first" : "100000th", intid, cpu);
				loader_log_line(line);
			}
		}

		if (intid == GIC_INTID_VTIMER) {
			/* same sequence as the FIQ path in sleh_fiq() */
			getCpuDatap()->cpu_decrementer = -1; /* Large */
			rtclock_intr(TRUE);
		} else if (intid == GIC_SGI_SIGNAL) {
			cpu_signal_handler();
		} else if (intid == GIC_SGI_STOP) {
			/* comes back only if nobody has in fact asked for that */
			psci_smp_stop_here();
		} else if (intid >= GIC_INTID_SPI_MIN && gic_spi_handle(intid)) {
			/* a driver's */
		} else {
			/* nobody owns this interrupt yet: keep it from storming */
			gic_mask(intid);
			gic_unhandled_count++;
			gic_last_unhandled = intid;
		}

		__builtin_arm_wsr64("ICC_EOIR1_EL1", iar);
		__builtin_arm_isb(ISB_SY);
		gic_active_iar[cpu] = 0;
	}
}

/*
 * Leave the controller in a state another environment can take over from:
 * finish any interrupt that this processor acknowledged but did not complete.
 * Used when control goes back to the boot loader (see loader_return.c), and
 * by a processor that is about to be switched off for that (psci_smp.c).
 */
void
gic_v3_irq_quiesce(void)
{
	int cpu;

	if (gicd_base == 0) {
		return;         /* as early as this there is no interrupt, nor a cpu number to ask for */
	}
	cpu = cpu_number();
	/* (what drivers had of the shared interrupts goes with this kernel: none of them may fire under the loader) */
	for (unsigned i = 0; i < GIC_SPI_MOST; i++) {
		uint32_t intid = gic_spi[i].intid;

		if (intid != 0) {
			gic_write32(gicd_base + GICD_ICENABLER(intid / 32), 1u << (intid % 32));
		}
	}
	if (gic_active_iar[cpu] != 0) {
		__builtin_arm_wsr64("ICC_EOIR1_EL1", gic_active_iar[cpu] & ~GIC_IAR_TAKEN);
		__builtin_arm_isb(ISB_SY);
		gic_active_iar[cpu] = 0;
	}
}

/*
 * This processor is leaving for good: the firmware is about to be asked to switch it off
 * (psci_smp_cpu_off(), and the boot processor in the loader's stub when the kernel has a core of
 * its own). Nothing may be left that could interrupt it. The redistributor outlives the core, and
 * so does what is pending in it: the "stop" signal that reached a core whose interrupts were off
 * (every core is in that state while another one panics), or its timer. A core asked to go with
 * an interrupt pending and the CPU interface still passing it on does not go cleanly, and the
 * next kernel that is started on it hangs.
 */
void
gic_v3_irq_cpu_shutdown(void)
{
	vm_offset_t gicr;

	if (gicd_base == 0) {
		return;
	}
	gic_v3_irq_quiesce();
	gicr = gicr_cpu_base[cpu_number()];
	if (gicr != 0) {
		gic_write32(gicr + GICR_ICENABLER0, 0xffffffffu);
		gic_write32(gicr + GICR_ICPENDR0, 0xffffffffu);
		gic_write32(gicr + GICR_ICACTIVER0, 0xffffffffu);
	}
	__builtin_arm_wsr64("ICC_IGRPEN1_EL1", 0);
	__builtin_arm_isb(ISB_SY);
}

/* the distance between redistributors when the device tree gives one (redistributor-stride), else 0 */
static uint64_t gicr_stride;

static vm_offset_t
gic_find_redistributor(void)
{
	uint64_t mpidr = __builtin_arm_rsr64("MPIDR_EL1");
	/* GICR_TYPER[63:32] packs Aff3.Aff2.Aff1.Aff0 */
	uint32_t affinity = (uint32_t)(((mpidr >> 32) & 0xff) << 24 | (mpidr & 0xffffff));

	/* (by the distance from the start: a sum of addresses could wrap around) */
	for (vm_size_t at = 0; gicr_size >= GICR_FRAME_SIZE && at <= gicr_size - GICR_FRAME_SIZE;) {
		uint64_t typer = *(volatile uint64_t *)(gicr_base + at + GICR_TYPER);
		vm_size_t step;

		if ((uint32_t)(typer >> 32) == affinity) {
			return gicr_base + at;
		}
		if (typer & GICR_TYPER_LAST) {
			break;
		}
		step = gicr_stride ? gicr_stride : (typer & GICR_TYPER_VLPIS) ? 2 * GICR_FRAME_SIZE : GICR_FRAME_SIZE;
		if (step > gicr_size - at) {
			break;
		}
		at += step;
	}
	panic("gic: no redistributor for MPIDR 0x%llx", mpidr);
}

/* Per-CPU bring-up: every processor calls this for itself, the boot processor first. */
void
gic_v3_irq_cpu_init(void)
{
	int cpu = cpu_number();
	vm_offset_t gicr;
	uint32_t mine, grp;

	gic_timer_intid = ml_timer_intid();
	mine = 1u << GIC_INTID_VTIMER;

	/*
	 * (the device tree's node is read once, by the boot processor; the rest is done every time a
	 * processor comes up, also one that the firmware switched off (gic_v3_irq_cpu_shutdown()) and
	 * has started again: its CPU interface and its redistributor were left with everything off)
	 */
	if (gicd_base == 0) {
		DTEntry entry;
		void const *prop;
		unsigned int prop_size;

		if (SecureDTLookupEntry(NULL, "/arm-io/gic", &entry) != kSuccess ||
		    SecureDTGetProperty(entry, "reg", &prop, &prop_size) != kSuccess ||
		    prop_size < 4 * sizeof(uint64_t)) {
			panic("gic: no usable /arm-io/gic node in the device tree");
		}
		uint64_t const *reg = prop;
		uint64_t soc_base = pe_arm_get_soc_base_phys(), gicd_phys, gicr_phys, end;

		/*
		 * (a distributor smaller than its registers, or a place that wraps around, is refused rather than
		 * written past; a stride that is not a whole number of 64 KB frames, at least the two every
		 * redistributor has, would have the walk read in the middle of frames: it is not used)
		 */
		if (reg[1] < GICD_SIZE_LEAST || __builtin_add_overflow(soc_base, reg[0], &gicd_phys) ||
		    __builtin_add_overflow(gicd_phys, reg[1], &end) || __builtin_add_overflow(soc_base, reg[2], &gicr_phys) ||
		    __builtin_add_overflow(gicr_phys, reg[3], &end)) {
			panic("gic: the device tree's /arm-io/gic reg is unusable: distributor 0x%llx size 0x%llx, "
			    "redistributors 0x%llx size 0x%llx", reg[0], reg[1], reg[2], reg[3]);
		}
		simple_lock_init(&gic_spi_lock, 0);
		gicd_base = ml_io_map(gicd_phys, reg[1]);
		gicr_base = ml_io_map(gicr_phys, reg[3]);
		gicr_size = reg[3];
		if (SecureDTGetProperty(entry, "redistributor-stride", &prop, &prop_size) == kSuccess &&
		    prop_size >= sizeof(uint64_t)) {
			uint64_t stride = *(uint64_t const *)prop;

			if (stride == 0 || (stride % 0x10000 == 0 && stride >= GICR_FRAME_SIZE)) {
				gicr_stride = stride;
			} else {
				kprintf("gic: redistributor-stride 0x%llx is not a multiple of 64 KB of at least 128 KB: not used\n",
				    stride);
			}
		}
		if (gicd_base == 0 || gicr_base == 0) {
			panic("gic: cannot map the distributor/redistributor");
		}
		{
			uint32_t typer = gic_read32(gicd_base + GICD_TYPER), lines = typer & 0x1f, most = 32 * (lines + 1) - 1;

			gic_intid_most = most < GIC_INTID_SPURIOUS_MIN - 1 ? most : GIC_INTID_SPURIOUS_MIN - 1;
			if (typer & GICD_TYPER_ESPI) {
				gic_espi_most = GIC_INTID_ESPI_MIN - 1 + 32 * ((typer >> 27) + 1);
			}
		}
	}

	/* System-register CPU interface */
	__builtin_arm_wsr64("ICC_SRE_EL1", __builtin_arm_rsr64("ICC_SRE_EL1") | 1);
	__builtin_arm_isb(ISB_SY);

	/* (where its redistributor is does not change: looked for once) */
	if (gicr_cpu_base[cpu] == 0) {
		gicr_cpu_base[cpu] = gic_find_redistributor();
	}
	gicr = gicr_cpu_base[cpu];

	uint32_t waker = gic_read32(gicr + GICR_WAKER);
	if (waker & (GICR_WAKER_PROCSLEEP | GICR_WAKER_CHILDASLEEP)) {
		gic_write32(gicr + GICR_WAKER, waker & ~GICR_WAKER_PROCSLEEP);
		while (gic_read32(gicr + GICR_WAKER) & GICR_WAKER_CHILDASLEEP) {
			/* spin until the redistributor is awake */
		}
	}

	/*
	 * The timer's PPI: a pending or active state left by the firmware or an earlier kernel
	 * would keep it from ever being taken again, and every timed wait would then sleep forever.
	 */
	gic_write32(gicr + GICR_ICACTIVER0, 1u << GIC_INTID_VTIMER);
	gic_write32(gicr + GICR_ICPENDR0, 1u << GIC_INTID_VTIMER);

	/*
	 * The interrupts between processors, where there is more than one. A core that an earlier
	 * kernel switched off in the middle of one (a return to the boot loader, started again
	 * since) may still have it marked active, and would then never see another.
	 */
	if (ml_get_cpu_count() > 1) {
		uint32_t sgis = (1u << GIC_SGI_SIGNAL) | (1u << GIC_SGI_STOP);

		gic_write32(gicr + GICR_ICACTIVER0, sgis);
		gic_write32(gicr + GICR_ICPENDR0, sgis);        /* ... or one that it never took */
		*(volatile uint8_t *)(gicr + GICR_IPRIORITYR(GIC_SGI_SIGNAL)) = GIC_PRIORITY_DEFAULT;
		*(volatile uint8_t *)(gicr + GICR_IPRIORITYR(GIC_SGI_STOP)) = GIC_PRIORITY_DEFAULT;
		mine |= sgis;
	}

	/* The timer's PPI (and those): Group 1 (IRQ), default priority, enabled */
	gic_write32(gicr + GICR_IGROUPR0, gic_read32(gicr + GICR_IGROUPR0) | mine);
	gic_write32(gicr + GICR_IGRPMODR0, gic_read32(gicr + GICR_IGRPMODR0) & ~mine);
	*(volatile uint8_t *)(gicr + GICR_IPRIORITYR(GIC_INTID_VTIMER)) = GIC_PRIORITY_DEFAULT;
	gic_write32(gicr + GICR_ISENABLER0, mine);

	/*
	 * Read back: a Group 0 (Secure) PPI is the firmware's, its group bit reads as 0 and ignores the
	 * write, and the interrupt never reaches the Group 1 handler here. Said on every processor where
	 * that is so, and once for the first one where it is not.
	 */
	grp = gic_read32(gicr + GICR_IGROUPR0);
	{
		static bool said_ok;
		char line[160];

		if (!(grp & (1u << GIC_INTID_VTIMER))) {
			snprintf(line, sizeof(line), "hakios: gic: cpu %d: timer intid %u is NOT Group 1 after the write (igrp0 0x%x "
			    "grpmod0 0x%x): firmware-owned, it will not arrive\n", cpu, GIC_INTID_VTIMER, grp,
			    gic_read32(gicr + GICR_IGRPMODR0));
			loader_log_line(line);
		} else if (!said_ok) {
			said_ok = true;
			snprintf(line, sizeof(line), "hakios: gic: cpu %d: timer intid %u (%s) is Group 1 (igrp0 0x%x)\n", cpu,
			    GIC_INTID_VTIMER, ml_timer_physical() ? "physical" : "virtual", grp);
			loader_log_line(line);
		}
	}

	/* Distributor: affinity routing, Group 1 enabled (normally already so) */
	uint32_t ctlr = gic_read32(gicd_base + GICD_CTLR);
	if ((ctlr & (GICD_CTLR_ENABLE_G1NS | GICD_CTLR_ARE_NS)) != (GICD_CTLR_ENABLE_G1NS | GICD_CTLR_ARE_NS)) {
		gic_write32(gicd_base + GICD_CTLR, ctlr | GICD_CTLR_ENABLE_G1NS | GICD_CTLR_ARE_NS);
		while (gic_read32(gicd_base + GICD_CTLR) & GICD_CTLR_RWP) {
			/* wait for the write to take effect */
		}
	}

	/*
	 * CPU interface: accept all priorities, no preemption grouping, Group 1 on. And no priority
	 * active: a core that the firmware switches off and on again need not lose that, and a
	 * kernel that left in the middle of an interrupt without ending it would leave this one
	 * waiting for an end that never comes.
	 */
	__builtin_arm_wsr64("ICC_AP1R0_EL1", 0);
	__builtin_arm_wsr64("ICC_PMR_EL1", 0xff);
	__builtin_arm_wsr64("ICC_BPR1_EL1", 0);
	/* EOImode off: an interrupt is ended by the write to ICC_EOIR1 alone (as pe_fiq.c sets it) */
	__builtin_arm_wsr64("ICC_CTLR_EL1", __builtin_arm_rsr64("ICC_CTLR_EL1") & ~2ULL);
	__builtin_arm_wsr64("ICC_IGRPEN1_EL1", 1);
	__builtin_arm_isb(ISB_SY);

	ml_install_interrupt_handler(NULL, 0, NULL, gic_irq_handler, NULL);
	kprintf("gic: v3, distributor %p, cpu %d's redistributor %p, %s timer on INTID %u\n",
	    (void *)gicd_base, cpu, (void *)gicr, ml_timer_physical() ? "physical" : "virtual", GIC_INTID_VTIMER);
}

/*
 * Bring-up probe, from kernel_bootstrap_thread() right after spllo(): do interrupts reach this
 * processor? It says what the CPU interface, the redistributor and the virtual timer hold, sends
 * itself a software interrupt, waits about a second by the counter (not delay(), which needs the
 * timer), and says what the handler took meanwhile. The last line is short: the loader watching
 * from another core shows only the last 240 bytes of the log.
 */
void gic_v3_irq_probe(const char *where);

static void
gic_probe_state(const char *where, const char *when)
{
	char line[480];
	int cpu = cpu_number();
	vm_offset_t gicr = gicr_cpu_base[cpu];
	int phys = ml_timer_physical();
	uint64_t cnt = phys ? __builtin_arm_rsr64("CNTPCT_EL0") : __builtin_arm_rsr64("CNTVCT_EL0");
	uint64_t cval = phys ? __builtin_arm_rsr64("CNTP_CVAL_EL0") : __builtin_arm_rsr64("CNTV_CVAL_EL0");
	uint64_t tctl = phys ? __builtin_arm_rsr64("CNTP_CTL_EL0") : __builtin_arm_rsr64("CNTV_CTL_EL0");

	snprintf(line, sizeof(line), "hakios: irq probe %s, %s: cpu %d mpidr 0x%llx daif 0x%llx intr %d preempt %d | "
	    "%s_ctl 0x%llx cval-cnt %lld frq %llu rtcPop %llu dec %u | icc ctlr 0x%llx pmr 0x%llx rpr 0x%llx "
	    "hppir1 0x%llx igrpen1 0x%llx ap1r0 0x%llx bpr1 0x%llx sre 0x%llx\n", where, when, cpu,
	    __builtin_arm_rsr64("MPIDR_EL1"), __builtin_arm_rsr64("DAIF"), (int)ml_get_interrupts_enabled(),
	    get_preemption_level(), phys ? "cntp" : "cntv", tctl, (long long)(cval - cnt),
	    __builtin_arm_rsr64("CNTFRQ_EL0"), getCpuDatap()->rtcPop, getCpuDatap()->cpu_decrementer,
	    __builtin_arm_rsr64("ICC_CTLR_EL1"), __builtin_arm_rsr64("ICC_PMR_EL1"), __builtin_arm_rsr64("ICC_RPR_EL1"),
	    __builtin_arm_rsr64("ICC_HPPIR1_EL1"), __builtin_arm_rsr64("ICC_IGRPEN1_EL1"),
	    __builtin_arm_rsr64("ICC_AP1R0_EL1"), __builtin_arm_rsr64("ICC_BPR1_EL1"), __builtin_arm_rsr64("ICC_SRE_EL1"));
	loader_log_line(line);
	snprintf(line, sizeof(line), "hakios: irq probe %s, %s: gicr %p waker 0x%x isen0 0x%x ispend0 0x%x isact0 0x%x "
	    "igrp0 0x%x grpmod0 0x%x prio%u 0x%x | gicd ctlr 0x%x | irqs %llu timer %llu sgi %llu unhandled %llu last %u\n",
	    where, when, (void *)gicr, gic_read32(gicr + GICR_WAKER), gic_read32(gicr + GICR_ISENABLER0),
	    gic_read32(gicr + GICR_ISPENDR0), gic_read32(gicr + GICR_ISACTIVER0), gic_read32(gicr + GICR_IGROUPR0),
	    gic_read32(gicr + GICR_IGRPMODR0), GIC_INTID_VTIMER, *(volatile uint8_t *)(gicr + GICR_IPRIORITYR(GIC_INTID_VTIMER)),
	    gic_read32(gicd_base + GICD_CTLR), os_atomic_load(&gic_probe_irqs, relaxed),
	    os_atomic_load(&gic_probe_vtimer, relaxed), os_atomic_load(&gic_probe_sgi, relaxed), gic_unhandled_count,
	    gic_last_unhandled);
	loader_log_line(line);
}

void
gic_v3_irq_probe(const char *where)
{
	char line[200];
	vm_offset_t gicr;
	uint64_t irqs0, vtimer0, sgi0, frq, start, now, spins = 0, ctl, daif;
	uint32_t bit = 1u << GIC_SGI_PROBE, v = 1u << GIC_INTID_VTIMER;
	uint32_t en, pend, act, grp;
	int phys = ml_timer_physical();

	if (gicd_base == 0 || gicr_cpu_base[cpu_number()] == 0) {
		loader_log_line("hakios: irq probe: the GIC is not set up on this processor\n");
		return;
	}
	gicr = gicr_cpu_base[cpu_number()];
	gic_probe_state(where, "before");
	irqs0 = os_atomic_load(&gic_probe_irqs, relaxed);
	vtimer0 = os_atomic_load(&gic_probe_vtimer, relaxed);
	sgi0 = os_atomic_load(&gic_probe_sgi, relaxed);

	/* a software interrupt to itself, Group 1 and enabled (the handler masks it again, as nobody's) */
	gic_write32(gicr + GICR_IGROUPR0, gic_read32(gicr + GICR_IGROUPR0) | bit);
	gic_write32(gicr + GICR_IGRPMODR0, gic_read32(gicr + GICR_IGRPMODR0) & ~bit);
	*(volatile uint8_t *)(gicr + GICR_IPRIORITYR(GIC_SGI_PROBE)) = GIC_PRIORITY_DEFAULT;
	gic_write32(gicr + GICR_ISENABLER0, bit);
	__builtin_arm_dsb(DSB_SY);
	gic_send_sgi((uint32_t)(__builtin_arm_rsr64("MPIDR_EL1") & 0xffffff), GIC_SGI_PROBE);

	/* about a second by the counter, with a bound on the turns in case the counter stands still */
	frq = __builtin_arm_rsr64("CNTFRQ_EL0");
	if (frq == 0) {
		frq = 19200000;
	}
	start = __builtin_arm_rsr64("CNTVCT_EL0");
	do {
		__builtin_arm_isb(ISB_SY);
		now = __builtin_arm_rsr64("CNTVCT_EL0");
	} while (now - start < frq && ++spins < (1ULL << 27));

	gic_probe_state(where, "after");
	ctl = phys ? __builtin_arm_rsr64("CNTP_CTL_EL0") : __builtin_arm_rsr64("CNTV_CTL_EL0");
	daif = __builtin_arm_rsr64("DAIF");
	en = gic_read32(gicr + GICR_ISENABLER0) & v;
	pend = gic_read32(gicr + GICR_ISPENDR0) & v;
	act = gic_read32(gicr + GICR_ISACTIVER0) & v;
	grp = gic_read32(gicr + GICR_IGROUPR0) & v;
	snprintf(line, sizeof(line), "hakios: irq probe %s: %llu ms: irqs +%llu timer +%llu sgi +%llu | %s en%d im%d st%d | "
	    "ppi%u en%d pd%d ac%d g%d | I%d pmr %llx rpr %llx grp1 %llu gicd %x\n", where,
	    (now - start) * 1000 / frq, os_atomic_load(&gic_probe_irqs, relaxed) - irqs0,
	    os_atomic_load(&gic_probe_vtimer, relaxed) - vtimer0, os_atomic_load(&gic_probe_sgi, relaxed) - sgi0,
	    phys ? "cntp" : "cntv", (int)(ctl & 1), (int)((ctl >> 1) & 1), (int)((ctl >> 2) & 1), GIC_INTID_VTIMER, en != 0, pend != 0, act != 0, grp != 0,
	    (int)((daif >> 7) & 1), __builtin_arm_rsr64("ICC_PMR_EL1"), __builtin_arm_rsr64("ICC_RPR_EL1"),
	    __builtin_arm_rsr64("ICC_IGRPEN1_EL1"), gic_read32(gicd_base + GICD_CTLR));
	loader_log_line(line);
}

#endif /* GENERIC_GIC_V3_IRQ */
