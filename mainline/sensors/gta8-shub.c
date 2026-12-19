// SPDX-License-Identifier: GPL-2.0
/*
 * gta8-shub: first contact with the Unisoc CM4 sensor hub (PM_SYS) on the
 * Samsung Galaxy Tab A8 (SM-X200, UMS512) from mainline Linux.
 *
 * Self-contained: direct MMIO on the AON mailbox ("sprd,mailbox" r1p2,
 * version 3, 0x320a0000), the sbuf ring header + rings in the 8 KiB SIPC
 * pool 0 (AP 0x0000dc00 = AON IRAM, CM4 view 0x2000bc00), shub packet
 * framing. No vendor SIPC/mailbox framework, no IRQ (we poll), so no
 * interrupt can storm: the three mailbox SPIs (82/83/84) are never requested
 * and stay disabled in the GIC.
 *
 * Protocol recap (vendor 4.14 tree, see sensors/NOTES.md):
 *  - smsg = one 64-bit mailbox mail {u8 ch, u8 type, u16 flag, u32 value}
 *    (little endian) sent to mailbox core 1 (CM4). CM4 mails come back in
 *    the AP outbox (block 0) and the "sensor" outbox (block 6).
 *  - sbuf channel 4 (spipe_pm): AP sends OPEN(0xBEEE), CM4 answers OPEN,
 *    CM4 sends CMD(SBUF_INIT), AP answers DONE(SBUF_INIT, header addr in
 *    the CM4 view). Ring updates are signalled with EVENT WRPTR/RDPTR.
 *  - header: u32 ringnr, then per ring {tx addr,size,rd,wr, rx addr,size,
 *    rd,wr}; tx = AP->CM4. Ring 0 = commands/wake data, ring 1 = non-wake.
 *  - shub packet: 7e 7e 7e 7e type subtype lenH lenL crcH crcL data crc16.
 *
 * Stages (bootarg gta8_shub.stage=N):
 *  0  log only: aon clock bit, mailbox status regs, the sbuf header the old
 *     kernel left in pool 0. Reads only.
 *  1  mailbox handshake + sbuf open on channel 4 + "get FW version".
 *  2  + download the accelerometer opcode blob (request_firmware), batch +
 *     enable handle 1, log gta8_shub.samples samples, disable.
 *
 * Never touches the PMIC, the PMIC watchdog, or the CM4 core reset.
 */
#define pr_fmt(fmt) "gta8-shub: " fmt

#include <linux/delay.h>
#include <linux/firmware.h>
#include <linux/io.h>
#include <linux/jiffies.h>
#include <linux/kthread.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/reboot.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/unaligned.h>
#include <linux/wait.h>

/* ---------------- parameters ---------------- */
static int stage;
module_param(stage, int, 0444);
MODULE_PARM_DESC(stage, "0=log only, 1=open+version, 2=+accel samples");
static int start_ms = 3000;
module_param(start_ms, int, 0444);
static int open_ms = 2000;
module_param(open_ms, int, 0444);
static bool retry_close = true;	/* no OPEN reply -> CLOSE, OPEN again */
module_param(retry_close, bool, 0444);
static bool force_done = true;	/* no CMD(SBUF_INIT) -> send DONE anyway */
module_param(force_done, bool, 0444);
static bool unblock = true;	/* inbox blocked toward CM4 -> reset that bit */
module_param(unblock, bool, 0444);
static bool reinit = true;	/* rewrite the ring header before OPEN */
module_param(reinit, bool, 0444);
static bool close_on_reboot;	/* vendor never closes at shutdown */
module_param(close_on_reboot, bool, 0444);
static int samples = 20;
module_param(samples, int, 0444);
static int period_ns = 100000000;	/* batch period; vendor HAL value unknown */
module_param(period_ns, int, 0444);
static char *fw = "shub_fw_accelerometer_bmi320";
module_param(fw, charp, 0444);
static bool send_cali = true;	/* also send <fw>_cali as the cali packet */
module_param(send_cali, bool, 0444);
static uint fusion_mode = 2;	/* vendor runtime value (ut-dmesg) */
module_param(fusion_mode, uint, 0444);
static int cm4_core = 1;	/* mailbox core id of the CM4 (sprd,dst <6 1 6>) */
module_param(cm4_core, int, 0444);
static int sensor_box = 6;	/* sprd,sensor = <6> */
module_param(sensor_box, int, 0444);
static uint cm4_base = 0x2000bc00;	/* pool 0 seen from the CM4 */
module_param(cm4_base, uint, 0444);
static uint hdr_off;		/* spipe_pm = first allocation in pool 0 */
module_param(hdr_off, uint, 0444);

/* ---------------- hardware ---------------- */
#define AON_APB		0x327d0000UL
#define AON_EB0		0x04
#define AON_SET		0x1000
#define MBOX_EB		BIT(2)		/* syscons = <&aon_apb 0x4 0x4> */

