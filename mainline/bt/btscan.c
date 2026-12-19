/* btscan: Bluetooth proof for mainline on the Tab A8 (uwe5622 tty-sdio, /dev/ttyBT0 = H4 byte stream).
 * No BlueZ needed. Talks HCI itself and logs every device it hears to the kernel log (/dev/kmsg, "gta8-bt: ...").
 *
 *   btscan [-d /dev/ttyBT0] [-m raw|hci] [-i inquiry_units] [-l le_secs] [-e] [-n names]
 *     -m raw  (default) H4 straight over the tty: no kernel Bluetooth stack in the path.
 *     -m hci  attach the kernel's HCI UART line discipline (N_HCI, H4 proto, CONFIG_BT_HCIUART_H4) -> hci0,
 *             HCIDEVUP (the kernel runs its own init), then the same commands over a raw HCI socket.
 *     -m vhci hciN already exists (made by btvhci: /dev/ttyBT0 <-> /dev/vhci bridge): wait for it (-x N, default 0;
 *             up to 20 s), HCIDEVUP, then the same commands over a raw HCI socket. No ldisc, the tty is not opened.
 *     -x N    hci index for -m vhci
 *     -i N    BR/EDR inquiry length in 1.28 s units (default 8 = 10.24 s, 0 = skip)
 *     -l N    LE active scan seconds (default 10, 0 = skip)
 *     -e      send the Unisoc core enable (vendor 0xFCA1 00 00 01) first - only useful when the kernel did NOT
 *             run its vendor init (bt_configure_pskey.ini missing -> "BT core powered WITHOUT vendor init")
 *     -n N    remote name requests for up to N BR/EDR devices without an EIR name (default 4)
 * Last line: "gta8-bt: RESULT: PASS <n> devices (br <x>, le <y>)" or "gta8-bt: RESULT: FAIL <why>".
 * Exit 0 = PASS (>= 1 device), 1 = controller answered but no devices, 2 = no controller.
 * Static build: aarch64-linux-gnu-gcc -static -O2 -Wall -o btscan btscan.c */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

/* kernel ABI (no bluez headers in the cross toolchain) */
#ifndef AF_BLUETOOTH
#define AF_BLUETOOTH 31
#endif
#define BTPROTO_HCI 1
#define SOL_HCI 0
#define HCI_FILTER 2
#define HCI_CHANNEL_RAW 0
#define HCIDEVUP _IOW('H', 201, int)
#ifndef N_HCI
#define N_HCI 15
#endif
#define HCIUARTSETPROTO _IOW('U', 200, int)
#define HCIUARTGETDEVICE _IOR('U', 202, int)
#define HCI_UART_H4 0
struct sockaddr_hci { unsigned short hci_family; unsigned short hci_dev; unsigned short hci_channel; };
struct hci_filter { uint32_t type_mask; uint32_t event_mask[2]; uint16_t opcode; };

static int kfd = -1, fd = -1;
static int cmd_done_status = -1; static uint16_t cmd_wait_op; static uint8_t cmd_rsp[260]; static int cmd_rsp_len;
static int inquiry_done;

static void say(const char *fmt, ...)
{
	char b[400], k[430]; int m; va_list ap;
	va_start(ap, fmt); vsnprintf(b, sizeof(b), fmt, ap); va_end(ap);
	printf("%s\n", b); fflush(stdout);
	if (kfd >= 0) { m = snprintf(k, sizeof(k), "<6>gta8-bt: %s\n", b); if (write(kfd, k, m) < 0) {} }
}

static long now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000L + t.tv_nsec / 1000000; }

/* ---- device table ---- */
struct dev { uint8_t a[6]; int le, atype, rssi; uint32_t cod; char name[64]; };
static struct dev devs[128]; static int ndev, nbr, nle;

static void fmt_addr(const uint8_t *a, char *s) { sprintf(s, "%02X:%02X:%02X:%02X:%02X:%02X", a[5], a[4], a[3], a[2], a[1], a[0]); }

static void copy_name(char *dst, const uint8_t *src, int len)
{
	int i, j = 0;
	for (i = 0; i < len && j < 63 && src[i]; i++) dst[j++] = (src[i] >= 32 && src[i] < 127 && src[i] != '\'') ? src[i] : '?';
	dst[j] = 0;
}

