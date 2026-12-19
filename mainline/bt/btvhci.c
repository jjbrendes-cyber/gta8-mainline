/* btvhci: userspace bridge /dev/ttyBT0 (uwe5622 tty-sdio, raw H4 bytes) <-> /dev/vhci (CONFIG_BT_HCIVHCI) -> hciN.
 * The kernel Bluetooth stack (and BlueZ on top) then sees a normal hciN without the hci_uart line discipline,
 * which the vendor mtty tty driver does not support (test 97).
 *
 *   btvhci [-d /dev/ttyBT0] [-v /dev/vhci] [-t trace_packets] [-o idx_file]
 *     -t N   log the first N packets in each direction to the kernel log (default 80, 0 = off)
 *     -v P   vhci device (default /dev/vhci; fd:N = an inherited packet socket, for the PC test)
 *     -o F   write the hci index to F once created (default /tmp/btvhci.idx)
 *
 * vhci -> tty: one read() = one H4 packet with its type byte -> written to the tty as is.
 * tty -> vhci: the tty is a byte stream (plus SDIO padding), so complete H4 packets are reassembled
 *              (0x04 event: 2 B hdr, 0x02 ACL: 4 B hdr + le16 len, 0x03 SCO: 3 B hdr, 0x05 ISO: 4 B hdr + 14-bit len)
 *              and each whole packet is written to vhci with one write(). Other leading bytes are skipped (padding).
 * Logs go to /dev/kmsg as "gta8-btvhci: ...". Runs in the foreground until either side closes / SIGTERM.
 * Static build: aarch64-linux-gnu-gcc -static -O2 -Wall -o btvhci btvhci.c
 * PC test build: gcc -DBTVHCI_TEST -O2 -Wall -o btvhci-test btvhci.c (adds -s: reassembly self-test only) */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>

static int kfd = -1, trace = 80;
static volatile sig_atomic_t stop;
static long n_cmd, n_acl_out, n_sco_out, n_evt, n_acl_in, n_sco_in, n_iso_in, junk;
static int tr_out, tr_in;

static void say(const char *fmt, ...)
{
	char b[400], k[430]; int m; va_list ap;
	va_start(ap, fmt); vsnprintf(b, sizeof(b), fmt, ap); va_end(ap);
	fprintf(stderr, "gta8-btvhci: %s\n", b);
	if (kfd >= 0) { m = snprintf(k, sizeof(k), "<6>gta8-btvhci: %s\n", b); if (write(kfd, k, m) < 0) {} }
}

static void on_sig(int s) { (void)s; stop = 1; }

static int write_all(int fd, const uint8_t *p, int n)
{
	while (n > 0) {
		int r = write(fd, p, n);
		if (r < 0) { if (errno == EINTR || errno == EAGAIN) { if (errno == EAGAIN) usleep(1000); continue; } return -1; }
		p += r; n -= r;
	}
	return 0;
}

/* ---- trace one packet (direction '>' = host -> controller, '<' = controller -> host) ---- */
static void trace_pkt(char dir, const uint8_t *p, int n)
{
	int *cnt = dir == '>' ? &tr_out : &tr_in;
	if (*cnt >= trace) return;
	if (++*cnt == trace) say("trace limit %d reached for %s", trace, dir == '>' ? "host->ctrl" : "ctrl->host");
	switch (p[0]) {
	case 0x01: if (n >= 4) say("> cmd 0x%04x plen %d", p[1] | p[2] << 8, p[3]); break;
	case 0x04:
		if (n >= 3 && p[1] == 0x0e && n >= 7) say("< evt cmd-complete 0x%04x status 0x%02x (len %d)", p[4] | p[5] << 8, n > 6 ? p[6] : 0, p[2]);
		else if (n >= 3 && p[1] == 0x0f && n >= 7) say("< evt cmd-status 0x%04x status 0x%02x", p[5] | p[6] << 8, p[3]);
		else if (n >= 3 && p[1] == 0x3e && n >= 4) say("< evt le-meta sub 0x%02x len %d", p[3], p[2]);
		else if (n >= 3) say("< evt 0x%02x len %d", p[1], p[2]);
		break;
	default: say("%c type 0x%02x len %d", dir, p[0], n); break;
	}
}

/* ---- tty -> vhci reassembly ---- */
#define RBSZ 16384
static uint8_t rb[RBSZ]; static int rbl;

/* returns the full H4 length of the packet at p (avail bytes), 0 = need more, -1 = not a packet start (skip a byte) */
static int h4_len(const uint8_t *p, int avail)
{
	int need;
	switch (p[0]) {
	case 0x04: if (avail < 3) return 0; need = 3 + p[2]; break;
	case 0x02: if (avail < 5) return 0; need = 5 + (p[3] | p[4] << 8); break;
	case 0x03: if (avail < 4) return 0; need = 4 + p[3]; break;
	case 0x05: if (avail < 5) return 0; need = 5 + ((p[3] | p[4] << 8) & 0x3fff); break;
	default: return -1;
	}
	return need > RBSZ ? -1 : need;
}

