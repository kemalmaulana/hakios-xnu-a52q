/*
 * Where the kernel's drivers are started: one list, in the order they start.
 *
 * bsd_init() calls hakios_drivers_init() once, when /dev is there. Every driver's start function is
 * called from here and from nowhere else, whatever the board: a driver decides for itself whether it
 * has anything to do -- its boot argument asks for it, the board lists its feature
 * (hakios_board_has()), the SoC file says where its blocks are -- and returns at once if not. So the
 * list has no conditions but one: which touch controller's driver feeds /dev/hakios-touch, since a
 * board has one.
 *
 * A new driver is one more line here, after what it needs: the board first, then the processor, then
 * what a person touches and sees, then what talks to the other processors -- and a symbol of its own in
 * drivers/board/Kconfig, which the kernel's configuration chooses (Documentation/kconfig.md): a driver
 * not chosen is compiled all the same, and never started.
 */
#include <libkern/libkern.h>
#include <os/atomic_private.h>
#include <kern/clock.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <mach/task_info.h>
#include <pexpert/pexpert.h>
#include <sys/proc_internal.h>
#include <sys/bsdtask_info.h>
#include <sys/board/apfs_check.h>
#include <sys/board/audio.h>
#include <sys/board/input.h>
#include <sys/board/sparse.h>
#include <sys/board/virtio_blk.h>

#include "board.h"
#include "kconfig.h"                    /* (the configuration: CONFIG_NAME 1 or 0, tools/gen_headers.py) */
#include "log.h"

extern void hakios_bt_uart_init(void);
extern void hakios_bt_wcn6750_init(void);
extern void hakios_scmi_perf_init(void);
extern void hakios_prof_start(void);            /* osfmk/arm64/prof.c */
extern void hakios_backlight_init(void);        /* bsd/dev/board/backlight.c */
extern void hakios_thermal_init(void);          /* bsd/dev/board/thermal.c */
extern void hakios_imu_init(void);              /* bsd/dev/board/imu.c */
extern void hakios_rtc_init(void);              /* bsd/dev/board/rtc.c */

/* The touch screen: the driver of the controller this board has, if it lists one. */
static void
touch_controller_init(void)
{
	int32_t asked = 0;

	if (hakios_board_has(HAKIOS_HAS_TOUCH_FT3658U)) {
		if (CONFIG_TOUCH_FTS) {
			hakios_fts_init();
		} else {
			hakios_say("touch: this board's FocalTech FT3658U has no driver in this kernel (CONFIG_TOUCH_FTS)\n");
		}
	} else if (hakios_board_has(HAKIOS_HAS_TOUCH_FT5X06)) {
		if (CONFIG_TOUCH_FT5X06) {
			hakios_ft5x06_init();
		} else {
			hakios_say("touch: this board's FocalTech FT5x06-family touch screen has no driver in this kernel (CONFIG_TOUCH_FT5X06)\n");
		}
	} else if (hakios_board_has(HAKIOS_HAS_TOUCH_GOODIX)) {
		if (CONFIG_TOUCH_GOODIX) {
			hakios_goodix_init();
		} else {
			hakios_say("touch: this board's Goodix touch screen has no driver in this kernel (CONFIG_TOUCH_GOODIX)\n");
		}
	} else if (PE_parse_boot_argn("touchscreen", &asked, sizeof(asked)) && asked != 0) {
		/* boot-arg touchscreen=1 asks for the touch screen; read here only to say that this board has none */
		hakios_say("touch: touchscreen=%d, but this board's board.dts lists no touch controller (\"touch-...\")\n", asked);
	}
}

extern void hakios_amfi_init(void);
extern void hakios_effaceable_init(void);
extern void hakios_stm_fts_init(void);
extern void hakios_usbprobe(void);              /* board/usbprobe.c (boot-arg usbprobe=1) */
extern void hakios_usbnet_start(void);          /* board/usbnet.c (boot-arg usbnet=1: the USB handshake of spec 038) */

/*
 * boot-arg ktop=N: every N seconds, one block in the loader's log -- the free and wired pages, then the processes
 * that took the most CPU time (user and system) since the last block, with their resident size. (The per-process
 * thread count has no exported KPI here: task->thread_count is private to osfmk/kern/task.h.)
 */
#define KTOP_PROCS              192     /* the system has about 90 processes; a process past this is not listed */
#define KTOP_SHOWN              8
#define KTOP_MAX_SECONDS        3600
#define KTOP_THREADS            24      /* the threads of the process in the thread report (boot-arg ktop_proc) */