/* name from EIR / AD data (type 0x09 complete, 0x08 short) */
static int ad_name(const uint8_t *d, int len, char *out)
{
	int i = 0, got = 0;
	while (i + 1 < len) {
		int l = d[i]; if (!l || i + 1 + l > len) break;
		if (d[i + 1] == 0x09 || (d[i + 1] == 0x08 && !got)) { copy_name(out, d + i + 2, l - 1); got = 1; if (d[i + 1] == 0x09) return 1; }
		i += l + 1;
	}
	return got;
}

static struct dev *seen(const uint8_t *a, int le, int atype, int rssi, uint32_t cod, const char *name)
{
	char s[20]; int i; struct dev *d;
	for (i = 0; i < ndev; i++) if (!memcmp(devs[i].a, a, 6) && devs[i].le == le) {
		d = &devs[i];
		if (name && name[0] && !d->name[0]) { strcpy(d->name, name); fmt_addr(a, s); say("name %s %s '%s'", le ? "LE" : "BR", s, d->name); }
		return d;
	}
	if (ndev >= 128) return NULL;
	d = &devs[ndev++]; memcpy(d->a, a, 6); d->le = le; d->atype = atype; d->rssi = rssi; d->cod = cod;
	d->name[0] = 0; if (name) strcpy(d->name, name);
	if (le) nle++; else nbr++;
	fmt_addr(a, s);
	if (le) say("dev LE %s (%s) rssi %d name '%s'", s, atype ? "random" : "public", rssi, d->name);
	else say("dev BR %s rssi %d class 0x%06x name '%s'", s, rssi, cod, d->name);
	return d;
}

/* ---- events ---- */
static void on_event(const uint8_t *p, int plen, int evt)
{
	int n, i; char nm[64];
	switch (evt) {
	case 0x0e: /* command complete: ncmd, opcode, return params */
		if (plen >= 3 && (p[1] | p[2] << 8) == cmd_wait_op) {
			cmd_rsp_len = plen - 3; memcpy(cmd_rsp, p + 3, cmd_rsp_len);
			cmd_done_status = plen > 3 ? p[3] : 0;
		}
		break;
	case 0x0f: /* command status: status, ncmd, opcode */
		if (plen >= 4 && (p[2] | p[3] << 8) == cmd_wait_op) { cmd_rsp_len = 0; cmd_done_status = p[0]; }
		break;
	case 0x01: inquiry_done = 1; break;
	case 0x02: /* inquiry result, parameters grouped per field */
		n = p[0];
		for (i = 0; i < n && 1 + 14 * n <= plen; i++) { const uint8_t *c = p + 1 + 9 * n + 3 * i; seen(p + 1 + 6 * i, 0, 0, 0, c[0] | c[1] << 8 | c[2] << 16, NULL); }
		break;
	case 0x22: /* inquiry result with RSSI */
		n = p[0];
		for (i = 0; i < n && 1 + 14 * n <= plen; i++) { const uint8_t *c = p + 1 + 8 * n + 3 * i; seen(p + 1 + 6 * i, 0, 0, (int8_t)p[1 + 13 * n + i], c[0] | c[1] << 8 | c[2] << 16, NULL); }
		break;
	case 0x2f: /* extended inquiry result: 1 response + 240 B EIR */
		if (plen >= 15) { nm[0] = 0; ad_name(p + 15, plen - 15, nm); seen(p + 1, 0, 0, (int8_t)p[14], p[9] | p[10] << 8 | p[11] << 16, nm); }
		break;
	case 0x07: /* remote name request complete: status, bdaddr, name[248] */
		if (plen >= 7 && p[0] == 0) { copy_name(nm, p + 7, plen - 7); seen(p + 1, 0, 0, 0, 0, nm); }
		if (cmd_wait_op == 0x0419) cmd_done_status = 0x100 | p[0];	/* wake the name loop */
		break;
	case 0x3e: /* LE meta */
		if (plen >= 2 && p[0] == 0x02) { /* advertising report: sequential like BlueZ parses it */
			const uint8_t *r = p + 2, *e = p + plen; n = p[1];
			for (i = 0; i < n && r + 9 <= e; i++) {
				int l = r[8]; if (r + 9 + l + 1 > e) break;
				nm[0] = 0; ad_name(r + 9, l, nm);
				seen(r + 2, 1, r[1], (int8_t)r[9 + l], 0, nm);
				r += 10 + l;
			}
		} else if (plen >= 2 && p[0] == 0x0d) { /* extended advertising report */
			const uint8_t *r = p + 2, *e = p + plen; n = p[1];
			for (i = 0; i < n && r + 24 <= e; i++) {
				int l = r[23]; if (r + 24 + l > e) break;
				nm[0] = 0; ad_name(r + 24, l, nm);
				seen(r + 3, 1, r[2], (int8_t)r[18], 0, nm);
				r += 24 + l;
			}
		}
		break;
	case 0x10: say("controller: HARDWARE ERROR event code 0x%02x (CP2 restarted?)", plen ? p[0] : 0); break;
	default: break;
	}
}