#define MB_ID		0x00
#define MB_MSG_L	0x04
#define MB_MSG_H	0x08
#define MB_TRI		0x0c
#define MB_FIFO_RST	0x10
#define MB_FIFO_STS	0x14
#define MB_IRQ_STS	0x18
#define MB_IRQ_MSK	0x1c
#define MB_LOCK		0x20
#define MB_DEPTH	0x24
#define MB_VERSION	0x28
#define MB_SPAN		0x1000
#define MB_NCORES	7
#define MB_FULL		BIT(2)
#define MB_RECV_BIT	24

/* smsg */
#define CH_PIPE		4
#define T_OPEN		1
#define T_CLOSE		2
#define T_EVENT		4
#define T_CMD		5
#define T_DONE		6
#define OPEN_MAGIC	0xBEEE
#define CLOSE_MAGIC	0xEDDD
#define SBUF_INIT_CMD	1
#define SBUF_INIT_DONE	2
#define EVT_WRPTR	1
#define EVT_RDPTR	2

/* sbuf layout of spipe_pm (live DT: ringnr 2, rx 0xb00, tx 0x180) */
#define RINGNR		2
#define TXSZ		0x180
#define RXSZ		0xb00
#define HDRSZ		(4 + RINGNR * 32)
#define R_TXA		0
#define R_TXS		4
#define R_TXR		8
#define R_TXW		12
#define R_RXA		16
#define R_RXS		20
#define R_RXR		24
#define R_RXW		28

/* shub */
#define SH_HDR		10
#define SH_MAXDATA	(1536 - 12)
#define SUB_ENABLE	0
#define SUB_DISABLE	1
#define SUB_BATCH	2
#define SUB_DATA	4
#define SUB_LOG		5
#define SUB_OPCODE	6
#define SUB_CALI	7
#define SUB_RESP	8
#define SUB_FWVERSION	0xcd	/* 0xc2 + 11 */
#define H_ACCEL		1
#define H_CALI_CFG	26
#define H_MAX		0xff
#define KNL_CMD		64
#define HAL_SEN_DATA	129

struct parser {
	int st;			/* 0 search, 1 header, 2 data */
	int n;			/* bytes in hdr / data */
	int magic;
	u16 len;
	u8 hdr[SH_HDR];
	u8 buf[1536];
};

struct shub {
	struct device *dev;
	void __iomem *inbox, *outbox, *smem, *aon;
	phys_addr_t smem_phys;
	resource_size_t smem_size;
	u32 depth;
	spinlock_t mblock;
	struct mutex txlock;
	struct task_struct *poller, *worker;
	wait_queue_head_t wq;
	bool ready, open_sent;
	int got_open, got_cmd;
	struct parser p[RINGNR];
	bool ver_ok;
	u32 version;
	bool resp_ok;
	u8 resp_sub, resp_status;
	int nsamp;
	bool accel_on;
	unsigned long other_msgs;
	struct notifier_block reboot_nb;
};

/* ---------------- mailbox ---------------- */
static u64 smsg(u8 ch, u8 type, u16 flag, u32 value)
{
	return ch | (u64)type << 8 | (u64)flag << 16 | (u64)value << 32;
}

static int mb_send(struct shub *s, u64 m)
{
	unsigned long fl;
	u32 sts;
	int i;

	spin_lock_irqsave(&s->mblock, fl);
	sts = readl(s->inbox + MB_FIFO_STS);
	/* v3: wait (bounded) until the previous mail to this core left the inbox */
	for (i = 0; i < 2000 && (sts & BIT(MB_RECV_BIT + cm4_core)) &&
	     !(sts & BIT(cm4_core)); i++) {
		udelay(1);
		sts = readl(s->inbox + MB_FIFO_STS);
	}
	if (sts & (BIT(cm4_core) | BIT(MB_RECV_BIT + cm4_core))) {
		spin_unlock_irqrestore(&s->mblock, fl);
		pr_err("mail 0x%016llx NOT sent: inbox sts 0x%08x (%s)\n", m, sts,
		       (sts & BIT(cm4_core)) ? "blocked" : "previous mail pending");
		return -EBUSY;
	}
	writel(lower_32_bits(m), s->inbox + MB_MSG_L);
	writel(upper_32_bits(m), s->inbox + MB_MSG_H);
	writel(cm4_core, s->inbox + MB_ID);
	writel(1, s->inbox + MB_TRI);
	spin_unlock_irqrestore(&s->mblock, fl);
	return 0;
}

static int send_smsg(struct shub *s, u8 type, u16 flag, u32 value)
{
	return mb_send(s, smsg(CH_PIPE, type, flag, value));
}

static u32 outbox_count(struct shub *s, void __iomem *b, u32 sts)
{
	u32 wr = (sts >> 16) & 0xff, rd = (sts >> 24) & 0xff;

	if (wr == rd)
		return (sts & MB_FULL) ? s->depth : 0;
	return wr > rd ? wr - rd : s->depth - rd + wr;
}