extern unsigned int vm_page_free_count;         /* osfmk/vm/vm_page.h (file scope there, not private) */
extern unsigned int vm_page_wire_count;
extern unsigned int vm_page_active_count;               /* osfmk/vm/vm_page.h, file scope like the two above */
extern unsigned int vm_page_inactive_count;
extern unsigned int vm_page_speculative_count;
extern unsigned int vm_page_throttled_count;
extern unsigned int vm_page_pageable_external_count;    /* file-backed pageable pages */
extern unsigned int vm_page_pageable_internal_count;    /* anonymous pageable pages */
extern task_t proc_task(proc_t);                /* as bsd/dev/board/cputop.c */
/* osfmk/kern/thread.h (under MACH_KERNEL_PRIVATE there, as bsd/kern/tty.c declares it) and osfmk/kern/task.h */
extern kern_return_t thread_info_internal(thread_t, thread_flavor_t, thread_info_t, mach_msg_type_number_t *);
extern thread_t task_findtid(task_t, uint64_t);
extern void hakios_task_wait_dump(task_t, int);  /* N3: osfmk/kern/bsd_kern.c (patch 0004-mach) */
extern void hakios_thread_census(void);          /* N4: osfmk/kern/bsd_kern.c (patch 0004-mach) */
extern uint64_t get_task_phys_footprint(task_t);  /* v7: osfmk/kern/bsd_kern.c */
extern kern_return_t task_get_phys_footprint_limit(task_t, int *);  /* v7: osfmk/kern/task.c, limit in MB */
extern bool task_get_memlimit_is_fatal(task_t);   /* v7: osfmk/kern/task.c */

struct ktop_entry {
	int             pid;
	uint64_t        total;          /* user and system, absolute time */
	uint64_t        took;           /* since the last block */
	uint64_t        resident;       /* bytes */
	char            name[24];
};

static struct ktop_entry ktop_was[KTOP_PROCS], ktop_now[KTOP_PROCS];
static uint32_t ktop_was_count, ktop_now_count, ktop_seconds;
static char ktop_want[32];      /* boot-arg ktop_proc=NAME (default SpringBoard); empty: no thread report */
static uint32_t ktop_blocks;
/* v5: the block thread's walks of the process list. Started is counted before a pass, done after it; since is the
 * uptime second the pass began. The beat thread reads them without a lock and dumps the list when a pass is stuck. */
static volatile uint32_t ktop_walk_started, ktop_walk_done, ktop_walk_since;
static thread_t ktop_block_thread;              /* the block thread, saved at its start */
static uint32_t ktop_dumps, ktop_dump_last;     /* the beat's: STUCK dumps written, and the second of the last one */
static uint32_t ktop_census_every;              /* boot-arg hk_census=N: the census every N s once armed, 6 times at most */
static uint32_t ktop_census_runs, ktop_census_last;

static int
ktop_one(proc_t p, void *arg __unused)
{
	struct ktop_entry *e;
	task_t task = proc_task(p);
	struct task_absolutetime_info times;
	struct task_vm_info vm;
	mach_msg_type_number_t times_count = TASK_ABSOLUTETIME_INFO_COUNT, vm_count = TASK_VM_INFO_COUNT;
	int pid = proc_pid(p);

	if (task == TASK_NULL || ktop_now_count >= KTOP_PROCS) {
		return PROC_RETURNED;
	}
	if (task_info(task, TASK_ABSOLUTETIME_INFO, (task_info_t)&times, &times_count) != KERN_SUCCESS) {
		return PROC_RETURNED;
	}
	e = &ktop_now[ktop_now_count++];
	e->pid = pid;
	e->total = times.total_user + times.total_system;
	e->took = e->total;
	e->resident = 0;
	if (task_info(task, TASK_VM_INFO, (task_info_t)&vm, &vm_count) == KERN_SUCCESS) {
		e->resident = vm.resident_size;
	}
	for (uint32_t i = 0; i < ktop_was_count; i++) {
		if (ktop_was[i].pid == pid) {
			e->took = e->total >= ktop_was[i].total ? e->total - ktop_was[i].total : 0;
			break;
		}
	}
	strlcpy(e->name, proc_best_name(p), sizeof(e->name));
	return PROC_RETURNED;
}

/* the first process whose best name begins with ktop_want: its pid in *arg */
static int
ktop_find_one(proc_t p, void *arg)
{
	if (strncmp(proc_best_name(p), ktop_want, strlen(ktop_want)) == 0) {
		*(int *)arg = proc_pid(p);
		return PROC_RETURNED_DONE;
	}
	return PROC_RETURNED;
}

/*
 * One line per thread of the task (at most KTOP_THREADS). fill_taskthreadlist gives the thread ids (as proc_pidinfo),
 * task_findtid a reference to each thread, thread_info_internal THREAD_EXTENDED_INFO its fields, thread_deallocate
 * drops the reference. The task is held by the caller (proc_find), so it cannot go while the lines are written.
 */