/* ---- H4 stream parser (works for tty bytes and for one-packet-per-read sockets) ---- */
static uint8_t rb[4096]; static int rbl; static long junk;
static void parse(void)
{
	int off = 0;
	while (off < rbl) {
		uint8_t t = rb[off]; int need;
		if (t == 0x04) { if (rbl - off < 3) break; need = 3 + rb[off + 2]; if (rbl - off < need) break; on_event(rb + off + 3, rb[off + 2], rb[off + 1]); off += need; }
		else if (t == 0x02) { if (rbl - off < 5) break; need = 5 + (rb[off + 3] | rb[off + 4] << 8); if (need > (int)sizeof(rb)) { off++; junk++; continue; } if (rbl - off < need) break; off += need; }
		else if (t == 0x03) { if (rbl - off < 4) break; need = 4 + rb[off + 3]; if (rbl - off < need) break; off += need; }
		else { off++; junk++; }	/* padding (SDIO 4-byte alignment) or garbage */
	}
	memmove(rb, rb + off, rbl - off); rbl -= off;
}

static int pump(int ms)
{
	struct pollfd pf = { fd, POLLIN, 0 }; int r;
	r = poll(&pf, 1, ms);
	if (r <= 0) return r;
	r = read(fd, rb + rbl, sizeof(rb) - rbl);
	if (r < 0) return errno == EAGAIN || errno == EINTR ? 0 : -1;
	rbl += r; parse();
	return 1;
}

/* send one command, wait for its Command Complete / Status; returns status (0 = ok), -1 = timeout/error */
static int cmd(uint16_t op, const void *par, int plen, int tmo_ms)
{
	uint8_t b[260]; long end;
	b[0] = 0x01; b[1] = op & 0xff; b[2] = op >> 8; b[3] = plen; if (plen) memcpy(b + 4, par, plen);
	cmd_wait_op = op; cmd_done_status = -1;
	if (write(fd, b, 4 + plen) != 4 + plen) { say("cmd 0x%04x: write failed: %s", op, strerror(errno)); return -1; }
	end = now_ms() + tmo_ms;
	while (cmd_done_status < 0 && now_ms() < end) if (pump(end - now_ms()) < 0) break;
	if (cmd_done_status < 0) { say("cmd 0x%04x: no answer in %d ms", op, tmo_ms); cmd_wait_op = 0; return -1; }
	cmd_wait_op = 0;
	return cmd_done_status;
}

static void run_for(int ms, int *until_flag)
{
	long end = now_ms() + ms;
	while (now_ms() < end && !(until_flag && *until_flag)) if (pump(end - now_ms()) < 0) break;
}

static int hci_open_up(int dev);

static int setup_hci(const char *tty)
{
	int ld = N_HCI, proto = HCI_UART_H4, dev = -1;
	if (ioctl(fd, TIOCSETD, &ld) < 0) { say("TIOCSETD N_HCI on %s: %s (CONFIG_BT_HCIUART?)", tty, strerror(errno)); return -1; }
	if (ioctl(fd, HCIUARTSETPROTO, proto) < 0) { say("HCIUARTSETPROTO H4: %s (CONFIG_BT_HCIUART_H4?)", strerror(errno)); return -1; }
	usleep(200000);
	dev = ioctl(fd, HCIUARTGETDEVICE, 0);
	if (dev < 0) { say("HCIUARTGETDEVICE: %s", strerror(errno)); return -1; }
	say("hci%d attached to %s (N_HCI, H4)", dev, tty);
	return hci_open_up(dev);
}