static void handle_msg(struct shub *s, int box, u32 id, u64 m);

/* pop every mail of one outbox block; log_only = drain stale mails */
static int outbox_drain(struct shub *s, int blk, bool log_only)
{
	void __iomem *b = s->outbox + blk * MB_SPAN;
	u32 sts = readl(b + MB_FIFO_STS), n, i, id;
	u64 m;

	n = outbox_count(s, b, sts);
	for (i = 0; i < n; i++) {
		m = readl(b + MB_MSG_L);
		m |= (u64)readl(b + MB_MSG_H) << 32;
		id = readl(b + MB_ID) & 7;
		writel(1, b + MB_TRI);
		if (log_only) {
			if (i < 16)
				pr_info("stale mail box%d from core %u: ch %llu type %llu flag 0x%04llx value 0x%08llx\n",
					blk, id, m & 0xff, (m >> 8) & 0xff,
					(m >> 16) & 0xffff, m >> 32);
		} else {
			handle_msg(s, blk, id, m);
		}
	}
	if (n)	/* same as the vendor rx irq handler: clear after reading */
		writel((sts & 0xff00) | 1, b + MB_IRQ_STS);
	return n;
}

/* ---------------- smem / rings ---------------- */
static void __iomem *ringhdr(struct shub *s, int i)
{
	return s->smem + hdr_off + 4 + i * 32;
}

static void __iomem *cm4_to_va(struct shub *s, u32 addr, u32 size)
{
	u64 off = (u64)addr - cm4_base;

	if (addr < cm4_base || off + size > s->smem_size)
		return NULL;
	return s->smem + off;
}

static void dump_header(struct shub *s, const char *when)
{
	u32 nr = readl(s->smem + hdr_off);
	int i;

	pr_info("%s: sbuf header @AP 0x%llx (CM4 0x%08x): ringnr %u\n", when,
		(u64)(s->smem_phys + hdr_off), cm4_base + hdr_off, nr);
	for (i = 0; i < RINGNR; i++) {
		void __iomem *h = ringhdr(s, i);

		pr_info("  ring%d tx addr 0x%08x size 0x%x rd %u wr %u | rx addr 0x%08x size 0x%x rd %u wr %u\n",
			i, readl(h + R_TXA), readl(h + R_TXS), readl(h + R_TXR),
			readl(h + R_TXW), readl(h + R_RXA), readl(h + R_RXS),
			readl(h + R_RXR), readl(h + R_RXW));
	}
}

static bool header_is_vendor(struct shub *s)
{
	u32 base = cm4_base + hdr_off;
	int i;

	if (readl(s->smem + hdr_off) != RINGNR)
		return false;
	for (i = 0; i < RINGNR; i++) {
		void __iomem *h = ringhdr(s, i);
		u32 tx = base + HDRSZ + (TXSZ + RXSZ) * i;

		if (readl(h + R_TXA) != tx || readl(h + R_TXS) != TXSZ ||
		    readl(h + R_RXA) != tx + TXSZ || readl(h + R_RXS) != RXSZ)
			return false;
	}
	return true;
}

static void header_init(struct shub *s)
{
	u32 base = cm4_base + hdr_off;
	int i;

	writel(RINGNR, s->smem + hdr_off);
	for (i = 0; i < RINGNR; i++) {
		void __iomem *h = ringhdr(s, i);
		u32 tx = base + HDRSZ + (TXSZ + RXSZ) * i;

		writel(tx, h + R_TXA);
		writel(TXSZ, h + R_TXS);
		writel(0, h + R_TXR);
		writel(0, h + R_TXW);
		writel(tx + TXSZ, h + R_RXA);
		writel(RXSZ, h + R_RXS);
		writel(0, h + R_RXR);
		writel(0, h + R_RXW);
	}
	wmb();
}

/* write bytes into tx ring 0 (commands); returns 0 or -errno */
static int ring_write(struct shub *s, const u8 *d, u32 len, int timeout_ms)
{
	void __iomem *h = ringhdr(s, 0), *base;
	unsigned long end = jiffies + msecs_to_jiffies(timeout_ms);
	u32 size = readl(h + R_TXS), wr, rd, n, i;

	base = cm4_to_va(s, readl(h + R_TXA), size);
	if (!base || !size)
		return -EFAULT;
	while (len) {
		if (!s->ready)
			return -ENODEV;
		wr = readl(h + R_TXW);
		rd = readl(h + R_TXR);
		n = size - (wr - rd);
		if ((int)n <= 0 || n > size) {
			if (time_after(jiffies, end)) {
				pr_err("tx ring full (rd %u wr %u)\n", rd, wr);
				return -ETIME;
			}
			usleep_range(1000, 2000);
			continue;
		}
		n = min(n, len);
		for (i = 0; i < n; i++)
			writeb(d[i], base + (wr + i) % size);
		wmb();
		writel(wr + n, h + R_TXW);
		if (wr == rd)	/* ring was empty: tell the CM4 (vendor rule) */
			send_smsg(s, T_EVENT, EVT_WRPTR, 0);
		d += n;
		len -= n;
	}
	return 0;
}

