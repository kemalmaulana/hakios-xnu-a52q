/*
 * libhakios-sample.dylib: a sampler for the threads of the program it is inserted into (SpringBoard, by its
 * name in etc/inject.conf; Documentation/specs/020-springboard-sampler.md). The constructor starts one detached
 * thread and returns. That thread sleeps HAKIOS_SAMPLE_START seconds (default 230), then takes SAMPLES samples (12),
 * HAKIOS_SAMPLE_EVERY seconds apart (default 30), and ends.
 *
 * A sample has three steps, so that no thread is stopped while the program is in libc, malloc or dladdr:
 *   pre-pass: before any thread is stopped, every other thread's run state, flags, suspend count, sleep time, cpu
 *            time and thread id are read (thread_info, no thread_suspend) and one "pre" line per thread goes to
 *            /dev/console at once. A thread in run_state 4 (TH_STATE_UNINTERRUPTIBLE) gets " SKIP-uninterruptible"
 *            on its pre line and is never suspended.
 *   capture: for each thread not marked SKIP, one "capturing" line is written first (the thread is still running),
 *            then the thread is suspended, its state read (pc, lr, sp, x0..x7), its frame-pointer chain read into a
 *            static array, the stack window at sp read into a static array (up to 768 bytes, 96 words; retried at
 *            half size down to 64 bytes), and resumed at once. Only Mach traps are used between suspend and resume:
 *            no printf, malloc, dladdr or Objective-C call happens there.
 *   report:  the threads are running again; each line is built with snprintf and goes to /dev/console with one
 *            write(), so it lands in the loader's log (oem log), as console_log.c's stderr does. After a thread's
 *            frame lines, each stack word that dladdr resolves to an image (4-byte aligned, not equal to the last
 *            printed word) is printed as a "stack" line, at most 40 per thread; data pointers also resolve and are
 *            filtered offline.
 * A thread in run_state 3 (TH_STATE_WAITING) is blocked in the kernel; its pc names the wait trap. If a
 * "capturing" line has no matching report line, the thread named by the last "capturing" line hung in thread_suspend.
 */
#include <mach/mach.h>
#include <mach/thread_act.h>
#include <mach/thread_info.h>
#include <mach/arm/thread_status.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define MAX_THREADS 64
#define MAX_FRAMES 32
#define SAMPLES 12
#define LINE_SIZE 256

#ifndef TH_STATE_UNINTERRUPTIBLE
#define TH_STATE_UNINTERRUPTIBLE 4
#endif

/* one thread of one sample: addr[0] is the pc, addr[1] the lr, then the frame-pointer return addresses */
struct sampled {
	thread_t port;
	uint64_t tid;
	int run_state;
	int state_ok;
	uint64_t x[4];
	uint64_t sp;
	int naddr;
	uint64_t addr[MAX_FRAMES + 2];
	uint64_t lr;
	uint64_t x4_7[4];
	uint64_t stack[96];
	int nstack;
};

static struct sampled g_thr[MAX_THREADS];
static int g_nthr;

/* pre-pass, capture and report: one line, one write(); the line is cut to LINE_SIZE - 2 characters and ends with a newline */
static void
out(int fd, const char *fmt, ...)
{
	char line[LINE_SIZE];
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	if (n < 0)
		return;
	if (n > LINE_SIZE - 2)
		n = LINE_SIZE - 2;
	line[n++] = '\n';
	write(fd, line, n);
}

