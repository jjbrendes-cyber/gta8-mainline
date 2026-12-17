#!/bin/bash
# Mainline tree (~/code/mainline): add gta8-seclog, a tiny console that writes the kernel log into
# Samsung's sec_log_buf at 0x8f200000 (2 MB, same layout as drivers/samsung/debug/sec_log_buf.c:
# u32 boot_cnt, u32 magic "LOGM", u32 idx, u32 prev_idx, char buf[]). After the reset, the normal
# (Samsung 4.14) kernel shows it as /proc/last_kmsg = our serial console for mainline jumps.
# Address/size come from the normal kernel's cmdline "sec_log=0x200000@0x8f200000"; the region lies in
# reserved-memory sec_debug_region@8F000000, which the jump DT must keep (no-map).
# Undo: cd ~/code/mainline && git checkout drivers/misc/Makefile && rm drivers/misc/gta8-seclog.c
set -e
cd ~/code/mainline
cat > drivers/misc/gta8-seclog.c <<'C'
// SPDX-License-Identifier: GPL-2.0
/* Galaxy Tab A8: mirror the kernel log into Samsung's sec_log_buf (read back as /proc/last_kmsg). */
#include <linux/console.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/printk.h>

#define GTA8_SECLOG_BASE	0x8f200000UL
#define GTA8_SECLOG_SIZE	0x200000UL
#define GTA8_SECLOG_MAGIC	0x4d474f4c	/* "LOGM" */

struct gta8_seclog { u32 boot_cnt, magic, idx, prev_idx; char buf[]; };
static struct gta8_seclog *sl;
static size_t sl_bufsz;
/* second copy in the last 1 MB of faceid-mem (reserved, unused on Ubuntu Touch): survives extra
 * normal-kernel boots that wrap sec_log_buf. Read back with the 4.14 module mlogdump (/proc/gta8_mlog). */
#define GTA8_MLOG_BASE	0xefeae000UL
#define GTA8_MLOG_SIZE	0x100000UL
#define GTA8_MLOG_MAGIC	0x474c4d47	/* "GMLG" */
struct gta8_mlog { u32 magic, idx, bufsz, rsv; char buf[]; };
static struct gta8_mlog *ml;

static void gta8_seclog_write(struct console *c, const char *s, unsigned int n)
{
	size_t idx, f;

	if (ml) {
		size_t mi = ml->idx % ml->bufsz, mf = min_t(size_t, n, ml->bufsz - mi);

		memcpy(&ml->buf[mi], s, mf);
		if (n > mf)
			memcpy(ml->buf, s + mf, n - mf);
		ml->idx += n;
	}
	if (!sl)
		return;
	idx = sl->idx % sl_bufsz;
	f = min_t(size_t, n, sl_bufsz - idx);
	memcpy(&sl->buf[idx], s, f);
	if (n > f)
		memcpy(sl->buf, s + f, n - f);
	sl->idx += n;
}

static struct console gta8_seclog_con = {
	.name	= "gta8seclog",
	.write	= gta8_seclog_write,
	.flags	= CON_PRINTBUFFER | CON_ENABLED | CON_ANYTIME,
	.index	= -1,
};

static int __init gta8_seclog_init(void)
{
	static const char hdr[] = "\n===== gta8-seclog: MAINLINE kexec boot log starts here =====\n";

	ml = memremap(GTA8_MLOG_BASE, GTA8_MLOG_SIZE, MEMREMAP_WC);
	if (ml) {
		ml->magic = GTA8_MLOG_MAGIC;
		ml->idx = 0;
		ml->bufsz = GTA8_MLOG_SIZE - sizeof(*ml);
	}
	sl = memremap(GTA8_SECLOG_BASE, GTA8_SECLOG_SIZE, MEMREMAP_WC);
	if (!sl)
		return -ENOMEM;
	sl_bufsz = GTA8_SECLOG_SIZE - sizeof(*sl);
	sl->magic = GTA8_SECLOG_MAGIC;
	sl->idx = 0;
	sl->prev_idx = 0;
	gta8_seclog_write(NULL, hdr, sizeof(hdr) - 1);
	register_console(&gta8_seclog_con);
	pr_info("gta8-seclog: mirroring kernel log to 0x%lx\n", GTA8_SECLOG_BASE);
	return 0;
}
core_initcall(gta8_seclog_init);
C
true; grep -q gta8-seclog drivers/misc/Makefile || echo 'obj-y += gta8-seclog.o' >> drivers/misc/Makefile
echo SECLOG_ADDED