/* ---------------- shub packets ---------------- */
static u16 sh_fold(u32 sum)
{
	sum = (sum & 0xffff) + (sum >> 16);
	sum = (sum & 0xffff) + (sum >> 16);
	return ~sum;
}

static u16 sh_hdr_crc(const u8 *h)
{
	return sh_fold(0xfcfc + (h[4] << 8 | h[5]) + (h[6] << 8 | h[7]));
}

static u16 sh_data_crc(const u8 *d, u32 len)
{
	u32 sum = 0;

	for (; len >= 2; len -= 2, d += 2)
		sum += d[0] << 8 | d[1];
	if (len)
		sum += d[0] << 8;
	return sh_fold(sum);
}

static int shub_send(struct shub *s, u8 type, u8 sub, const void *data, u32 len)
{
	static const u8 none = 0xff;
	u8 *pkt;
	u16 crc;
	int ret;

	if (!len || !data) {	/* vendor: "no data command" = one 0xff byte */
		data = &none;
		len = 1;
	}
	if (len > SH_MAXDATA)
		return -EMSGSIZE;
	pkt = kmalloc(len + SH_HDR + 2, GFP_KERNEL);
	if (!pkt)
		return -ENOMEM;
	memset(pkt, 0x7e, 4);
	pkt[4] = type;
	pkt[5] = sub;
	pkt[6] = len >> 8;
	pkt[7] = len;
	crc = sh_hdr_crc(pkt);
	pkt[8] = crc >> 8;
	pkt[9] = crc;
	memcpy(pkt + SH_HDR, data, len);
	crc = sh_data_crc(data, len);
	pkt[SH_HDR + len] = crc >> 8;
	pkt[SH_HDR + len + 1] = crc;
	mutex_lock(&s->txlock);
	ret = ring_write(s, pkt, len + SH_HDR + 2, 500);
	mutex_unlock(&s->txlock);
	kfree(pkt);
	if (ret)
		pr_err("send type %u sub 0x%x len %u failed: %d\n", type, sub, len, ret);
	return ret;
}

/* IEEE754 single -> value * 1000 (no FPU in the kernel) */
static s64 f32_milli(u32 b)
{
	int e = (b >> 23) & 0xff, sh;
	u64 v = (u64)((b & 0x7fffff) | 0x800000) * 1000;

	if (!e)
		return 0;
	sh = e - 150;
	if (sh > 28)
		v = U64_MAX >> 2;
	else if (sh >= 0)
		v <<= sh;
	else
		v = sh <= -63 ? 0 : v >> -sh;
	return (b >> 31) ? -(s64)v : (s64)v;
}

static void dispatch(struct shub *s, int ring, u8 type, u8 sub, const u8 *d, u16 len)
{
	switch (sub) {
	case SUB_LOG:
		pr_info("[CM4] %.*s\n", (int)strnlen((const char *)d, len), d);
		return;
	case SUB_RESP:
		if (len >= 2) {
			pr_info("response: for subtype %u status %u\n", d[0], d[1]);
			s->resp_sub = d[0];
			s->resp_status = d[1];
			s->resp_ok = true;
			wake_up(&s->wq);
		}
		return;
	case SUB_FWVERSION:
		if (len == 5 && d[0] == KNL_CMD) {
			s->version = get_unaligned_le32(d + 1);
			s->ver_ok = true;
			wake_up(&s->wq);
		} else {
			pr_info("fwversion packet with len %u d0 %u\n", len, len ? d[0] : 0);
		}
		return;
	case SUB_DATA:
		if (len >= 20 && d[0] == HAL_SEN_DATA &&
		    get_unaligned_le16(d + 2) == H_ACCEL) {
			s->nsamp++;
			if (s->nsamp <= 3)
				print_hex_dump(KERN_INFO, "gta8-shub: accel raw ", DUMP_PREFIX_OFFSET,
					       16, 1, d, min_t(u16, len, 40), false);
			if (s->nsamp <= samples) {
				u32 x = get_unaligned_le32(d + 8);
				u32 y = get_unaligned_le32(d + 12);
				u32 z = get_unaligned_le32(d + 16);

				pr_info("accel #%d (ring %d, len %u): x %lld y %lld z %lld (milli, if float m/s^2) raw %08x %08x %08x\n",
					s->nsamp, ring, len, f32_milli(x), f32_milli(y),
					f32_milli(z), x, y, z);
			}
			wake_up(&s->wq);
		} else if (s->nsamp < 3) {
			pr_info("data packet type %u ring %d len %u d0 %u handle %u\n",
				type, ring, len, len ? d[0] : 0,
				len >= 4 ? get_unaligned_le16(d + 2) : 0);
		}
		return;
	default:
		pr_info("packet type %u subtype 0x%x len %u (ring %d)\n", type, sub, len, ring);
	}
}

