/*
 * Measurements, for any board: how fast the cores get at memory and how busy each core is. Each has
 * its boot argument, described where it is read. Nothing here touches a device.
 */
#include <kern/clock.h>
#include <kern/thread.h>
#include <os/atomic_private.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <sys/board/input.h>
#include <sys/systm.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>  /* xnu-12377: the KMA flags and kmem_alloc moved to the internal header */

#include "log.h"

extern void hakios_tl(const char *format, ...) __printflike(1, 2);
extern bool ml_cpu_idle_time(int cpu_id, uint64_t *idle);

/* (the loader's log as well: the kernel's own log of a run keeps only its end) */
#define tell hakios_say

/*
 * Boot-arg membench=1: how fast this processor reads, writes and copies memory, in MB a second
 * (32 MB at a time, far more than any cache): what the memory's clock allows a processor, which
 * nobody here asks to be raised.
 */
static void
memory_bench(void)
{
	const vm_size_t size = 32u << 20;
	vm_offset_t a = 0, b = 0;
	uint64_t began, ns[3] = { 0, 0, 0 };
	volatile uint64_t sum = 0;

	if (kmem_alloc(kernel_map, &a, size, KMA_KOBJECT | KMA_DATA, VM_KERN_MEMORY_DIAG) != KERN_SUCCESS ||
	    kmem_alloc(kernel_map, &b, size, KMA_KOBJECT | KMA_DATA, VM_KERN_MEMORY_DIAG) != KERN_SUCCESS) {
		if (a != 0) {
			kmem_free(kernel_map, a, size);         /* (the first was had, the second not) */
		}
		printf("membench: no memory\n");
		return;
	}
	memset((void *)a, 1, size);
	memset((void *)b, 2, size);
	for (int round = 0; round < 4; round++) {
		uint64_t t;

		began = mach_absolute_time();
		memset((void *)a, round, size);
		absolutetime_to_nanoseconds(mach_absolute_time() - began, &t);
		ns[0] += t;
		began = mach_absolute_time();
		for (const uint64_t *p = (const uint64_t *)b, *end = (const uint64_t *)(b + size); p < end; p += 8) {
			sum += p[0] + p[1] + p[2] + p[3] + p[4] + p[5] + p[6] + p[7];
		}
		absolutetime_to_nanoseconds(mach_absolute_time() - began, &t);
		ns[1] += t;
		began = mach_absolute_time();
		memcpy((void *)b, (const void *)a, size);
		absolutetime_to_nanoseconds(mach_absolute_time() - began, &t);
		ns[2] += t;
	}
	tell("membench: on core %llu: writing %llu MB/s, reading %llu MB/s, copying %llu MB/s\n",
	    (__builtin_arm_rsr64("MPIDR_EL1") >> 8) & 0xff, 4ull * (size >> 20) * 1000000000ull / ns[0],
	    4ull * (size >> 20) * 1000000000ull / ns[1], 4ull * (size >> 20) * 1000000000ull / ns[2]);
	kmem_free(kernel_map, a, size);
	kmem_free(kernel_map, b, size);
}

/*
 * Boot-arg membench=2: the same on every core of ours at once (a thread each, started together, 16 MB
 * at a time), 2 s after this starts, so that all the cores are up: the sum of what they get is what
 * the memory gives at the clock it has been left at.
 */
#define BENCH_THREADS   8
static struct {
	volatile uint32_t ready, go, done;
	uint64_t ns[BENCH_THREADS][3];
	uint32_t core[BENCH_THREADS];
} bench;