typedef int (*emit_fn)(const uint8_t *p, int n);

/* consume as many complete packets as rb holds; emit each; keep the partial tail */
static int reassemble(emit_fn emit)
{
	int off = 0, n;
	while (off < rbl) {
		n = h4_len(rb + off, rbl - off);
		if (n < 0) { off++; junk++; continue; }
		if (n == 0 || rbl - off < n) break;
		if (emit(rb + off, n) < 0) return -1;
		off += n;
	}
	memmove(rb, rb + off, rbl - off); rbl -= off;
	return 0;
}

static int vfd = -1, tfd = -1;

static int emit_vhci(const uint8_t *p, int n)
{
	switch (p[0]) { case 0x04: n_evt++; break; case 0x02: n_acl_in++; break; case 0x03: n_sco_in++; break; case 0x05: n_iso_in++; break; }
	trace_pkt('<', p, n);
	if (write(vfd, p, n) != n) { say("write vhci (%d B type 0x%02x): %s", n, p[0], strerror(errno)); return errno == EINVAL ? 0 : -1; }
	return 0;
}

#ifdef BTVHCI_TEST
/* self-test: feed a byte stream in random fragment sizes, emitted packets must equal the expected list */
static uint8_t outbuf[65536]; static int outl, outpk;
static int emit_test(const uint8_t *p, int n) { memcpy(outbuf + outl, p, n); outl += n; outpk++; return 0; }
static int selftest(void)
{
	static const uint8_t stream[] = {
		0x00, 0x00,				/* SDIO padding */
		0x04, 0x0e, 0x04, 0x01, 0x03, 0x0c, 0x00,	/* cmd complete reset */
		0x00,
		0x02, 0x01, 0x20, 0x03, 0x00, 0xaa, 0xbb, 0xcc,	/* ACL 3 B */
		0x03, 0x02, 0x00, 0x02, 0x11, 0x22,		/* SCO 2 B */
		0x05, 0x03, 0x00, 0x02, 0x40, 0x99, 0x98,	/* ISO 2 B (len with flag bits) */
		0x04, 0x3e, 0x00,				/* empty event */
		0x00, 0x00, 0x00,
		0x04, 0x0f, 0x04, 0x00, 0x01, 0x01, 0x04,	/* cmd status inquiry */
	};
	static const uint8_t expect[] = {
		0x04, 0x0e, 0x04, 0x01, 0x03, 0x0c, 0x00,
		0x02, 0x01, 0x20, 0x03, 0x00, 0xaa, 0xbb, 0xcc,
		0x03, 0x02, 0x00, 0x02, 0x11, 0x22,
		0x05, 0x03, 0x00, 0x02, 0x40, 0x99, 0x98,
		0x04, 0x3e, 0x00,
		0x04, 0x0f, 0x04, 0x00, 0x01, 0x01, 0x04,
	};
	int round, fail = 0;
	srand(1234);
	for (round = 0; round < 2000; round++) {
		int i = 0, frag;
		rbl = 0; outl = 0; outpk = 0; junk = 0;
		while (i < (int)sizeof(stream)) {
			frag = round == 0 ? 1 : 1 + rand() % 9;
			if (i + frag > (int)sizeof(stream)) frag = sizeof(stream) - i;
			memcpy(rb + rbl, stream + i, frag); rbl += frag; i += frag;
			reassemble(emit_test);
		}
		if (outl != (int)sizeof(expect) || memcmp(outbuf, expect, outl) || outpk != 6 || junk != 6 || rbl) {
			printf("round %d: FAIL outl %d pk %d junk %ld rest %d\n", round, outl, outpk, junk, rbl); fail = 1; break;
		}
	}
	printf("selftest reassembly: %s (2000 rounds, 6 packets, 6 padding bytes each)\n", fail ? "FAIL" : "PASS");
	return fail;
}
#endif