static void parse(struct shub *s, int ring, u8 c)
{
	struct parser *p = &s->p[ring];
	u16 crc;

	switch (p->st) {
	case 0:		/* 4 x 0x7e */
		p->magic = (c == 0x7e) ? p->magic + 1 : 0;
		if (p->magic == 4) {
			memset(p->hdr, 0x7e, 4);
			p->n = 4;
			p->st = 1;
		}
		return;
	case 1:
		if (p->n == 4 && c == 0x7e)	/* 5th '~': still in the magic */
			return;
		p->hdr[p->n++] = c;
		if (p->n < SH_HDR)
			return;
		crc = p->hdr[8] << 8 | p->hdr[9];
		if (crc != sh_hdr_crc(p->hdr)) {
			pr_info_ratelimited("ring%d header crc 0x%04x != 0x%04x\n",
					    ring, crc, sh_hdr_crc(p->hdr));
			p->st = 0;
			p->magic = 0;
			return;
		}
		p->len = p->hdr[6] << 8 | p->hdr[7];
		if (p->len > SH_MAXDATA) {
			p->st = 0;
			p->magic = 0;
			return;
		}
		p->n = 0;
		p->st = 2;
		if (!p->len) {	/* no data, no data crc */
			dispatch(s, ring, p->hdr[4], p->hdr[5], p->buf, 0);
			p->st = 0;
			p->magic = 0;
		}
		return;
	case 2:
		p->buf[p->n++] = c;
		if (p->n < p->len + 2)
			return;
		crc = p->buf[p->len] << 8 | p->buf[p->len + 1];
		if (crc == sh_data_crc(p->buf, p->len))
			dispatch(s, ring, p->hdr[4], p->hdr[5], p->buf, p->len);
		else
			pr_info_ratelimited("ring%d type %u sub 0x%x len %u: data crc bad\n",
					    ring, p->hdr[4], p->hdr[5], p->len);
		p->st = 0;
		p->magic = 0;
		return;
	}
}

static void ring_read(struct shub *s, int i)
{
	void __iomem *h = ringhdr(s, i), *base;
	u32 size = readl(h + R_RXS), wr = readl(h + R_RXW), rd = readl(h + R_RXR), r;

	if (wr == rd || !size)
		return;
	base = cm4_to_va(s, readl(h + R_RXA), size);
	if (!base) {
		pr_err_ratelimited("ring%d rx addr 0x%08x outside pool\n", i, readl(h + R_RXA));
		return;
	}
	rmb();
	if (wr - rd > size)
		pr_err_ratelimited("ring%d rx overrun rd %u wr %u\n", i, rd, wr);
	for (r = rd; r != wr; r++)
		parse(s, i, readb(base + r % size));
	writel(wr, h + R_RXR);
	if (wr - rd >= size)	/* it was full: tell the CM4 there is room */
		send_smsg(s, T_EVENT, EVT_RDPTR, i);
}

/* ---------------- incoming smsg ---------------- */
static void handle_msg(struct shub *s, int box, u32 id, u64 m)
{
	u8 ch = m & 0xff, type = (m >> 8) & 0xff;
	u16 flag = (m >> 16) & 0xffff;
	u32 val = m >> 32;
	int i;

	if (ch != CH_PIPE || (id != cm4_core && id != sensor_box)) {
		if (s->other_msgs++ < 20)
			pr_info("mail box%d core %u ch %u type %u flag 0x%04x value 0x%08x (not ours, dropped)\n",
				box, id, ch, type, flag, val);
		return;
	}
	switch (type) {
	case T_OPEN:
		pr_info("CM4 -> OPEN ch4 flag 0x%04x (box%d)\n", flag, box);
		if (s->ready) {	/* re-open by the CM4: vendor drops old rx, acks */
			for (i = 0; i < RINGNR; i++)
				writel(readl(ringhdr(s, i) + R_RXW), ringhdr(s, i) + R_RXR);
			s->ready = false;
			send_smsg(s, T_OPEN, OPEN_MAGIC, 0);
		}
		/* before our OPEN: vendor marks the channel WAITING and treats
		 * its own OPEN as already answered */
		s->got_open++;
		break;
	case T_CLOSE:
		pr_info("CM4 -> CLOSE ch4 flag 0x%04x, acking\n", flag);
		for (i = 0; i < RINGNR; i++)
			writel(readl(ringhdr(s, i) + R_RXW), ringhdr(s, i) + R_RXR);
		s->ready = false;
		send_smsg(s, T_CLOSE, CLOSE_MAGIC, 0);
		break;
	case T_CMD:
		pr_info("CM4 -> CMD flag 0x%04x value 0x%08x\n", flag, val);
		if (flag == SBUF_INIT_CMD && !s->ready) {
			if (!send_smsg(s, T_DONE, SBUF_INIT_DONE, cm4_base + hdr_off)) {
				s->ready = true;
				pr_info("sent DONE(SBUF_INIT, 0x%08x): sbuf READY\n", cm4_base + hdr_off);
			}
		}
		s->got_cmd++;
		break;
	case T_EVENT:
		break;		/* rings are polled anyway */
	default:
		pr_info("CM4 -> type %u flag 0x%04x value 0x%08x\n", type, flag, val);
	}
	wake_up(&s->wq);
}

