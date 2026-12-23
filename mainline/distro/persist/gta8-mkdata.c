/* gta8-mkdata TEMPLATE OUT: create the data image (a file on userdata) from a sparse ext4 template made on the PC.
 * Template: "GTA8DAT1", u64 size, u64 n, n * {u64 off, u64 len}, then the data of every extent.
 * Preallocates all space (no surprise ENOSPC later), keeps RESERVE free for Ubuntu Touch, writes OUT.new, fsyncs, renames. */
#define _GNU_SOURCE
#define _FILE_OFFSET_BITS 64
#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/statvfs.h>
#include <sys/stat.h>
#include <unistd.h>
#define RESERVE (2ULL << 30)
static char tmp[4096], dirbuf[4096];
static int die(const char *m) { int e = errno; if (tmp[0]) unlink(tmp); printf("gta8-mkdata: %s: %s\n", m, strerror(e)); return 1; }
static int rd(int f, void *b, size_t n) { char *p = b; while (n) { ssize_t r = read(f, p, n); if (r <= 0) return -1; p += r; n -= r; } return 0; }
int main(int c, char **v)
{
	static char buf[1 << 16]; char magic[8]; uint64_t size, n, (*x)[2]; struct statvfs s; struct stat st; int i, o, d;
	if (c != 3) return puts("usage: gta8-mkdata TEMPLATE OUT"), 1;
	if (!lstat(v[2], &st)) { errno = EEXIST; return die(v[2]); }
	if ((i = open(v[1], O_RDONLY)) < 0) return die(v[1]);
	if (rd(i, magic, 8) || memcmp(magic, "GTA8DAT1", 8) || rd(i, &size, 8) || rd(i, &n, 8) || !n || n > 65536) { errno = EINVAL; return die("bad template"); }
	x = calloc(n, 16);
	if (!x || rd(i, x, n * 16)) { errno = EINVAL; return die("bad extents"); }
	strncpy(dirbuf, v[2], sizeof(dirbuf) - 1); char *dn = dirname(dirbuf);
	if (statvfs(dn, &s)) return die("statvfs");
	uint64_t avail = (uint64_t)s.f_bavail * s.f_frsize;
	printf("gta8-mkdata: size %llu MiB, free %llu MiB\n", (unsigned long long)size >> 20, (unsigned long long)avail >> 20);
	if (avail < size + RESERVE) { errno = ENOSPC; return die("not enough room"); }
	snprintf(tmp, sizeof(tmp), "%s.new", v[2]); unlink(tmp);
	if ((o = open(tmp, O_RDWR | O_CREAT | O_EXCL, 0600)) < 0) { tmp[0] = 0; return die("create"); }
	if (fallocate(o, 0, 0, size)) return die("fallocate");
	for (uint64_t k = 0; k < n; k++) {
		uint64_t off = x[k][0], len = x[k][1];
		if (off + len > size) { errno = EINVAL; return die("extent outside the image"); }
		while (len) { size_t q = len < sizeof(buf) ? len : sizeof(buf); if (rd(i, buf, q)) { errno = EIO; return die("short template"); }
			if (pwrite(o, buf, q, off) != (ssize_t)q) return die("write");
			off += q; len -= q; }
	}
	if (fsync(o) || close(o) || rename(tmp, v[2])) return die("finish");
	tmp[0] = 0;
	if ((d = open(dn, O_RDONLY | O_DIRECTORY)) < 0 || fsync(d)) return die("dir fsync");
	puts("gta8-mkdata: created"); return 0;
}