static void
ktop_threads(task_t task)
{
	uint64_t ids[KTOP_THREADS];
	int n = fill_taskthreadlist(task, ids, KTOP_THREADS, true) / (int)sizeof(ids[0]);

	for (int i = 0; i < n; i++) {
		thread_extended_info_data_t info;
		mach_msg_type_number_t count = THREAD_EXTENDED_INFO_COUNT;
		thread_t th = task_findtid(task, ids[i]);
		char line[200];

		if (th == THREAD_NULL) {
			continue;       /* exited since the list */
		}
		if (thread_info_internal(th, THREAD_EXTENDED_INFO, (thread_info_t)&info, &count) == KERN_SUCCESS) {
			snprintf(line, sizeof(line), "ktop:   thr %d %s pri %d/%d state %d flags %x cpu %llu ms sleep %d s\n", i + 1,
			    info.pth_name[0] != '\0' ? info.pth_name : "-", info.pth_curpri, info.pth_priority, info.pth_run_state,
			    (unsigned int)info.pth_flags, (info.pth_user_time + info.pth_system_time) / NSEC_PER_MSEC,
			    info.pth_sleep_time);
			loader_log_line(line);
		}
		thread_deallocate(th);
	}
}

/* one pass over the process list by the block thread, counted for the beat (see ktop_walk_started above) */
static void
ktop_walk(int (*callout)(proc_t, void *), void *arg)
{
	uint64_t uptime, ns;

	clock_get_uptime(&uptime);
	absolutetime_to_nanoseconds(uptime, &ns);
	ktop_walk_since = (uint32_t)(ns / NSEC_PER_SEC);
	ktop_walk_started++;
	proc_iterate(PROC_ALLPROCLIST, callout, arg, NULL, NULL);
	ktop_walk_done++;
}

/* v7: vmfail=NAME[,NAME] names the processes whose memory calls are traced (osfmk/kern/bsd_kern.c); each ktop
 * block prints their footprint and limit (LIM lines). */
#define KTOP_VMFAIL_NAMES       2
#define KTOP_VMFAIL_LEN         32
static char ktop_vmfail_name[KTOP_VMFAIL_NAMES][KTOP_VMFAIL_LEN];
static int ktop_vmfail_n;

struct ktop_vmfail_arg {
	const char      *name;
	int             pid;
};

static void
ktop_vmfail_parse(void)
{
	char arg[KTOP_VMFAIL_NAMES * KTOP_VMFAIL_LEN + 2];
	const char *s;

	if (!PE_parse_boot_arg_str("hk_vmfail", arg, sizeof(arg)) || arg[0] == '\0') {
		return;
	}
	s = arg;
	while (*s != '\0' && ktop_vmfail_n < KTOP_VMFAIL_NAMES) {
		int len = 0;

		while (s[len] != '\0' && s[len] != ',' && len < KTOP_VMFAIL_LEN - 1) {
			ktop_vmfail_name[ktop_vmfail_n][len] = s[len];
			len++;
		}
		if (len > 0) {
			ktop_vmfail_name[ktop_vmfail_n][len] = '\0';
			ktop_vmfail_n++;
		}
		s += len;
		while (*s != '\0' && *s != ',') {
			s++;
		}
		if (*s == ',') {
			s++;
		}
	}
}

/* the first process whose best name begins with the name in *arg: its pid in the arg */
static int
ktop_vmfail_find(proc_t p, void *arg)
{
	struct ktop_vmfail_arg *va = arg;

	if (strncmp(proc_best_name(p), va->name, strlen(va->name)) == 0) {
		va->pid = proc_pid(p);
		return PROC_RETURNED_DONE;
	}
	return PROC_RETURNED;
}

/* one LIM line for the process named v: footprint and limit in MB, fatal 0 or 1; ? where not readable */
static void
ktop_vmfail_lim(int v)
{
	struct ktop_vmfail_arg va = { ktop_vmfail_name[v], 0 };
	proc_t p;
	task_t task;
	char line[200];
	char fp[24] = "?", lim[24] = "?";
	int fatal = 0;

	ktop_walk(ktop_vmfail_find, &va);
	p = va.pid != 0 ? proc_find(va.pid) : PROC_NULL;
	if (p == PROC_NULL) {
		snprintf(line, sizeof(line), "ktop:   LIM %s none\n", ktop_vmfail_name[v]);
		loader_log_line(line);
		return;
	}
	task = proc_task(p);
	if (task != TASK_NULL) {
		int limit_mb = 0;

		snprintf(fp, sizeof(fp), "%llu", (unsigned long long)(get_task_phys_footprint(task) / (1024 * 1024)));
		if (task_get_phys_footprint_limit(task, &limit_mb) == KERN_SUCCESS) {
			snprintf(lim, sizeof(lim), "%d", limit_mb);
		}
		fatal = task_get_memlimit_is_fatal(task) ? 1 : 0;
	}
	snprintf(line, sizeof(line), "ktop:   LIM %s[%d] footprint %s MB limit %s MB fatal %d\n", ktop_vmfail_name[v],
	    va.pid, fp, lim, fatal);
	loader_log_line(line);
	proc_rele(p);
}