/* HCIDEVUP hciN (kernel init), then a raw HCI socket bound to it with all events passed */
static int hci_open_up(int dev)
{
	int s, r = 0; struct sockaddr_hci a; struct hci_filter f;
	s = socket(AF_BLUETOOTH, SOCK_RAW | SOCK_CLOEXEC, BTPROTO_HCI);
	if (s < 0) { say("hci socket: %s", strerror(errno)); return -1; }
	if (ioctl(s, HCIDEVUP, dev) < 0 && errno != EALREADY) { say("HCIDEVUP hci%d: %s (kernel HCI init failed - try -m raw)", dev, strerror(errno)); r = -1; }
	else say("hci%d up (kernel init done)", dev);
	/* Dec 18 test 101: with the kernel owning hci0, our inquiry over a RAW socket stalled. Kernel init proved
	 * (= BlueZ would work); now take hci0 down and use it exclusively via HCI_CHANNEL_USER for the scan. */
	if (r == 0 && ioctl(s, _IOW('H', 202, int), dev) == 0) {
		close(s);
		s = socket(AF_BLUETOOTH, SOCK_RAW | SOCK_CLOEXEC, BTPROTO_HCI);
		if (s < 0) { say("hci socket: %s", strerror(errno)); return -1; }
		memset(&a, 0, sizeof(a)); a.hci_family = AF_BLUETOOTH; a.hci_dev = dev; a.hci_channel = 1;	/* HCI_CHANNEL_USER */
		if (bind(s, (struct sockaddr *)&a, sizeof(a)) == 0) { say("hci%d down, bound HCI_CHANNEL_USER (exclusive) for the scan", dev); return s; }
		say("bind hci%d HCI_CHANNEL_USER: %s - falling back to RAW", dev, strerror(errno));
		close(s);
		s = socket(AF_BLUETOOTH, SOCK_RAW | SOCK_CLOEXEC, BTPROTO_HCI);
		if (s < 0) return -1;
		if (ioctl(s, HCIDEVUP, dev) < 0 && errno != EALREADY) { say("HCIDEVUP again: %s", strerror(errno)); close(s); return -1; }
	}
	memset(&a, 0, sizeof(a)); a.hci_family = AF_BLUETOOTH; a.hci_dev = dev; a.hci_channel = HCI_CHANNEL_RAW;
	if (bind(s, (struct sockaddr *)&a, sizeof(a)) < 0) { say("bind hci%d: %s", dev, strerror(errno)); close(s); return -1; }
	memset(&f, 0, sizeof(f)); f.type_mask = 1u << 4; f.event_mask[0] = f.event_mask[1] = 0xffffffff;
	if (setsockopt(s, SOL_HCI, HCI_FILTER, &f, sizeof(f)) < 0) say("HCI_FILTER: %s", strerror(errno));
	if (r < 0) { close(s); return -1; }
	return s;	/* -m hci: the tty fd stays open in main: closing it detaches hci0 */
}

/* -m vhci: wait for /sys/class/bluetooth/hciN (btvhci creates it), then up + socket */
static int setup_vhci(int dev)
{
	char p[64]; int t;
	snprintf(p, sizeof(p), "/sys/class/bluetooth/hci%d", dev);
	for (t = 0; t < 200 && access(p, F_OK) != 0; t++) usleep(100000);
	if (access(p, F_OK) != 0) { say("no %s after 20 s (btvhci not running? CONFIG_BT_HCIVHCI?)", p); return -1; }
	say("hci%d present (vhci bridge)%s", dev, t ? "" : " at once");
	usleep(500000);	/* let the kernel's register-time power-on/setup start first */
	return hci_open_up(dev);
}