/* capture phase: one thread, already known to be ours to stop (not the sampler's own, not SKIP) */
static void
capture_one(thread_t t, struct sampled *s)
{
	arm_thread_state64_t st;
	mach_msg_type_number_t count = ARM_THREAD_STATE64_COUNT;
	vm_size_t size;
	uint64_t fp, next, buf[2];
	vm_size_t want;
	int k;

	s->state_ok = 0;
	s->naddr = 0;
	thread_suspend(t);
	if (thread_get_state(t, ARM_THREAD_STATE64, (thread_state_t)&st, &count) == KERN_SUCCESS) {
		s->state_ok = 1;
		s->sp = st.__sp;
		for (k = 0; k < 4; k++)
			s->x[k] = st.__x[k];
		s->addr[s->naddr++] = st.__pc;
		if (st.__lr)
			s->addr[s->naddr++] = st.__lr;
		/* frame-pointer chain: [fp] = next fp, [fp + 8] = return address; stop on any doubt */
		fp = st.__fp;
		for (k = 0; k < MAX_FRAMES && fp && !(fp & 0xf); k++) {
			size = 16;
			if (vm_read_overwrite(mach_task_self(), fp, 16, (vm_address_t)buf, &size) != KERN_SUCCESS ||
			    size != 16)
				break;
			s->addr[s->naddr++] = buf[1];
			next = buf[0];
			if (next <= fp)
				break;
			fp = next;
		}
		/* registers the mach_msg2 arguments are in, then the stack window at sp; only Mach traps from here */
		s->lr = st.__lr;
		for (k = 0; k < 4; k++)
			s->x4_7[k] = st.__x[4 + k];
		s->nstack = 0;
		want = 768;
		while (want >= 64) {
			vm_size_t got = want;

			if (vm_read_overwrite(mach_task_self(), (vm_address_t)st.__sp, want, (vm_address_t)s->stack,
			    &got) == KERN_SUCCESS) {
				s->nstack = (int)(got / 8);
				break;
			}
			want /= 2;
		}
	}
	thread_resume(t);
}

/* pre-pass and capture: every thread of the task except the sampler's own, into g_thr; round is for the lines */
static void
capture_threads(int fd, int round)
{
	thread_act_array_t list = NULL;
	mach_msg_type_number_t n = 0;
	thread_t self = mach_thread_self();
	mach_msg_type_number_t i;
	int j;

	g_nthr = 0;
	if (task_threads(mach_task_self(), &list, &n) != KERN_SUCCESS) {
		mach_port_deallocate(mach_task_self(), self);
		return;
	}
	/* pre-pass: nothing is stopped here, so printing is safe */
	for (i = 0; i < n; i++) {
		thread_basic_info_data_t bi;
		thread_identifier_info_data_t id;
		mach_msg_type_number_t bcount = THREAD_BASIC_INFO_COUNT;
		mach_msg_type_number_t icount = THREAD_IDENTIFIER_INFO_COUNT;
		struct sampled *s;

		if (list[i] == self || g_nthr >= MAX_THREADS)
			continue;
		s = &g_thr[g_nthr];
		memset(s, 0, sizeof(*s));
		memset(&bi, 0, sizeof(bi));
		memset(&id, 0, sizeof(id));
		s->port = list[i];
		(void)thread_info(list[i], THREAD_BASIC_INFO, (thread_info_t)&bi, &bcount);
		(void)thread_info(list[i], THREAD_IDENTIFIER_INFO, (thread_info_t)&id, &icount);
		s->run_state = bi.run_state;
		s->tid = id.thread_id;
		out(fd, "hakios-sample: r%d pre %d tid=0x%llx run_state=%d flags=0x%x suspend_count=%d sleep_time=%d "
		    "cpu=%d/%d%s", round, g_nthr, (unsigned long long)s->tid, bi.run_state, (unsigned int)bi.flags,
		    bi.suspend_count, bi.sleep_time, bi.user_time.seconds, bi.system_time.seconds,
		    s->run_state == TH_STATE_UNINTERRUPTIBLE ? " SKIP-uninterruptible" : "");
		g_nthr++;
	}
	/* capture: a "capturing" line before each suspend, so a hang in thread_suspend is named by the last line */
	for (j = 0; j < g_nthr; j++) {
		struct sampled *s = &g_thr[j];

		if (s->run_state == TH_STATE_UNINTERRUPTIBLE)
			continue;
		out(fd, "hakios-sample: r%d capturing %d tid=0x%llx", round, j, (unsigned long long)s->tid);
		capture_one(s->port, s);
	}
	for (i = 0; i < n; i++)
		mach_port_deallocate(mach_task_self(), list[i]);
	vm_deallocate(mach_task_self(), (vm_address_t)list, n * sizeof(thread_t));
	mach_port_deallocate(mach_task_self(), self);
}