static void
ktop_thread(void *arg __unused, wait_result_t w __unused)
{
	ktop_block_thread = current_thread();
	ktop_vmfail_parse();
	for (;;) {
		char line[200];
		uint64_t uptime, ns;

		delay_for_interval(ktop_seconds * 1000, NSEC_PER_MSEC);
		/* the header first: a block that hangs in the process walk below is seen as a header without its process lines */
		clock_get_uptime(&uptime);
		absolutetime_to_nanoseconds(uptime, &ns);
		snprintf(line, sizeof(line), "ktop: free %u pages, wired %u, t=%llu s\n", vm_page_free_count,
		    vm_page_wire_count, ns / NSEC_PER_SEC);
		loader_log_line(line);
		snprintf(line, sizeof(line), "ktop: vm active %u inactive %u speculative %u throttled %u external %u internal %u\n",
		    vm_page_active_count, vm_page_inactive_count, vm_page_speculative_count, vm_page_throttled_count,
		    vm_page_pageable_external_count, vm_page_pageable_internal_count);
		loader_log_line(line);
		ktop_now_count = 0;
		ktop_walk(ktop_one, NULL);
		/* the KTOP_SHOWN that took most, by selection (as cputop.c) */
		for (uint32_t shown = 0; shown < KTOP_SHOWN && shown < ktop_now_count; shown++) {
			uint32_t best = shown;
			struct ktop_entry *e;

			for (uint32_t i = shown + 1; i < ktop_now_count; i++) {
				if (ktop_now[i].took > ktop_now[best].took) {
					best = i;
				}
			}
			if (best != shown) {
				struct ktop_entry t = ktop_now[shown];

				ktop_now[shown] = ktop_now[best];
				ktop_now[best] = t;
			}
			e = &ktop_now[shown];
			if (e->took == 0) {
				break;
			}
			absolutetime_to_nanoseconds(e->took, &ns);
			uint64_t took_ms = ns / NSEC_PER_MSEC;
			absolutetime_to_nanoseconds(e->total, &ns);
			snprintf(line, sizeof(line), "ktop:   %s[%d] cpu +%llu ms (total %llu) res %llu MB\n", e->name, e->pid,
			    took_ms, ns / NSEC_PER_MSEC, e->resident / (1024 * 1024));
			loader_log_line(line);
		}
		/* the KTOP_SHOWN with the largest resident size (by selection, as above), those of 1 MB or more */
		for (uint32_t shown = 0; shown < KTOP_SHOWN && shown < ktop_now_count; shown++) {
			uint32_t best = shown;
			struct ktop_entry *e;

			for (uint32_t i = shown + 1; i < ktop_now_count; i++) {
				if (ktop_now[i].resident > ktop_now[best].resident) {
					best = i;
				}
			}
			if (best != shown) {
				struct ktop_entry t = ktop_now[shown];

				ktop_now[shown] = ktop_now[best];
				ktop_now[best] = t;
			}
			e = &ktop_now[shown];
			if (e->resident < 1024 * 1024) {
				break;
			}
			snprintf(line, sizeof(line), "ktop:   big %s[%d] res %llu MB\n", e->name, e->pid,
			    e->resident / (1024 * 1024));
			loader_log_line(line);
		}
		{
			uint64_t sum_resident = 0;

			for (uint32_t i = 0; i < ktop_now_count; i++) {
				sum_resident += ktop_now[i].resident;
			}
			snprintf(line, sizeof(line), "ktop: sum of resident %llu MB over %u processes\n",
			    sum_resident / (1024 * 1024), ktop_now_count);
			loader_log_line(line);
		}
		/* every third block: the threads of the process named by ktop_proc, after its process lines */
		ktop_blocks++;
		if (ktop_want[0] != '\0' && ktop_blocks % 3 == 0) {
			int pid = 0;
			proc_t p;

			ktop_walk(ktop_find_one, &pid);
			p = pid != 0 ? proc_find(pid) : PROC_NULL;
			if (p == PROC_NULL) {
				loader_log_line("ktop:   thr none\n");
			} else {
				ktop_threads(proc_task(p));
				proc_rele(p);
			}
		}
		/* v7: the footprint and the limit of each process named by vmfail= */
		for (int v = 0; v < ktop_vmfail_n; v++) {
			ktop_vmfail_lim(v);
		}
		bcopy(ktop_now, ktop_was, sizeof(ktop_now[0]) * ktop_now_count);
		ktop_was_count = ktop_now_count;
	}
}

#define KTOP_STUCK_AFTER        10      /* seconds a pass may take before the beat calls it stuck */
#define KTOP_STUCK_EVERY        30      /* seconds between two dumps while stuck */
#define KTOP_STUCK_MAX_DUMPS    6       /* dumps in one run */
#define KTOP_STUCK_PROCS        400     /* the list is read at most this far (a NULL link ends it sooner) */
#define KTOP_STUCK_FIRST        8       /* the first processes, printed whatever their flags */
#define KTOP_STUCK_ODD          40      /* processes after those whose flags differ from the reference, at most */