static int poll_thread(void *data)
{
	struct shub *s = data;
	int i;

	while (!kthread_should_stop()) {
		outbox_drain(s, 0, false);
		if (sensor_box != 0)
			outbox_drain(s, sensor_box, false);
		if (s->ready)
			for (i = 0; i < RINGNR; i++)
				ring_read(s, i);
		usleep_range(1000, 2000);
	}
	return 0;
}

/* ---------------- stage 0 ---------------- */
static void log_mailbox(struct shub *s)
{
	int i;

	pr_info("mailbox inbox(AP) sts 0x%08x irq_sts 0x%08x irq_msk 0x%08x | outbox depth %u version 0x%08x\n",
		readl(s->inbox + MB_FIFO_STS), readl(s->inbox + MB_IRQ_STS),
		readl(s->inbox + MB_IRQ_MSK), readl(s->outbox + MB_DEPTH) + 1,
		readl(s->outbox + MB_VERSION));
	for (i = 0; i < MB_NCORES; i++) {
		void __iomem *o = s->outbox + i * MB_SPAN;
		u32 sts = readl(o + MB_FIFO_STS);

		pr_info("  outbox%d sts 0x%08x (%u pending) irq_sts 0x%08x irq_msk 0x%08x\n",
			i, sts, outbox_count(s, o, sts), readl(o + MB_IRQ_STS),
			readl(o + MB_IRQ_MSK));
	}
}

static void log_old_state(struct shub *s)
{
	int i;

	dump_header(s, "old kernel's");
	pr_info("header %s the vendor spipe_pm layout (ringnr 2, tx 0x180, rx 0xb00 @CM4 0x%08x)\n",
		header_is_vendor(s) ? "MATCHES" : "does NOT match", cm4_base + hdr_off);
	for (i = 0; i < RINGNR; i++) {
		void __iomem *h = ringhdr(s, i);

		pr_info("  ring%d unread by AP: %d bytes, unread by CM4: %d bytes\n", i,
			(int)(readl(h + R_RXW) - readl(h + R_RXR)),
			(int)(readl(h + R_TXW) - readl(h + R_TXR)));
	}
	/* channels 5 (slog_pm) and 6 (sctl_pm) follow in the same pool */
	if (s->smem_size >= 0x2000)
		pr_info("pool words @0x1948: %08x %08x %08x  @0x1e70: %08x %08x %08x\n",
		readl(s->smem + 0x1948), readl(s->smem + 0x194c), readl(s->smem + 0x1950),
		readl(s->smem + 0x1e70), readl(s->smem + 0x1e74), readl(s->smem + 0x1e78));
}

/* ---------------- stage 1/2 ---------------- */
static bool wait_for(struct shub *s, bool *flag, int ms)
{
	return wait_event_timeout(s->wq, READ_ONCE(*flag), msecs_to_jiffies(ms)) > 0;
}

static int do_open(struct shub *s)
{
	int try, g;

	for (try = 0; try < (retry_close ? 2 : 1); try++) {
		bool early = !try && READ_ONCE(s->got_open);

		if (try) {
			pr_info("no OPEN reply in %d ms: sending CLOSE, then OPEN again\n", open_ms);
			send_smsg(s, T_CLOSE, CLOSE_MAGIC, 0);
			msleep(300);
		}
		g = READ_ONCE(s->got_open);
		s->open_sent = true;
		if (send_smsg(s, T_OPEN, OPEN_MAGIC, 0))
			continue;
		pr_info("sent OPEN ch4 to core %d (try %d)%s\n", cm4_core, try + 1,
			early ? ", CM4 had already sent OPEN" : "");
		if (early || wait_event_timeout(s->wq, READ_ONCE(s->got_open) != g || s->ready,
				       msecs_to_jiffies(open_ms))) {
			pr_info("OPEN handshake done (try %d)\n", try + 1);
			break;
		}
	}
	if (!READ_ONCE(s->ready) &&
	    !wait_for(s, &s->ready, 2000)) {
		if (!force_done) {
			pr_err("FAIL: no CMD(SBUF_INIT) from the CM4\n");
			return -ETIMEDOUT;
		}
		pr_info("no CMD(SBUF_INIT) in 2 s: sending DONE(SBUF_INIT, 0x%08x) unasked\n",
			cm4_base + hdr_off);
		if (send_smsg(s, T_DONE, SBUF_INIT_DONE, cm4_base + hdr_off))
			return -EIO;
		s->ready = true;
	}
	return 0;
}

