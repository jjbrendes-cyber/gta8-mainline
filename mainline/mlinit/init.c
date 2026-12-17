/*
 * Tiny /init for the first mainline jumps on the Tab A8 (no busybox needed).
 * Logs to /dev/kmsg (-> ramoops console at 0xfff80000, read back by the normal kernel
 * from /sys/fs/pstore after the reset), dumps a few facts, then reboots after HOLD seconds
 * so every test ends back on the normal kernel. Build: aarch64-linux-gnu-gcc -static -O2.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <dirent.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>

#define HOLD 90

static int kfd = -1;
static void klog(const char *fmt, const char *a)
{
	char b[512];
	int n = snprintf(b, sizeof(b), "<6>gta8-mlinit: ");
	n += snprintf(b + n, sizeof(b) - n, fmt, a ? a : "");
	if (kfd >= 0) write(kfd, b, strlen(b));
}

static void dump_file(const char *path, int maxlines)
{
	char line[400];
	FILE *f = fopen(path, "r");
	if (!f) { klog("cannot open %s\n", path); return; }
	klog("--- %s\n", path);
	while (maxlines-- > 0 && fgets(line, sizeof(line), f))
		klog("%s", line);
	fclose(f);
}

static void list_dir(const char *path)
{
	DIR *d = opendir(path);
	struct dirent *e;
	char acc[400] = "";
	if (!d) { klog("cannot list %s\n", path); return; }
	klog("--- ls %s\n", path);
	while ((e = readdir(d))) {
		if (e->d_name[0] == '.') continue;
		if (strlen(acc) + strlen(e->d_name) + 2 > 300) { klog("%s\n", acc); acc[0] = 0; }
		strcat(acc, e->d_name); strcat(acc, " ");
	}
	if (acc[0]) klog("%s\n", acc);
	closedir(d);
}

int main(void)
{
	int i;
	char t[16];
	mkdir("/dev", 0755); mkdir("/proc", 0755); mkdir("/sys", 0755);
	mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
	mount("proc", "/proc", "proc", 0, NULL);
	mount("sysfs", "/sys", "sysfs", 0, NULL);
	kfd = open("/dev/kmsg", O_WRONLY);
	klog("hello from mainline userspace on the Galaxy Tab A8\n", NULL);
	dump_file("/proc/version", 2);
	dump_file("/proc/cmdline", 2);
	dump_file("/proc/cpuinfo", 12);
	dump_file("/proc/meminfo", 3);
	dump_file("/proc/interrupts", 40);
	list_dir("/sys/bus/platform/drivers");
	list_dir("/sys/class/watchdog");
	list_dir("/dev");
	for (i = HOLD; i > 0; i -= 15) {
		snprintf(t, sizeof(t), "%d", i);
		klog("rebooting to the normal kernel in %s s\n", t);
		sleep(15);
	}
	klog("reboot now\n", NULL);
	sync();
	reboot(RB_AUTOBOOT);
	for (;;) pause();
}