/*
 * N: the exec stage ring. The exec path (bsd/kern/kern_exec.c, patch 0006) calls hakios_exec_stage at each step; the
 * last HAKIOS_EXEC_RING entries are kept without a lock or a log line, so the call never blocks. The STUCK dump prints
 * the newest entries and, for each process in transit, the last stage it reached.
 */
#define HAKIOS_EXEC_RING        256
#define HAKIOS_EXEC_X           100     /* the newest entries a STUCK dump prints */
#define HAKIOS_P_LINTRANSIT     0x40    /* P_LINTRANSIT in bsd/sys/proc_internal.h: in exec or in creation */

struct hakios_exec_slot {
	uint32_t pid;
	uint32_t stage;
	uint64_t t_ms;                  /* uptime, milliseconds */
};

static struct hakios_exec_slot hakios_exec_ring[HAKIOS_EXEC_RING];
static volatile uint32_t hakios_exec_ring_n;    /* entries ever written: the next goes to n % HAKIOS_EXEC_RING */

static uint64_t
ktop_now_ms(void)
{
	uint64_t uptime, ns;

	clock_get_uptime(&uptime);
	absolutetime_to_nanoseconds(uptime, &ns);
	return ns / NSEC_PER_MSEC;
}

void hakios_exec_stage(int pid, uint32_t stage);

/* called from the exec path: no lock, no allocation, no logging */
void
hakios_exec_stage(int pid, uint32_t stage)
{
	uint32_t i = os_atomic_inc_orig(&hakios_exec_ring_n, relaxed) % HAKIOS_EXEC_RING;

	hakios_exec_ring[i].pid = (uint32_t)pid;
	hakios_exec_ring[i].stage = stage;
	hakios_exec_ring[i].t_ms = ktop_now_ms();
}

/*
 * The dump of a stuck walk, written by the beat thread: no lock, no block. The list is read as it is (a process in
 * transition may show odd flags, which is what is looked for); the reference is launchd's (pid 1) flags, else the first
 * process's. Thread lines are not written here: they need the task and thread locks, which the beat must not take.
 */
static void
ktop_stuck_dump(uint32_t now_s, uint32_t since, uint32_t pass)
{
	char line[200];
	proc_t p;
	uint32_t n = 0, odd = 0, procs = 0, ref_lflag = 0, ref_listflag = 0;
	uint32_t odd_pid[KTOP_STUCK_ODD];
	int have_ref = 0;

	snprintf(line, sizeof(line), "ktop: STUCK walk since %u s (pass %u)\n", since, pass);
	loader_log_line(line);
	snprintf(line, sizeof(line), "ktop:   beat %u s, dump %u of %u, block thread %p\n", now_s, ktop_dumps,
	    KTOP_STUCK_MAX_DUMPS, (void *)ktop_block_thread);
	loader_log_line(line);
	LIST_FOREACH(p, &allproc, p_list) {
		if (++procs > KTOP_STUCK_PROCS) {
			break;
		}
		if (!have_ref || p->p_pid == 1) {
			ref_lflag = p->p_lflag;
			ref_listflag = p->p_listflag;
			have_ref = 1;
		}
	}
	snprintf(line, sizeof(line), "ktop:   %u processes, reference lflag 0x%x listflag 0x%x\n", procs, ref_lflag,
	    ref_listflag);
	loader_log_line(line);
	LIST_FOREACH(p, &allproc, p_list) {
		int differs;

		if (++n > KTOP_STUCK_PROCS) {
			break;
		}
		differs = p->p_lflag != ref_lflag || p->p_listflag != ref_listflag;
		if (n > KTOP_STUCK_FIRST && (!differs || odd >= KTOP_STUCK_ODD)) {
			continue;
		}
		if (n > KTOP_STUCK_FIRST) {
			odd_pid[odd++] = (uint32_t)p->p_pid;
		}
		snprintf(line, sizeof(line), "ktop:   P %d %s stat %d lflag 0x%x listflag 0x%x ref %u thr -\n", p->p_pid,
		    proc_best_name(p), p->p_stat, p->p_lflag, p->p_listflag, os_ref_get_count_raw(&p->p_refcount));
		loader_log_line(line);
	}
	/* N: the newest exec stages, newest first, then the last stage of each process printed as odd */
	{
		uint32_t total = hakios_exec_ring_n;
		uint64_t now_ms = ktop_now_ms();

		for (uint32_t k = 0; k < HAKIOS_EXEC_X && k < total && k < HAKIOS_EXEC_RING; k++) {
			const struct hakios_exec_slot *s = &hakios_exec_ring[(total - 1 - k) % HAKIOS_EXEC_RING];

			snprintf(line, sizeof(line), "ktop:   X %llu pid %u stage %u\n", s->t_ms, s->pid, s->stage);
			loader_log_line(line);
		}
		for (uint32_t j = 0; j < odd; j++) {
			int found = 0;

			for (uint32_t k = 0; k < total && k < HAKIOS_EXEC_RING; k++) {
				const struct hakios_exec_slot *s = &hakios_exec_ring[(total - 1 - k) % HAKIOS_EXEC_RING];

				if (s->pid == odd_pid[j]) {
					snprintf(line, sizeof(line), "ktop:   LAST pid %u stage %u at %llu ms (now %llu ms)\n",
					    odd_pid[j], s->stage, s->t_ms, now_ms);
					found = 1;
					break;
				}
			}
			if (!found) {
				snprintf(line, sizeof(line), "ktop:   LAST pid %u stage none (now %llu ms)\n", odd_pid[j], now_ms);
			}
			loader_log_line(line);
		}
	}
	/*
	 * N3: the kernel stacks and wait data of the threads of each process in transit (HAKIOS_P_LINTRANSIT), at most 8
	 * processes, in the first 3 dumps; in dump 1 also the process named by ktop_proc (SpringBoard). Read without locks
	 * except the task lock that hakios_task_wait_dump tries.
	 */
	if (ktop_dumps <= 3) {
		uint32_t calls = 0, m = 0;

		LIST_FOREACH(p, &allproc, p_list) {
			int want = 0;

			if (++m > KTOP_STUCK_PROCS) {
				break;
			}
			if (ktop_dumps == 1 && ktop_want[0] != '\0' &&
			    strncmp(proc_best_name(p), ktop_want, strlen(ktop_want)) == 0) {
				want = 1;
			}
			if (!want && !((p->p_lflag & HAKIOS_P_LINTRANSIT) && calls < 8)) {
				continue;
			}
			if (!want) {
				calls++;
			}
			if (proc_task(p) != TASK_NULL) {
				hakios_task_wait_dump(proc_task(p), p->p_pid);
			}
		}
	}
	/* N4: the thread census, in dump 1 and dump 3 (ktop_dumps is counted before this call) */
	if (ktop_dumps == 1 || ktop_dumps == 3) {
		hakios_thread_census();
	}
}