static int get_version(struct shub *s)
{
	int i;

	for (i = 0; i < 15; i++) {
		s->ver_ok = false;
		if (!shub_send(s, H_MAX, SUB_FWVERSION, NULL, 0) &&
		    wait_for(s, &s->ver_ok, 300)) {
			pr_info("CM4 version %u (try %d)\n", s->version, i + 1);
			return 0;
		}
		pr_info("get version: no answer (try %d)\n", i + 1);
		msleep(1000);
	}
	pr_err("FAIL: no version answer after 15 tries\n");
	return -ETIMEDOUT;
}

static int cmd_resp(struct shub *s, u8 type, u8 sub, const void *d, u32 len)
{
	int i;

	for (i = 0; i < 10; i++) {
		s->resp_ok = false;
		if (shub_send(s, type, sub, d, len))
			return -EIO;
		if (wait_for(s, &s->resp_ok, 300) && s->resp_sub == sub)
			return s->resp_status;
		msleep(200);
	}
	return -ETIMEDOUT;
}

static void do_accel(struct shub *s)
{
	const struct firmware *f = NULL, *c = NULL;
	char name[96];
	u8 batch[12];
	int ret, n0;

	ret = request_firmware(&f, fw, s->dev);
	if (ret) {
		pr_err("stage 2: firmware %s not found (%d) - put it in the initramfs /lib/firmware\n",
		       fw, ret);
		return;
	}
	ret = cmd_resp(s, H_ACCEL, SUB_OPCODE, f->data, f->size);
	pr_info("opcode %s (%zu B) -> %s (%d)\n", fw, f->size,
		ret == 0 ? "init sensor success" : "FAILED", ret);
	release_firmware(f);
	if (ret)
		return;

	snprintf(name, sizeof(name), "%s_cali", fw);
	if (send_cali && !request_firmware_direct(&c, name, s->dev)) {
		u32 len = 8 + c->size + 4;
		u8 *buf = kzalloc(len, GFP_KERNEL);

		if (buf && c->size < 256) {
			buf[3] = c->size;	/* order: mag prox light ACC gyro pres fusion color */
			buf[6] = 4;
			memcpy(buf + 8, c->data, c->size);
			put_unaligned_le32(fusion_mode, buf + 8 + c->size);
			ret = shub_send(s, H_CALI_CFG, SUB_CALI, buf, len);
			pr_info("cali packet (acc %zu B, fusion %u) sent: %d\n", c->size, fusion_mode, ret);
		}
		kfree(buf);
		release_firmware(c);
	} else if (send_cali) {
		pr_info("no %s, skipping the cali packet\n", name);
	}

	put_unaligned_le32(period_ns, batch);
	put_unaligned_le64(0, batch + 4);
	ret = shub_send(s, H_ACCEL, SUB_BATCH, batch, sizeof(batch));
	pr_info("batch handle 1 period %d: %d\n", period_ns, ret);
	n0 = s->nsamp;
	ret = shub_send(s, H_ACCEL, SUB_ENABLE, NULL, 0);
	s->accel_on = !ret;
	pr_info("enable handle 1: %d\n", ret);
	wait_event_timeout(s->wq, s->nsamp - n0 >= samples, msecs_to_jiffies(15000));
	pr_info("accel: %d samples in the window (wanted %d)%s\n", s->nsamp - n0, samples,
		s->nsamp == n0 ? " - FAIL: no data (try gta8_shub.period_ns=100 or 66667)" : "");
	ret = shub_send(s, H_ACCEL, SUB_DISABLE, NULL, 0);
	if (!ret)
		s->accel_on = false;
	pr_info("disable handle 1: %d\n", ret);
}

static int reboot_fn(struct notifier_block *nb, unsigned long action, void *data)
{
	struct shub *s = container_of(nb, struct shub, reboot_nb);

	if (s->ready && s->accel_on)	/* vendor reboot notifier: disable what is on */
		pr_info("reboot: disable accel: %d\n",
			shub_send(s, H_ACCEL, SUB_DISABLE, NULL, 0));
	if (close_on_reboot && s->ready) {
		s->ready = false;
		pr_info("reboot: CLOSE ch4: %d\n", send_smsg(s, T_CLOSE, CLOSE_MAGIC, 0));
	}
	return NOTIFY_DONE;
}