int main(int argc, char **argv)
{
	const char *tty = "/dev/ttyBT0", *vdev = "/dev/vhci", *idxf = "/tmp/btvhci.idx";
	uint8_t b[4096], cr[2] = { 0xff, 0x00 };
	struct termios t; struct pollfd pf[2]; int o, r, idx = -1;
	while ((o = getopt(argc, argv, "d:v:t:o:s")) != -1) switch (o) {
		case 'd': tty = optarg; break; case 'v': vdev = optarg; break; case 't': trace = atoi(optarg); break;
		case 'o': idxf = optarg; break;
#ifdef BTVHCI_TEST
		case 's': return selftest();
#endif
		default: fprintf(stderr, "usage: btvhci [-d tty] [-v /dev/vhci] [-t trace_n] [-o idx_file]\n"); return 2;
	}
	kfd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
	signal(SIGTERM, on_sig); signal(SIGINT, on_sig); signal(SIGPIPE, SIG_IGN);

	tfd = open(tty, O_RDWR | O_NOCTTY | O_CLOEXEC);
	if (tfd < 0) { say("open %s: %s", tty, strerror(errno)); return 2; }
	if (tcgetattr(tfd, &t) == 0) { cfmakeraw(&t); cfsetspeed(&t, B3000000); tcsetattr(tfd, TCSANOW, &t); }
	tcflush(tfd, TCIOFLUSH);

	vfd = !strncmp(vdev, "fd:", 3) ? atoi(vdev + 3) : open(vdev, O_RDWR | O_CLOEXEC);	/* fd:N = inherited (PC test) */
	if (vfd < 0) { say("open %s: %s (CONFIG_BT_HCIVHCI?)", vdev, strerror(errno)); return 2; }
	/* create a primary controller now (vhci auto-creates one after 1 s otherwise) */
	if (write(vfd, cr, 2) != 2) { say("vhci create: %s", strerror(errno)); return 2; }
	pf[0].fd = vfd; pf[0].events = POLLIN;
	if (poll(pf, 1, 3000) <= 0 || (r = read(vfd, b, sizeof(b))) < 4 || b[0] != 0xff) {
		say("vhci create: no index reply"); return 2;
	}
	idx = b[2] | b[3] << 8;
	say("hci%d created on %s, bridging %s (H4)", idx, vdev, tty);
	if (idxf && idxf[0]) { FILE *f = fopen(idxf, "w"); if (f) { fprintf(f, "%d\n", idx); fclose(f); } }

	pf[0].fd = vfd; pf[0].events = POLLIN; pf[1].fd = tfd; pf[1].events = POLLIN;
	while (!stop) {
		r = poll(pf, 2, -1);
		if (r < 0) { if (errno == EINTR) continue; say("poll: %s", strerror(errno)); break; }
		if (pf[0].revents & (POLLERR | POLLHUP | POLLNVAL)) { say("vhci hangup"); break; }
		if (pf[1].revents & (POLLERR | POLLNVAL)) { say("tty error/hangup"); break; }
		if (pf[0].revents & POLLIN) {	/* host -> controller: one packet per read, type byte included */
			r = read(vfd, b, sizeof(b));
			if (r < 0) { if (errno == EINTR || errno == EAGAIN) continue; say("read vhci: %s", strerror(errno)); break; }
			if (r == 0) { say("vhci EOF"); break; }
			switch (b[0]) { case 0x01: n_cmd++; break; case 0x02: n_acl_out++; break; case 0x03: n_sco_out++; break; }
			trace_pkt('>', b, r);
			if (b[0] == 0xff) continue;	/* vendor/ctl packets from vhci itself are not for the controller */
			/* Dec 18 test 100: the Unisoc firmware answers Write_Default_Link_Policy (0x080f) with 0x12 (invalid
			 * params), which aborts the kernel's HCI init -> answer it here with success, never forward it. */
			if (b[0] == 0x01 && r >= 4 && b[1] == 0x0f && b[2] == 0x08) {
				uint8_t cc[] = { 0x04, 0x0e, 0x04, 0x01, 0x0f, 0x08, 0x00 };
				say("answering cmd 0x080f (default link policy 0x%02x%02x) locally: firmware rejects it", r > 5 ? b[5] : 0, r > 4 ? b[4] : 0);
				if (write(vfd, cc, sizeof(cc)) != (ssize_t)sizeof(cc)) say("write vhci fake cc: %s", strerror(errno));
				continue;
			}
			if (write_all(tfd, b, r) < 0) { say("write %s (%d B): %s", tty, r, strerror(errno)); break; }
		}
		if (pf[1].revents & (POLLIN | POLLHUP)) {	/* controller -> host: byte stream */
			if (rbl >= RBSZ) { say("rx buffer full without a packet - dropping %d B", rbl); junk += rbl; rbl = 0; }
			r = read(tfd, rb + rbl, RBSZ - rbl);
			if (r < 0) { if (errno == EINTR || errno == EAGAIN) continue; say("read %s: %s", tty, strerror(errno)); break; }
			if (r == 0) { if (pf[1].revents & POLLHUP) { say("tty hangup"); break; } continue; }
			rbl += r;
			if (reassemble(emit_vhci) < 0) break;
		}
	}
	say("exit: host->ctrl cmd %ld acl %ld sco %ld; ctrl->host evt %ld acl %ld sco %ld iso %ld; skipped %ld B",
	    n_cmd, n_acl_out, n_sco_out, n_evt, n_acl_in, n_sco_in, n_iso_in, junk);
	if (idxf && idxf[0]) unlink(idxf);
	return 0;
}