/* the heartbeat: one line a second with the seconds since boot; no lock and no list, so it goes on when the walk stops */
extern volatile int hakios_vmfail_armed;

static void
ktop_beat(void *arg __unused, wait_result_t w __unused)
{
	for (;;) {
		char line[64];
		uint64_t uptime, ns;
		uint32_t now_s, started, done, since;
		static uint32_t beats;

		delay_for_interval(1000, NSEC_PER_MSEC);
		if (++beats == 25) {
			hakios_vmfail_armed = 1;        /* userland is up: the memory-call trace (hk_vmfail) may look at processes */
		}
		clock_get_uptime(&uptime);
		absolutetime_to_nanoseconds(uptime, &ns);
		now_s = (uint32_t)(ns / NSEC_PER_SEC);
		snprintf(line, sizeof(line), "ktop: beat %u s\n", now_s);
		loader_log_line(line);
		/* stuck: a pass began more than KTOP_STUCK_AFTER s ago and is not done; dumped at most every KTOP_STUCK_EVERY s */
		started = ktop_walk_started;
		done = ktop_walk_done;
		since = ktop_walk_since;
		if (started != done && now_s > since + KTOP_STUCK_AFTER && ktop_dumps < KTOP_STUCK_MAX_DUMPS &&
		    (ktop_dumps == 0 || now_s >= ktop_dump_last + KTOP_STUCK_EVERY)) {
			ktop_dumps++;
			ktop_dump_last = now_s;
			ktop_stuck_dump(now_s, since, started);
		}
		/* N9: the census every hk_census s once armed (beats >= 25), 6 times at most, stuck or not */
		if (ktop_census_every != 0 && beats >= 25 && ktop_census_runs < 6 &&
		    (ktop_census_runs == 0 || now_s >= ktop_census_last + ktop_census_every)) {
			ktop_census_runs++;
			ktop_census_last = now_s;
			hakios_thread_census();
		}
	}
}