static void
bench_thread(void *arg, wait_result_t wr __unused)
{
	const vm_size_t size = 16u << 20;
	uintptr_t index = (uintptr_t)arg;
	vm_offset_t a = 0, b = 0;
	volatile uint64_t sum = 0;

	if (kmem_alloc(kernel_map, &a, size, KMA_KOBJECT | KMA_DATA, VM_KERN_MEMORY_DIAG) != KERN_SUCCESS ||
	    kmem_alloc(kernel_map, &b, size, KMA_KOBJECT | KMA_DATA, VM_KERN_MEMORY_DIAG) != KERN_SUCCESS) {
		if (a != 0) {
			kmem_free(kernel_map, a, size);
		}
		os_atomic_inc(&bench.ready, relaxed);
		os_atomic_inc(&bench.done, relaxed);
		return;
	}
	memset((void *)a, 1, size);
	memset((void *)b, 2, size);
	os_atomic_inc(&bench.ready, relaxed);
	while (!os_atomic_load(&bench.go, acquire)) {
	}
	bench.core[index] = (uint32_t)(__builtin_arm_rsr64("MPIDR_EL1") >> 8) & 0xff;
	for (int round = 0; round < 4; round++) {
		uint64_t began, t;

		began = mach_absolute_time();
		memset((void *)a, round, size);
		absolutetime_to_nanoseconds(mach_absolute_time() - began, &t);
		bench.ns[index][0] += t;
		began = mach_absolute_time();
		for (const uint64_t *p = (const uint64_t *)b, *end = (const uint64_t *)(b + size); p < end; p += 8) {
			sum += p[0] + p[1] + p[2] + p[3] + p[4] + p[5] + p[6] + p[7];
		}
		absolutetime_to_nanoseconds(mach_absolute_time() - began, &t);
		bench.ns[index][1] += t;
		began = mach_absolute_time();
		memcpy((void *)b, (const void *)a, size);
		absolutetime_to_nanoseconds(mach_absolute_time() - began, &t);
		bench.ns[index][2] += t;
	}
	os_atomic_inc(&bench.done, release);
	kmem_free(kernel_map, a, size);
	kmem_free(kernel_map, b, size);
}

static void
bench_all(void *arg __unused, wait_result_t wr __unused)
{
	const uint32_t threads = MIN(ml_get_topology_info()->num_cpus, BENCH_THREADS);
	const uint64_t mb = 4 * 16;                     /* per thread and test */
	uint64_t total[3] = { 0, 0, 0 };

	delay_for_interval(2000, NSEC_PER_MSEC);
	for (uintptr_t i = 0; i < threads; i++) {
		thread_t thread;

		if (kernel_thread_start(bench_thread, (void *)i, &thread) == KERN_SUCCESS) {
			thread_deallocate(thread);
		} else {
			os_atomic_inc(&bench.ready, relaxed);
			os_atomic_inc(&bench.done, relaxed);
		}
	}
	while (os_atomic_load(&bench.ready, relaxed) < threads) {
		delay_for_interval(1, NSEC_PER_MSEC);
	}
	os_atomic_store(&bench.go, 1, release);
	while (os_atomic_load(&bench.done, acquire) < threads) {
		delay_for_interval(1, NSEC_PER_MSEC);
	}
	for (uint32_t i = 0; i < threads; i++) {
		tell("membench: all at once: core %u: writing %llu MB/s, reading %llu MB/s, copying %llu MB/s\n", bench.core[i],
		    bench.ns[i][0] ? mb * 1000000000ull / bench.ns[i][0] : 0, bench.ns[i][1] ? mb * 1000000000ull / bench.ns[i][1] : 0,
		    bench.ns[i][2] ? mb * 1000000000ull / bench.ns[i][2] : 0);
		for (int k = 0; k < 3; k++) {
			total[k] += bench.ns[i][k] ? mb * 1000000000ull / bench.ns[i][k] : 0;
		}
	}
	tell("membench: all %u at once, together: writing %llu MB/s, reading %llu MB/s, copying %llu MB/s\n", threads, total[0],
	    total[1], total[2]);
}

