/* touchpaint: proof-of-life for mainline on the Tab A8.
 * Fills /dev/fb0 with 8 color bars, then draws a white 24x24 dot wherever the
 * touchscreen (/dev/input/by-name or event* named "Himax") reports a finger.
 * Logs each touch-down to /dev/kmsg so it shows in the mainline log too.
 * Static build: aarch64-linux-gnu-gcc -static -O2 -o touchpaint touchpaint.c */
#include <fcntl.h>
#include <linux/fb.h>
#include <linux/input.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <stdint.h>

static uint32_t *fb; static int W, H, S;

static void dot(int x, int y, uint32_t c)
{
	for (int j = y - 12; j < y + 12; j++)
		for (int i = x - 12; i < x + 12; i++)
			if (i >= 0 && j >= 0 && i < W && j < H)
				fb[j * S + i] = c;
}

int main(void)
{
	struct fb_var_screeninfo v; struct fb_fix_screeninfo f;
	int fd = open("/dev/fb0", O_RDWR), in = -1, kmsg = open("/dev/kmsg", O_WRONLY);
	char name[64], path[32];

	if (fd < 0 || ioctl(fd, FBIOGET_VSCREENINFO, &v) || ioctl(fd, FBIOGET_FSCREENINFO, &f))
		return 1;
	W = v.xres; H = v.yres; S = f.line_length / 4;
	fb = mmap(0, f.line_length * H, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (fb == MAP_FAILED)
		return 2;
	static const uint32_t bars[8] = { 0xffffffff, 0xffffff00, 0xff00ffff, 0xff00ff00,
					  0xffff00ff, 0xffff0000, 0xff0000ff, 0xff000000 };
	for (int y = 0; y < H; y++)
		for (int x = 0; x < W; x++)
			fb[y * S + x] = bars[y * 8 / H];
	for (int n = 0; n < 16 && in < 0; n++) {
		snprintf(path, sizeof(path), "/dev/input/event%d", n);
		int t = open(path, O_RDONLY);
		if (t < 0)
			continue;
		if (ioctl(t, EVIOCGNAME(sizeof(name)), name) > 0 && strstr(name, "Himax"))
			in = t;
		else
			close(t);
	}
	if (in < 0)
		return 3;
	dprintf(kmsg, "touchpaint: bars drawn %dx%d, reading %s\n", W, H, path);
	struct input_event e; int x = -1, y = -1, down = 0, count = 0;
	while (read(in, &e, sizeof(e)) == sizeof(e)) {
		if (e.type == EV_ABS && (e.code == ABS_MT_POSITION_X || e.code == ABS_X)) x = e.value;
		else if (e.type == EV_ABS && (e.code == ABS_MT_POSITION_Y || e.code == ABS_Y)) y = e.value;
		else if (e.type == EV_KEY && e.code == BTN_TOUCH) {
			down = e.value;
			if (down && count++ < 50)
				dprintf(kmsg, "touchpaint: touch down #%d\n", count);
		} else if (e.type == EV_SYN && x >= 0 && y >= 0) {
			dot(x, y, 0xffffffff);
			if (down && count <= 50 && count > 0)
				dprintf(kmsg, "touchpaint: at %d,%d\n", x, y), down = 0;
		}
	}
	return 0;
}
