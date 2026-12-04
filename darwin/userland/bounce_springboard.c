/*
 * libhakios-bounce.dylib: kills the program it is inserted into (SpringBoard, by its name in etc/inject.conf) once,
 * to see whether a restarted SpringBoard releases the boot overlay (Documentation/specs/022-boot-overlay-batch.md, B).
 * The constructor records the load time, starts one detached thread and returns. That thread writes a line to
 * /dev/console when it starts, one every 30 seconds of uptime, and at uptime HAKIOS_BOUNCE_AFTER seconds (default
 * 200) it kills its own process with SIGKILL. The marker /private/var/tmp/hakios-bounced is created before the kill;
 * a later start that finds it writes "already bounced, stay" and does nothing else.
 *
 * Uptime is clock_gettime(CLOCK_MONOTONIC) minus the same clock at load, so a drifting timer shows in the "up"
 * lines. The wait is a loop of usleep(1000000) with an uptime check after each second, never one long sleep.
 * Each line is built with vsnprintf and goes to /dev/console with one write(), opened O_WRONLY|O_NOCTTY per line.
 */
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define MARKER "/private/var/tmp/hakios-bounced"
#define DEFAULT_AFTER 200
#define REPORT_EVERY 30
#define LINE_SIZE 256

static struct timespec g_load;

/* one line, one write(), to /dev/console; the line is cut to LINE_SIZE - 2 characters and ends with a newline */
static void
line(const char *fmt, ...)
{
	char buf[LINE_SIZE];
	va_list ap;
	int n, fd;

	va_start(ap, fmt);
	n = vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	if (n < 0)
		return;
	if (n > LINE_SIZE - 2)
		n = LINE_SIZE - 2;
	buf[n++] = '\n';
	fd = open("/dev/console", O_WRONLY | O_NOCTTY);
	if (fd >= 0) {
		(void)write(fd, buf, n);
		close(fd);
	}
}

/* whole seconds since load; the nanoseconds are carried so the count does not run ahead of the clock */
static long
up_seconds(void)
{
	struct timespec now;
	long s;

	clock_gettime(CLOCK_MONOTONIC, &now);
	s = (long)(now.tv_sec - g_load.tv_sec);
	if (now.tv_nsec < g_load.tv_nsec)
		s--;
	return s;
}

/* HAKIOS_BOUNCE_AFTER: seconds from the environment; the default when unset or not a positive integer */
static int
bounce_after(void)
{
	const char *s = getenv("HAKIOS_BOUNCE_AFTER");
	char *end = NULL;
	long v;

	if (s == NULL || *s == '\0')
		return DEFAULT_AFTER;
	errno = 0;
	v = strtol(s, &end, 10);
	if (errno != 0 || end == s || *end != '\0' || v <= 0 || v > INT_MAX)
		return DEFAULT_AFTER;
	return (int)v;
}

static void *
bouncer(void *arg)
{
	int after = bounce_after();
	int pid = (int)getpid();
	long next = REPORT_EVERY;
	long s;
	int fd;

	(void)arg;
	line("hakios-bounce: loaded pid %d, bounce at +%d s", pid, after);
	for (;;) {
		usleep(1000000);
		s = up_seconds();
		if (s >= next) {
			line("hakios-bounce: pid %d up %ld s", pid, s);
			while (next <= s)
				next += REPORT_EVERY;
		}
		if (s >= after)
			break;
	}
	if (access(MARKER, F_OK) == 0) {
		line("hakios-bounce: already bounced, stay");
		return NULL;
	}
	fd = open(MARKER, O_CREAT | O_WRONLY, 0644);
	if (fd < 0) {
		/* no marker, no kill: a kill that cannot be recorded would repeat on every start */
		line("hakios-bounce: marker not created, not killing pid %d", pid);
		return NULL;
	}
	close(fd);
	line("hakios-bounce: killing pid %d", pid);
	(void)kill(getpid(), SIGKILL);
	return NULL;
}

__attribute__((constructor)) static void
bounce_start(void)
{
	pthread_t th;

	clock_gettime(CLOCK_MONOTONIC, &g_load);
	if (pthread_create(&th, NULL, bouncer, NULL) == 0)
		pthread_detach(th);
}