/*
 * Boot-arg cpuload=MS: every MS milliseconds, how busy each of our cores was meanwhile, in
 * percent, to the loader's log (tools/frames.py shows it per gesture):
 *   tl: u at US 7:NN 6:NN ... 1:NN      the core's number (as in its MPIDR), then its share
 * of the time it was not idle (interrupts included).
 */
static uint32_t load_every_ms;

static void
load_thread(void *arg __unused, wait_result_t wr __unused)
{
	const ml_topology_info_t *topology = ml_get_topology_info();
	uint64_t idle_before[MAX_CPUS] = { 0 }, then = mach_absolute_time();

	for (;;) {
		char line[192];
		int at;
		uint64_t now, us;

		delay_for_interval(load_every_ms, NSEC_PER_MSEC);
		now = mach_absolute_time();
		absolutetime_to_nanoseconds(now, &us);
		at = snprintf(line, sizeof(line), "tl: u at %llu", us / 1000);
		for (unsigned int i = 0; i < topology->num_cpus && i < MAX_CPUS; i++) {
			uint64_t idle = 0, busy;

			if (!ml_cpu_idle_time((int)i, &idle)) {
				continue;
			}
			busy = (now - then) > (idle - idle_before[i]) ? (now - then) - (idle - idle_before[i]) : 0;
			idle_before[i] = idle;
			if (at < (int)sizeof(line) - 12) {
				at += snprintf(line + at, sizeof(line) - at, " %u:%llu", (topology->cpus[i].phys_id >> 8) & 0xff,
				    100 * busy / (now - then));
			}
		}
		then = now;
		hakios_tl("%s\n", line);
	}
}