/* boot-arg ktop=N (seconds, 0 or absent: off): the thread that writes the blocks above, and the heartbeat */
static void
ktop_init(void)
{
	thread_t thread;
	uint32_t seconds = 0;

	if (!PE_parse_boot_argn("ktop", &seconds, sizeof(seconds)) || seconds == 0) {
		return;
	}
	ktop_seconds = seconds > KTOP_MAX_SECONDS ? KTOP_MAX_SECONDS : seconds;
	/* boot-arg hk_census=N (seconds, absent: off; needs ktop, since the beat thread is started only with it) */
	{
		uint32_t every = 0;

		if (PE_parse_boot_argn("hk_census", &every, sizeof(every))) {
			ktop_census_every = every;
		}
	}
	/* boot-arg ktop_proc=NAME (default SpringBoard; empty or none: no thread report) */
	strlcpy(ktop_want, "SpringBoard", sizeof(ktop_want));
	if (PE_parse_boot_arg_str("ktop_proc", ktop_want, sizeof(ktop_want)) && strcmp(ktop_want, "none") == 0) {
		ktop_want[0] = '\0';
	}
	if (kernel_thread_start(ktop_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
	if (kernel_thread_start(ktop_beat, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}

extern void psci_smp_survey(uint32_t cores, uint32_t core_shift);       /* osfmk/arm64/psci_smp.c */
extern void hakios_cpu_clock_start(void);                               /* board/bench.c */
extern void hakios_osm_init(void);                                      /* board/cpufreq.c */

/*
 * psci_survey=1 (spec 016, step 1): what the firmware's power interface says of itself and of each of the SoC's cores
 * (the SoC file's platform { cores, core_shift }), by read-only PSCI calls only (PSCI_VERSION, PSCI_FEATURES,
 * MIGRATE_INFO_TYPE, AFFINITY_INFO): no core is started or stopped. Each call is said before it is made.
 */
static void
psci_survey(void)
{
	uint32_t survey = 0;
	const struct hakios_board *b = hakios_board();

	if (!PE_parse_boot_argn("psci_survey", &survey, sizeof(survey)) || survey != 1) {
		return;
	}
	if (b == NULL || b->cpus.cores == 0) {
		hakios_say("psci survey: the SoC file says nothing of its cores (platform { cores, core_shift }): not done\n");
		return;
	}
	psci_smp_survey(b->cpus.cores, b->cpus.core_shift);
}

void
hakios_drivers_init(void)
{
	/* (a kernel made without some drivers says so first: a part that does nothing for that is not a fault) */
	if (KCONFIG_OFF[0] != 0) {
		hakios_say("kconfig: made of %s, without %s\n", KCONFIG_MADE_OF, KCONFIG_OFF);
	}
	/*
	 * The loader's DMA window (boot args lowdma=ADDRESS lowdma_mb=MB) is RAM that is not the kernel's own. A driver that maps it
	 * with ml_io_map_unmappable(..., VM_WIMG_WCOMB) must get Normal non-cacheable memory, not Device: a memcpy, a bzero or any
	 * unaligned access to Device memory is an alignment fault (stage 4's first data boot panicked copying a frame out of it).
	 * wimg_to_pte() in the pmap (patch 0002) takes the range from these two, and nothing set them, so the window was Device.
	 */
	{
		extern uint64_t hakios_normal_nc_lo, hakios_normal_nc_hi;
		uint64_t dma_base = 0;
		uint32_t dma_mb = 0;

		if (PE_parse_boot_argn("lowdma", &dma_base, sizeof(dma_base)) && dma_base != 0 &&
		    PE_parse_boot_argn("lowdma_mb", &dma_mb, sizeof(dma_mb)) && dma_mb != 0) {
			hakios_normal_nc_lo = dma_base;
			hakios_normal_nc_hi = dma_base + (uint64_t)dma_mb * 0x100000u;
			hakios_say("lowdma: %#llx to %#llx is mapped Normal non-cacheable for the drivers' DMA\n",
			    (unsigned long long)hakios_normal_nc_lo, (unsigned long long)hakios_normal_nc_hi);
		}
	}
	/* what everything else reads */
	hakios_input_init();           /* /dev/hakios-touch: the queue every source of touches and keys feeds */
	if (CONFIG_IOKIT_HID_RESOURCE) {
		hakios_hid_init();     /* /dev/hakios-hid: the HID devices programs make (board/hid.c, MiniIOHIDResource.cpp) */
	}
	hakios_board_init();            /* which board this is and what it has, in the log (board/board.c) */
	psci_survey();                  /* boot-arg psci_survey=1: read-only PSCI calls, said (spec 016 step 1) */
	hakios_usbprobe();              /* boot-arg usbprobe=1: read-only look at the USB controller the firmware left (board/usbprobe.c) */
	hakios_usbnet_start();          /* boot-arg usbnet=1: the USB handshake of spec 038 (board/usbnet.c) */
	hakios_osm_init();              /* an OSM board (the a52q): the tables read, the gold group raised by default; osm=0: not (board/cpufreq.c) */
	hakios_cpu_clock_start();       /* boot-arg cpu_clock=1: each core's MIDR and an estimate of its clock, 20 s on (board/bench.c) */

	/* the processor */
	if (CONFIG_QCOM_SCMI_PERF) {
		hakios_scmi_perf_init();  /* firmware performance levels and limits */
	}
	if (CONFIG_QCOM_CPUFREQ) {
		hakios_cpufreq_init();  /* boot-arg cpufreq=1: full speed; with it the memory's vote (ddr=) and cpuload=, membench= */
	}

	/* what a person touches and sees */
	if (CONFIG_VIRTIO_INPUT) {
		hakios_virtio_input_init();  /* boot-arg virtio_input=1: QEMU's pointer and keyboard */
	}
	touch_controller_init();        /* boot-arg touchscreen=1: the touch screen, by the driver of the controller the board lists */
	if (CONFIG_PROFILER) {
		hakios_prof_start();  /* boot-arg hakios_prof=NAME: a sampling profiler */
	}
	if (CONFIG_QCOM_BUTTONS) {
		hakios_buttons_init();  /* boot-arg buttons=1: the power and volume keys */
	}
	if (CONFIG_QCOM_RTC) {
		hakios_rtc_init();  /* the PMIC's clock, read once for process 1: hw.rtc_seconds (rtc=0: not read) */
	}
	if (CONFIG_BATTERY_FROM_LOADER) {
		hakios_battery_init();  /* boot-arg battery=1: the charger's state, from the loader */
	}
	if (CONFIG_QCOM_UFS) {
		hakios_ufs_init();  /* the phone's storage, read only */
	}
	hakios_net_init();             /* en0, if something carries its frames */
	if (CONFIG_ADRENO_A6XX) {
		hakios_adreno_init();  /* boot-arg adreno=N: the GPU */
	}
	if (CONFIG_BACKLIGHT) {
		hakios_backlight_init();  /* boot-arg backlight=N: the panel's light, hw.backlight.* */
	}
	if (CONFIG_QCOM_THERMAL) {
		hakios_thermal_init();  /* boot-arg thermal=N: held back when hot, hw.thermal.* */
	}

	/* what talks to the other processors */
	if (CONFIG_WIFI_WCN6750) {
		hakios_wifi_init();  /* boot-arg wifi=1 */
	}
	if (CONFIG_AUDIO_DSP) {
		hakios_adsp_init();  /* boot-arg adsp=1: the audio DSP; sound, the microphones and the battery's details follow it */
	}
	if (CONFIG_MODEM_SM7325) {
		hakios_mpss_init();  /* boot-arg modem=1: the modem started and linked (board feature "modem-sm7325") */
	}

	/* the IOKit service launchd_cache_loader asks (iokit/Kernel/AppleMobileFileIntegrity.cpp) */
	hakios_amfi_init();
	hakios_effaceable_init();       /* the effaceable storage keybagd uses (iokit/Kernel/AppleEffaceableStorage.cpp) */
	hakios_stm_fts_init();          /* the STM touch controller (boot-arg touch_stm; board/stm_fts.c) */

	/* sound, and the parts that are looked at or switched by hand */
	hakios_audio_init();           /* /dev/hakios-audio: what Darwin plays, to a sink */
	if (CONFIG_VIRTIO_SOUND) {
		hakios_virtio_sound_init();  /* boot-arg virtio_sound=1: QEMU's sound device */
	}
	if (CONFIG_SPEAKER_AMPS) {
		hakios_speaker_init();  /* boot-arg speaker_probe=N: a look at the speaker amplifiers */
	}
	if (CONFIG_HAPTIC) {
		hakios_haptic_init();  /* boot-arg haptic=N: the vibration motor */
		hakios_coindc_init();  /* the same boot-arg, for a coin motor (board: haptic-coindc) */
	}
	if (CONFIG_IMU_LSM6DSO) {
		hakios_imu_init();  /* boot-arg sensors=N: the motion sensor, the phone's orientation */
	}
	if (CONFIG_TORCH) {
		hakios_torch_init();  /* boot-arg torch=N: the flashlight */
	}
	if (CONFIG_CAMERA_SM7325) {
		hakios_camera_init();  /* boot-arg cam=N: the cameras */
	}
	if (CONFIG_BT_WCN_UART) {
		hakios_bt_uart_init();  /* boot-arg bt=1: Bluetooth UART identification, after RPMh/SPMI users */
	}
	if (CONFIG_BT_WCN6750) {
		hakios_bt_wcn6750_init();  /* boot-arg bt=N: a WCN6750 wired as redwood's, for bluetoothd */
	}

	/* storage that is not the phone's own */
	if (CONFIG_VIRTIO_BLK) {
		hakios_virtio_blk_init();  /* /dev/rvblk0: a disk image of the host (QEMU) */
	}
	if (CONFIG_SPARSE_IMAGE) {
		hakios_sparse_init();  /* /dev/rsp0: part of an image too big to hold */
	}
#if APFS
	if (CONFIG_APFS_CHECK) {
		hakios_apfs_check_init();  /* mounts and walks /dev/rvblk0 once userland has /private/var up */
	}
#endif
	ktop_init();                    /* boot-arg ktop=N: every N s, the free pages and the CPU per process, in the loader's log */
}