int main(int argc, char **argv)
{
	const char *tty = "/dev/ttyBT0", *mode = "raw";
	int inq = 8, lesec = 10, en = 0, names = 4, o, st, i, ttyfd, alive = 0, hidx = 0;
	struct termios t; char s[20];
	while ((o = getopt(argc, argv, "d:m:i:l:en:x:")) != -1) switch (o) {
		case 'd': tty = optarg; break; case 'm': mode = optarg; break; case 'i': inq = atoi(optarg); break;
		case 'l': lesec = atoi(optarg); break; case 'e': en = 1; break; case 'n': names = atoi(optarg); break;
		case 'x': hidx = atoi(optarg); break;
		default: fprintf(stderr, "usage: btscan [-d tty] [-m raw|hci|vhci] [-x hci_idx] [-i inq] [-l le_secs] [-e] [-n names]\n"); return 2;
	}
	kfd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
	if (!strcmp(mode, "vhci")) {
		say("start: hci%d mode vhci, inquiry %d x 1.28 s, LE %d s%s", hidx, inq, lesec, en ? ", core enable first" : "");
		fd = setup_vhci(hidx);
		if (fd < 0) { say("RESULT: FAIL vhci hci%d up", hidx); return 2; }
		goto run;
	}
	ttyfd = open(tty, O_RDWR | O_NOCTTY | O_CLOEXEC);
	if (ttyfd < 0) { say("open %s: %s", tty, strerror(errno)); say("RESULT: FAIL no %s", tty); return 2; }
	if (tcgetattr(ttyfd, &t) == 0) { cfmakeraw(&t); cfsetspeed(&t, B3000000); tcsetattr(ttyfd, TCSANOW, &t); }
	tcflush(ttyfd, TCIOFLUSH);
	fd = ttyfd;
	say("start: %s mode %s, inquiry %d x 1.28 s, LE %d s%s", tty, mode, inq, lesec, en ? ", core enable first" : "");
	if (!strcmp(mode, "hci")) { fd = setup_hci(tty); if (fd < 0) { say("RESULT: FAIL hci attach/up"); return 2; } }
run:

	if (en) { st = cmd(0xfca1, "\x00\x00\x01", 3, 3000); say("vendor core enable 0xFCA1: status %d", st); }
	st = cmd(0x0c03, NULL, 0, 3000);	/* HCI_Reset */
	if (st < 0) { say("no reply to HCI_Reset (junk bytes %ld)", junk); say("RESULT: FAIL controller silent"); return 2; }
	say("HCI_Reset: status 0x%02x", st);
	if (cmd(0x1001, NULL, 0, 2000) == 0 && cmd_rsp_len >= 9)
		say("local version: hci %u rev 0x%04x lmp %u manufacturer %u subver 0x%04x", cmd_rsp[1], cmd_rsp[2] | cmd_rsp[3] << 8, cmd_rsp[4], cmd_rsp[5] | cmd_rsp[6] << 8, cmd_rsp[7] | cmd_rsp[8] << 8);
	if (cmd(0x1009, NULL, 0, 2000) == 0 && cmd_rsp_len >= 7) { fmt_addr(cmd_rsp + 1, s); say("own BD_ADDR %s", s); }
	alive = 1;
	cmd(0x0c01, "\xff\xff\xfb\xff\x07\xf8\xbf\x3d", 8, 2000);	/* event mask (BlueZ default: RSSI, EIR, LE meta) */
	cmd(0x2001, "\x1f\x00\x00\x00\x00\x00\x00\x00", 8, 2000);	/* LE event mask: adv reports */

	if (inq > 0) {
		uint8_t q[5] = { 0x33, 0x8b, 0x9e, (uint8_t)inq, 0 };
		if (cmd(0x0c45, "\x02", 1, 2000) != 0) cmd(0x0c45, "\x01", 1, 2000);	/* inquiry mode EIR, else RSSI */
		inquiry_done = 0;
		st = cmd(0x0401, q, 5, 3000);
		if (st == 0) { run_for(inq * 1280 + 3000, &inquiry_done); say("inquiry %s: %d BR/EDR devices", inquiry_done ? "complete" : "timed out", nbr); }
		else say("inquiry start failed: status %d", st);
		if (!inquiry_done) cmd(0x0402, NULL, 0, 2000);	/* inquiry cancel */
		for (i = 0; i < ndev && names > 0; i++) {
			uint8_t r[10];
			if (devs[i].le || devs[i].name[0]) continue;
			names--; memcpy(r, devs[i].a, 6); r[6] = 0x01; r[7] = 0; r[8] = 0; r[9] = 0;
			if (cmd(0x0419, r, 10, 2000) != 0) continue;	/* command status */
			cmd_wait_op = 0x0419; cmd_done_status = -1;	/* wait for Remote Name Request Complete */
			{ long end = now_ms() + 6000; while (cmd_done_status < 0 && now_ms() < end) if (pump(end - now_ms()) < 0) break; }
			if (cmd_done_status < 0) { cmd_wait_op = 0; cmd(0x041a, r, 6, 2000); }
			cmd_wait_op = 0;
		}
	}
	if (lesec > 0) {
		/* active scan, interval = window = 10 ms, public own address, accept all */
		int before = nle;
		if (cmd(0x200b, "\x01\x10\x00\x10\x00\x00\x00", 7, 2000) == 0 && cmd(0x200c, "\x01\x00", 2, 2000) == 0) {
			run_for(lesec * 1000, NULL);
			cmd(0x200c, "\x00\x00", 2, 2000);
			say("LE scan %d s: %d LE devices", lesec, nle - before);
		} else say("LE scan could not start");
	}
	if (junk) say("note: %ld non-H4 bytes skipped (SDIO padding is normal)", junk);
	if (ndev > 0) { say("RESULT: PASS %d devices (br %d, le %d)", ndev, nbr, nle); return 0; }
	say("RESULT: FAIL controller alive=%d but no devices heard", alive);
	return 1;
}
