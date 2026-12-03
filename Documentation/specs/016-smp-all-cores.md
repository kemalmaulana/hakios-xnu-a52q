# 016 — All eight cores: PSCI bring-up and cpufreq

Status: draft (2026-11-30). Milestone M3 in the a52q roadmap (parity weight 6). Depends on D1: the kernel only takes the firmware off core 0 when the staged exit gate (spec 000 in the plan) is met.

## Objective
`hw.ncpu` reports 8, all cores run the kernel, and CPU frequency is managed.

## Bergamota reference and the iOS 26 difference
Bergamota patches 0065 and 0078 bring up all 8 cores through PSCI (4x A55 + 4x A75), and patch 0093 sets the cpufreq maximum. Bergamota has no firmware left running, which is why it can use every core.

## Current state (file and line references)
- `arch/arm64/boot/src/othercore.c`: the firmware keeps core 0; the kernel runs on core 7 (`bootcpu=7`).
- `arch/arm64/kernel/psci_smp.c`: PSCI support exists; `soc.dtsi` sets `psci="smc"`.
- `drivers/board/cpufreq.c`: present, untested.

## Design
1. Once the firmware exit gate passes, bring up the secondary cores with PSCI `CPU_ON` in the kernel.
2. Read the cluster topology from the device tree (little cores on core 0 and the next three, big cores after).
3. Enable `cpufreq.c` for both clusters.

## Files touched
- `arch/arm64/kernel/psci_smp.c`
- `arch/arm64/boot/dts/a52q/soc.dtsi` (cluster topology)
- `drivers/board/cpufreq.c`

## Acceptance (observed in the log or on the phone; no tests)
- The log reports 8 CPUs online.
- `hw.ncpu` = 8.

## Risks and rollback
- Core 7 is a big core while core 0 is little; the scheduler must cope with uneven cores.
- A bad PSCI call can hang the boot. Rollback: `bootcpu=7` single-core boot, the current working path.

## Boot args and feature flags
`cpus=8` (only after the exit gate).

## Steps needing explicit permission
Build, boot, push.

## Data hygiene
Topology values come from the user's device tree, not committed.

## Status log
- 2026-11-30: spec drafted; blocked on the exit gate (D1).
- 2026-12-02 (step 1, read-only survey; built, not booted): `psci_survey=1` (drivers.c, after the board is known) calls `psci_smp_survey()` in `arch/arm64/kernel/psci_smp.c`, which uses the existing conduit (`psci_call`, SMC or HVC per /chosen/psci-method) for read-only calls only: PSCI_VERSION, PSCI_FEATURES of CPU_ON/CPU_OFF/CPU_SUSPEND/SYSTEM_RESET/SYSTEM_OFF/AFFINITY_INFO (64- and 32-bit)/MIGRATE_INFO_TYPE/PSCI_FEATURES, MIGRATE_INFO_TYPE, then AFFINITY_INFO for every core of the SoC file (`platform { cores = 8, core-shift = 8 }`: MPIDR n << 8, now also in the kernel's board table as `cpus { cores, core_shift }`). Each call is said before it is made and decoded after (ON/OFF/ON_PENDING; NOT_SUPPORTED/INVALID/DENIED ...); this core's MPIDR_EL1 and the kernel's view (processor_avail_count, registered CPUs, topology) are said first. Never CPU_ON/OFF/SUSPEND/SYSTEM_*. Found in the code: the loader lists in /cpus only the boot core unless `cpus=N`/`cpumask=M` is given; then it adds the cores nearest the boot core that AFFINITY_INFO says are OFF (run.c 571-604), the kernel starts them with CPU_ON through the loader's `secondary_cpu_entry` (PAC keys first), and the loader checks after the run that they are OFF again. Kernel `~/a52-build/obj/mach-psci.bcm2837`. Next boot: `psci_survey=1`.
- 2026-12-02 (cpufreq plan step 1 read-only, step 2 built behind its own arguments; not booted): the a52q SoC file has `cpufreq { block = "osm"; domains = <0x18323000 0x18325800>; domain-cores = <6 2>; }` (stock tree qcom,cpucc@18321000 "qcom,clk-cpu-osm-atoll": osm_pwrcl_base 0x18323000 silver, osm_perfcl_base 0x18325800 gold; mainline sc7180.dtsi cpufreq@18323000 freq-domain0 cpu0-5, freq-domain1 cpu6-7). Both blocks are inside the UEFI's map ("APSS_ACTPM_WRAP" 0x18300000 + 0xB0000, a52qPkg MemoryMapLib.c). The board.dts still lists no "cpufreq-epss": the generic cpufreq path stays off. `osm_dump=1` (board/cpufreq.c, hakios_osm_init) reads per group enable +0x0, DCVS control +0xbc, the limits' vote +0x704, PERF_STATE +0x920 and the table (+0x110 frequency, +0x114 voltage, 32 bytes a row, 40 rows at most: Linux qcom-cpufreq-hw.c qcom_soc_data), decodes each row (MHz, mV, turbo) and checks the table (rising, 400-1100 mV, top <= 2.5 GHz gold / 2.0 GHz silver, hardware in charge). `osm_write=1` with `cpufreq=1` and `osm_dump=1` writes the gold group's PERF_STATE to its top non-turbo row (`osm_domains=all`: silver too), said first, read back after 50 ms; refused unless the table looked sane. LMh blocks not read. Kernel `~/a52-build/obj/mach-osm.bcm2837`. Measured before: cores 6 and 7 (Kryo 4XX Gold) about 652 MHz.
- 2026-12-02 (OSM raise made the a52q default; built, not booted): the gold write worked on the phone (652 -> 2303 MHz, lasting, no reset), so `hakios_osm_init()` now runs without any boot argument on a board whose SoC file has an OSM `cpufreq { }` (only the a52q): both tables read and checked (first, last and in-force rows said; `osm_dump=1`: every row), the gold group's PERF_STATE set to its top non-turbo row once its table reads sane, read back 50 ms later. `osm=0` reads and writes nothing; `osm_write=0` reads only; `osm_domains=all` adds silver. `cpufreq=1` is no longer needed for it (the old `osm_dump=1 osm_write=1 cpufreq=1` still does the same). Boards without such a section: nothing. Kernel `~/a52-build/obj/mach-osm2.bcm2837`.
- 2026-12-03: the silver group is raised too, by default. Measured with `osm_domains=all`: silver PERF_STATE 6 -> 9 (1804 MHz at 868 mV), cores 5 and 4 measure about 1803 MHz (were 1516), the gold cores stay at about 2303 MHz, no hang or reset; the full system ran (Settings open). Change made by a small-model implementor from an exact brief, diff read by the orchestrator: `char which[8] = "all"` and the comments naming the default. `osm_domains=gold` keeps silver as the firmware set it; `osm=0` leaves both. Verified on the phone with no OSM argument: both writes are logged and the clocks measure as above. Not verified: temperature over a long run, the silver cores 0 to 3 (only `cpus=4` has been run; cores 4 and 5 are silver, 6 and 7 gold).
