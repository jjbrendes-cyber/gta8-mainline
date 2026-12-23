// SPDX-License-Identifier: GPL-2.0
/*
 * gta8-idle: backlight off after N seconds without input, back on at a touch, key or mouse move.
 * Only the backlight: the panel and the touch sensor are one chip, so the panel itself stays on.
 * Seconds come from /etc/gta8-idle (0 = never, default 300), read again every 10 s. The first touch also reaches the desktop.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define MAXDEV 32
#define FALLBACK 1654
static struct pollfd fd[MAXDEV];
static int num[MAXDEV], n, saved, dark;
static char bl[300];
static volatile sig_atomic_t quit;

static void onsig(int s) { (void)s; quit = 1; }
static long now(void) { struct timespec t; clock_gettime(CLOCK_BOOTTIME, &t); return t.tv_sec; }
static void say(const char *m)
{
	int k = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);

	if (k >= 0) { dprintf(k, "distro: idle: %s\n", m); close(k); }
}
static int rd(const char *p, int def)
{
	FILE *f = fopen(p, "re"); int v;

	if (!f) return def;
	if (fscanf(f, "%d", &v) != 1) v = def;
	fclose(f); return v;
}
static int wr1(int v)
{
	FILE *f = fopen(bl, "we"); int bad;

	if (!f) return -1;
	bad = fprintf(f, "%d\n", v) < 0; bad |= fclose(f) != 0;
	return bad ? -1 : 0;
}
/* the panel misses a brightness command now and then (-110): try again */
static int wr(int v)
{
	int i;

	for (i = 0; i < 10; i++) {
		if (!wr1(v)) return 0;
		usleep(30000);
	}
	return -1;
}
static int find_bl(void)
{
	DIR *d = opendir("/sys/class/backlight"); struct dirent *e;

	bl[0] = 0;
	while (d && (e = readdir(d)))
		if (e->d_name[0] != '.') { snprintf(bl, sizeof(bl), "/sys/class/backlight/%s/brightness", e->d_name); break; }
	if (d) closedir(d);
	return bl[0] ? 0 : -1;
}
/* new event devices (hub keyboard); returns 1 if something was added */
static int scan(void)
{
	DIR *d = opendir("/dev/input"); struct dirent *e; int i, k, f, added = 0; char p[300];

	while (d && (e = readdir(d))) {
		if (sscanf(e->d_name, "event%d", &k) != 1) continue;
		for (i = 0; i < n && num[i] != k; i++) ;
		if (i < n || n == MAXDEV) continue;
		snprintf(p, sizeof(p), "/dev/input/%s", e->d_name);
		f = open(p, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
		if (f < 0) continue;
		fd[n].fd = f; fd[n].events = POLLIN; num[n++] = k; added = 1;
	}
	if (d) closedir(d);
	return added;
}
int main(void)
{
	struct input_event ev[64]; long last = now(), next = 0; int i, r, k, act, retry = 0, lim = 300; struct sigaction sa = { .sa_handler = onsig };

	sigaction(SIGTERM, &sa, NULL); sigaction(SIGINT, &sa, NULL);
	for (i = 0; find_bl() && i < 60 && !quit; i++) sleep(1);
	if (!bl[0]) { say("no backlight"); return 1; }
	if (rd(bl, FALLBACK) == 0) wr(FALLBACK);	/* an earlier run died while dark */
	say("started");
	while (!quit) {
		if (now() >= next) {
			lim = rd("/etc/gta8-idle", 300); next = now() + 10;
			if (scan()) last = now();
		}
		act = retry; retry = 0;
		r = poll(fd, n, 1000);
		for (i = 0; r > 0 && i < n; i++) {
			if (fd[i].revents & (POLLERR | POLLHUP | POLLNVAL)) {	/* unplugged */
				close(fd[i].fd); n--; fd[i] = fd[n]; num[i] = num[n]; i--; act = 1; continue;
			}
			if (!(fd[i].revents & POLLIN)) continue;
			while ((k = read(fd[i].fd, ev, sizeof(ev))) > 0)
				for (k /= (int)sizeof(ev[0]); k-- > 0;)
					if (ev[k].type == EV_KEY || ev[k].type == EV_ABS || ev[k].type == EV_REL || ev[k].type == EV_SW) act = 1;
		}
		if (act) last = now();
		if (dark && (act || lim <= 0)) {
			if (wr(saved)) { say("screen on failed, trying again"); retry = 1; sleep(1); continue; }
			dark = 0; last = now(); say("screen on");
		} else if (!dark && lim > 0 && now() - last >= lim) {
			k = rd(bl, FALLBACK);
			saved = k > 0 ? k : FALLBACK;
			if (!wr(0)) { dark = 1; say("screen off"); }
			else { say("screen off failed"); if (wr(saved)) { dark = 1; retry = 1; } last = now(); }
		}
	}
	if (dark) wr(saved);
	return 0;
}