void
hakios_cpuload_start(void)
{
	thread_t thread;

	if (!PE_parse_boot_argn("cpuload", &load_every_ms, sizeof(load_every_ms)) || load_every_ms == 0) {
		return;
	}
	if (kernel_thread_start(load_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}

/* (which of the two above, if any) */
void
hakios_membench(void)
{
	uint32_t mode = 0;

	PE_parse_boot_argn("membench", &mode, sizeof(mode));
	if (mode == 1) {
		memory_bench();
	} else if (mode == 2) {
		thread_t thread;

		if (kernel_thread_start(bench_all, NULL, &thread) == KERN_SUCCESS) {
			thread_deallocate(thread);
		}
	}
}

/*
 * Boot-arg cpu_clock=1 (spec 032): what each online core is, and about how fast its clock runs -- read and timed only,
 * nothing of the clocks is touched (no cpufreq). For a core: its MIDR_EL1 (who made it, which part), the generic
 * timer's frequency (CNTFRQ_EL0), and a loop of ten dependent adds per turn timed by that timer (osfmk/arm64/psci_smp.c,
 * hakios_clock_loop: preemption off, interrupts on), three times; the estimate assumes one add a cycle -- an ALU
 * add's latency on both the Cortex-A55 and the Cortex-A76 class -- and takes the fastest run. Runs in a thread of its
 * own, 20 s after it is started, so that the boot's own work is done; each other online core is reached by binding the
 * thread to it.
 */
extern bool hakios_bind_cpu(int cpu);
extern uint64_t hakios_clock_loop(uint64_t loops);

#define CLOCK_LOOPS             20000000ull     /* x 10 adds: 200 million, about 100 ms at 2 GHz */
#define CLOCK_RUNS              3

static const char *
midr_part(uint32_t midr)
{
	uint32_t implementer = midr >> 24, part = (midr >> 4) & 0xfff;

	if (implementer == 0x41) {
		return part == 0xd05 ? "Arm Cortex-A55" : part == 0xd0b ? "Arm Cortex-A76" : part == 0xd0d ? "Arm Cortex-A77" :
		       part == 0xd41 ? "Arm Cortex-A78" : "an Arm core";
	}
	if (implementer == 0x51) {
		/* (Linux arch/arm64/include/asm/cputype.h: QCOM_CPU_PART_KRYO_4XX_GOLD 0x804, _SILVER 0x805) */
		return part == 0x804 ? "Qualcomm Kryo 4XX Gold (Cortex-A76 based)" :
		       part == 0x805 ? "Qualcomm Kryo 4XX Silver (Cortex-A55 based)" :
		       part == 0x802 ? "Qualcomm Kryo 3XX Gold" : part == 0x803 ? "Qualcomm Kryo 3XX Silver" : "a Qualcomm core";
	}
	return "a core not known";
}

static void
clock_one(const char *how)
{
	uint64_t mpidr = __builtin_arm_rsr64("MPIDR_EL1"), cntfrq = __builtin_arm_rsr64("CNTFRQ_EL0");
	uint32_t midr = (uint32_t)__builtin_arm_rsr64("MIDR_EL1");
	uint64_t ns[CLOCK_RUNS], t;

	for (int i = 0; i < CLOCK_RUNS; i++) {
		ns[i] = hakios_clock_loop(CLOCK_LOOPS);
	}
	/* sorted, three of them: min and median */
	for (int i = 0; i < CLOCK_RUNS; i++) {
		for (int j = i + 1; j < CLOCK_RUNS; j++) {
			if (ns[j] < ns[i]) {
				t = ns[i];
				ns[i] = ns[j];
				ns[j] = t;
			}
		}
	}
	tell("cpu_clock: core %llu (%s) MIDR %#x: %s, implementer %#x part %#x variant %u revision %u; CNTFRQ %llu Hz\n",
	    (mpidr >> 8) & 0xff, how, midr, midr_part(midr), midr >> 24, (midr >> 4) & 0xfff, (midr >> 20) & 0xf, midr & 0xf,
	    cntfrq);
	if (ns[0] == 0) {
		tell("cpu_clock: core %llu: the loop did not run as written: no estimate\n", (mpidr >> 8) & 0xff);
		return;
	}
	tell("cpu_clock: core %llu MIDR %#x, about %llu MHz (loop took %llu us for %llu iterations, assuming 1 add/cycle; "
	    "median of %d runs %llu MHz)\n", (mpidr >> 8) & 0xff, midr, CLOCK_LOOPS * 10 * 1000 / ns[0], ns[0] / 1000,
	    CLOCK_LOOPS * 10, CLOCK_RUNS, CLOCK_LOOPS * 10 * 1000 / ns[CLOCK_RUNS / 2]);
}

static void
clock_thread(void *arg __unused, wait_result_t wr __unused)
{
	const ml_topology_info_t *topology = ml_get_topology_info();
	uint32_t here = (uint32_t)(__builtin_arm_rsr64("MPIDR_EL1") >> 8) & 0xff;

	delay_for_interval(20000, NSEC_PER_MSEC);
	tell("cpu_clock: %u core(s) in the topology; measuring each online one (reads and a timed loop only)\n",
	    topology->num_cpus);
	for (unsigned i = 0; i < topology->num_cpus; i++) {
		int cpu = (int)topology->cpus[i].cpu_id;

		if (!hakios_bind_cpu(cpu)) {
			tell("cpu_clock: cpu %d (MPIDR %#x) is not up: not measured\n", cpu, topology->cpus[i].phys_id);
			continue;
		}
		clock_one(((topology->cpus[i].phys_id >> 8) & 0xff) == here ? "the one this thread started on" : "bound to it");
	}
	(void)hakios_bind_cpu(-1);
	tell("cpu_clock: done (nothing written)\n");
}

void
hakios_cpu_clock_start(void)
{
	uint32_t on = 0;
	thread_t thread;

	/* cpu_clock=1: 20 s after the drivers start, each online core's MIDR, the timer's frequency and an estimate of its clock by a timed loop of dependent adds, to the loader's log; nothing written (spec 032) */
	if (!PE_parse_boot_argn("cpu_clock", &on, sizeof(on)) || on != 1) {
		return;
	}
	if (kernel_thread_start(clock_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}

