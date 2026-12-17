// 4.14 (normal kernel) READ-ONLY reader for the mainline log mirror at 0xefeae000 (1 MB, "GMLG").
// Load, then read /proc/gta8_mlog, then rmmod. Never writes the region.
#include <linux/module.h>
#include <linux/io.h>
#include <linux/proc_fs.h>
#include <linux/uaccess.h>
#include <linux/vmalloc.h>
#define B 0xefeae000UL
#define SZ 0x100000UL
struct mlog { u32 magic, idx, bufsz, rsv; char buf[]; };
static char *lin; static size_t linlen;
static ssize_t rd(struct file *f, char __user *u, size_t n, loff_t *p)
{ return simple_read_from_buffer(u, n, p, lin, linlen); }
static const struct file_operations fops = { .read = rd };
static int __init in(void)
{
	struct mlog *m = memremap(B, SZ, MEMREMAP_WB);
	size_t bs, head, idx;
	if (!m) return -ENOMEM;
	bs = SZ - sizeof(*m);
	pr_info("gta8-mlogdump: magic 0x%x idx %u bufsz %u\n", m->magic, m->idx, m->bufsz);
	lin = vmalloc(bs);
	if (m->magic == 0x474c4d47 && m->bufsz == bs && lin) {
		idx = m->idx;
		if (idx > bs) { head = idx % bs; memcpy(lin, &m->buf[head], bs - head); memcpy(lin + bs - head, m->buf, head); linlen = bs; }
		else { memcpy(lin, m->buf, idx); linlen = idx; }
	}
	memunmap(m);
	proc_create("gta8_mlog", 0400, NULL, &fops);
	return 0;
}
static void __exit out(void) { remove_proc_entry("gta8_mlog", NULL); vfree(lin); }
module_init(in); module_exit(out);
MODULE_LICENSE("GPL");
