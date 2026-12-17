// SPDX-License-Identifier: GPL-2.0
/* Read-only MMIO range dumper: writes "base len" to /proc/gta8_rdump, read it back as hex words.
 * Reads ONLY (readl). Reading a powered-off block can SError -> only use while that block is running. */
#include <linux/module.h>
#include <linux/io.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/uaccess.h>

static unsigned long base;
static unsigned int len;

static int rd_show(struct seq_file *m, void *v)
{
	void __iomem *p;
	unsigned int i;

	if (!base || !len || len > 0x10000)
		return 0;
	p = ioremap(base, len);
	if (!p)
		return -ENOMEM;
	for (i = 0; i < len; i += 4) {
		if ((i & 0xf) == 0)
			seq_printf(m, "%08lx:", base + i);
		seq_printf(m, " %08x", readl(p + i));
		if ((i & 0xf) == 0xc)
			seq_putc(m, '\n');
	}
	iounmap(p);
	return 0;
}

static int rd_open(struct inode *i, struct file *f) { return single_open(f, rd_show, NULL); }

static ssize_t rd_write(struct file *f, const char __user *u, size_t n, loff_t *o)
{
	char b[64];

	if (n >= sizeof(b))
		return -EINVAL;
	if (copy_from_user(b, u, n))
		return -EFAULT;
	b[n] = 0;
	if (sscanf(b, "%lx %x", &base, &len) != 2)
		return -EINVAL;
	return n;
}

static const struct file_operations rd_fops = {
	.open = rd_open, .read = seq_read, .llseek = seq_lseek, .release = single_release, .write = rd_write,
};

static int __init rd_init(void) { return proc_create("gta8_rdump", 0600, NULL, &rd_fops) ? 0 : -ENOMEM; }
static void __exit rd_exit(void) { remove_proc_entry("gta8_rdump", NULL); }
module_init(rd_init);
module_exit(rd_exit);
MODULE_LICENSE("GPL");