/* report phase: the threads of the last capture, printed with the symbol of each address */
static void
report(int fd, int round)
{
	int i, k;

	out(fd, "hakios-sample: round %d pid %d threads %d", round, (int)getpid(), g_nthr);
	for (i = 0; i < g_nthr; i++) {
		struct sampled *s = &g_thr[i];

		if (!s->state_ok) {
			out(fd, "hakios-sample: r%d thread %d tid=0x%llx run_state=%d state unavailable", round, i,
			    (unsigned long long)s->tid, s->run_state);
			continue;
		}
		out(fd, "hakios-sample: r%d thread %d tid=0x%llx run_state=%d x0=0x%llx x1=0x%llx x2=0x%llx x3=0x%llx "
		    "sp=0x%llx", round, i, (unsigned long long)s->tid, s->run_state, (unsigned long long)s->x[0],
		    (unsigned long long)s->x[1], (unsigned long long)s->x[2], (unsigned long long)s->x[3],
		    (unsigned long long)s->sp);
		out(fd, "hakios-sample: r%d thread %d regs lr=0x%llx x4=0x%llx x5=0x%llx x6=0x%llx x7=0x%llx", round, i,
		    (unsigned long long)s->lr, (unsigned long long)s->x4_7[0], (unsigned long long)s->x4_7[1],
		    (unsigned long long)s->x4_7[2], (unsigned long long)s->x4_7[3]);
		for (k = 0; k < s->naddr; k++) {
			Dl_info info;
			uint64_t a = s->addr[k];

			if (dladdr((void *)(uintptr_t)a, &info) && info.dli_fname) {
				const char *base = strrchr(info.dli_fname, '/');
				uint64_t fbase = (uint64_t)(uintptr_t)info.dli_fbase;

				base = base ? base + 1 : info.dli_fname;
				if (info.dli_sname && info.dli_saddr)
					out(fd, "hakios-sample:   #%d 0x%llx %.60s+0x%llx %.60s+0x%llx", k,
					    (unsigned long long)a, base, (unsigned long long)(a - fbase), info.dli_sname,
					    (unsigned long long)(a - (uint64_t)(uintptr_t)info.dli_saddr));
				else
					out(fd, "hakios-sample:   #%d 0x%llx %.60s+0x%llx", k, (unsigned long long)a, base,
					    (unsigned long long)(a - fbase));
			} else {
				out(fd, "hakios-sample:   #%d 0x%llx ?", k, (unsigned long long)a);
			}
		}
		/* stack words that resolve to an image; the last printed word suppresses an immediate repeat; 40 lines max */
		{
			uint64_t prev = 0;
			int printed = 0;

			for (k = 0; k < s->nstack && printed < 40; k++) {
				uint64_t w = s->stack[k];
				Dl_info info;

				if (w == 0 || (w & 3) != 0 || w == prev)
					continue;
				if (!dladdr((void *)(uintptr_t)w, &info) || !info.dli_fname)
					continue;
				{
					const char *base = strrchr(info.dli_fname, '/');
					uint64_t fbase = (uint64_t)(uintptr_t)info.dli_fbase;

					base = base ? base + 1 : info.dli_fname;
					out(fd, "hakios-sample:   stack %d 0x%llx %.60s+0x%llx %.60s", k, (unsigned long long)w,
					    base, (unsigned long long)(w - fbase), info.dli_sname ? info.dli_sname : "-");
				}
				prev = w;
				printed++;
			}
		}
	}
}

/* HAKIOS_SAMPLE_START / HAKIOS_SAMPLE_EVERY: seconds from the environment; def when unset or not a positive number */
static int
env_seconds(const char *name, int def)
{
	const char *s = getenv(name);
	int v = s ? atoi(s) : 0;

	return v > 0 ? v : def;
}

static void *
sampler(void *arg)
{
	int start = env_seconds("HAKIOS_SAMPLE_START", 230);
	int every = env_seconds("HAKIOS_SAMPLE_EVERY", 30);
	int r;

	(void)arg;
	sleep(start);
	for (r = 1; r <= SAMPLES; r++) {
		int fd = open("/dev/console", O_WRONLY | O_NOCTTY);

		capture_threads(fd, r);
		report(fd, r);
		if (fd >= 0)
			close(fd);
		if (r < SAMPLES)
			sleep(every);
	}
	return NULL;
}

__attribute__((constructor)) static void
sample_start(void)
{
	pthread_t th;

	if (pthread_create(&th, NULL, sampler, NULL) == 0)
		pthread_detach(th);
}