static int worker(void *data)
{
	struct shub *s = data;
	u32 eb, sts;
	int n;

	msleep(start_ms);
	eb = readl(s->aon + AON_EB0);
	pr_info("stage %d start: aon eb0 0x%08x (mailbox clock %s)\n", stage, eb,
		(eb & MBOX_EB) ? "on" : "OFF");
	if (!(eb & MBOX_EB)) {
		if (stage == 0) {
			pr_err("mailbox clock off: not touching the mailbox in stage 0\n");
			return 0;
		}
		writel(MBOX_EB, s->aon + AON_SET + AON_EB0);
		pr_info("mailbox clock enabled: eb0 now 0x%08x\n", readl(s->aon + AON_EB0));
	}
	s->depth = (readl(s->outbox + MB_DEPTH) & 0xff) + 1;
	log_mailbox(s);
	log_old_state(s);
	if (stage == 0) {
		pr_info("stage 0 done (read only). next: gta8_shub.stage=1\n");
		return 0;
	}

	n = outbox_drain(s, 0, true);
	if (sensor_box)
		n += outbox_drain(s, sensor_box, true);
	pr_info("drained %d stale mails\n", n);
	sts = readl(s->inbox + MB_FIFO_STS);
	if (sts & BIT(cm4_core)) {
		pr_info("inbox blocked toward core %d (sts 0x%08x)%s\n", cm4_core, sts,
			unblock ? ": resetting that block bit" : "");
		if (unblock) {
			writel(BIT(cm4_core), s->inbox + MB_FIFO_RST);
			pr_info("inbox sts now 0x%08x\n", readl(s->inbox + MB_FIFO_STS));
		}
	}
	if (reinit) {
		header_init(s);
		dump_header(s, "new");
	}

	s->poller = kthread_run(poll_thread, s, "gta8-shub-poll");
	if (IS_ERR(s->poller)) {
		s->poller = NULL;
		return 0;
	}
	s->reboot_nb.notifier_call = reboot_fn;
	register_reboot_notifier(&s->reboot_nb);

	if (do_open(s)) {
		pr_err("FAIL: sbuf channel 4 not ready\n");
		goto out;
	}
	if (get_version(s))
		goto out;
	if (stage >= 2)
		do_accel(s);
out:
	dump_header(s, "end");
	pr_info("stage %d finished (got_open %d got_cmd %d other mails %lu)\n",
		stage, s->got_open, s->got_cmd, s->other_msgs);
	return 0;
}

/* ---------------- platform glue ---------------- */
static int shub_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct resource *r[3];
	struct shub *s;
	int i;

	s = devm_kzalloc(dev, sizeof(*s), GFP_KERNEL);
	if (!s)
		return -ENOMEM;
	s->dev = dev;
	spin_lock_init(&s->mblock);
	mutex_init(&s->txlock);
	init_waitqueue_head(&s->wq);
	for (i = 0; i < 3; i++) {
		r[i] = platform_get_resource(pdev, IORESOURCE_MEM, i);
		if (!r[i])
			return dev_err_probe(dev, -EINVAL, "reg %d missing\n", i);
	}
	/* no request_mem_region: plain mappings, nothing else owns these */
	s->inbox = devm_ioremap(dev, r[0]->start, resource_size(r[0]));
	s->outbox = devm_ioremap(dev, r[1]->start, resource_size(r[1]));
	s->smem = devm_ioremap(dev, r[2]->start, resource_size(r[2]));
	s->aon = devm_ioremap(dev, AON_APB, 0x2000);
	if (!s->inbox || !s->outbox || !s->smem || !s->aon)
		return -ENOMEM;
	s->smem_size = resource_size(r[2]);
	s->smem_phys = r[2]->start;
	if (hdr_off + HDRSZ + RINGNR * (TXSZ + RXSZ) > s->smem_size)
		return dev_err_probe(dev, -EINVAL, "hdr_off 0x%x too big\n", hdr_off);
	if (cm4_core < 0 || cm4_core >= MB_NCORES || sensor_box < 0 || sensor_box >= MB_NCORES)
		return -EINVAL;
	platform_set_drvdata(pdev, s);
	pr_info("probe: inbox %pR outbox %pR smem %pR, stage %d (start in %d ms)\n",
		r[0], r[1], r[2], stage, start_ms);
	s->worker = kthread_run(worker, s, "gta8-shub");
	return PTR_ERR_OR_ZERO(s->worker);
}

static void shub_remove(struct platform_device *pdev)
{
	struct shub *s = platform_get_drvdata(pdev);

	if (s->poller) {
		unregister_reboot_notifier(&s->reboot_nb);
		kthread_stop(s->poller);
	}
}

static const struct of_device_id shub_of[] = {
	{ .compatible = "samsung,gta8-shub" },
	{ }
};
MODULE_DEVICE_TABLE(of, shub_of);

static struct platform_driver shub_driver = {
	.probe = shub_probe,
	.remove = shub_remove,
	.driver = {
		.name = "gta8-shub",
		.of_match_table = shub_of,
		.suppress_bind_attrs = true,
	},
};
module_platform_driver(shub_driver);

MODULE_DESCRIPTION("Galaxy Tab A8 CM4 sensor hub first contact");
MODULE_LICENSE("GPL");
