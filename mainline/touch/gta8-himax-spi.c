// SPDX-License-Identifier: GPL-2.0-only
/*
 * Himax HX83102E (TDDI) touchscreen over SPI - Samsung Galaxy Tab A8 (SM-X200)
 *
 * Minimal mainline driver written from Samsung's 4.14 vendor driver
 * (drivers/input/touchscreen/Tab_A8/hxchipset). See NOTES.md next to this file.
 *
 * The HX83102E is "zero flash": its MCU runs firmware out of SRAM that the
 * host uploads after every reset. Default behaviour of this driver is to
 * NOT touch reset and NOT upload anything - it assumes the firmware loaded by
 * the previous (kexec'ing) kernel is still running and just reads the event
 * stack on every interrupt. Load with fw_upload=1 to run the vendor's
 * reset + SRAM upload sequence (needs the reset gpio and a firmware file).
 *
 * SPI wire format (vendor himax_platform.c):
 *   write: F2 <cmd> <data...>
 *   read:  F3 <cmd> 00 <data clocked out...>   (one full-duplex transfer)
 * AHB register access goes through bus cmds 0x00 (addr+data), 0x0C (dir),
 * 0x08 (rdata), 0x13/0x0D (burst config). Touch events: bus read of cmd 0x30.
 */

#include <linux/bits.h>
#include <linux/delay.h>
#include <linux/firmware.h>
#include <linux/gpio/consumer.h>
#include <linux/input.h>
#include <linux/input/mt.h>
#include <linux/input/touchscreen.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/slab.h>
#include <linux/spi/spi.h>
#include <linux/unaligned.h>

/* SPI framing */
#define HX_SPI_WRITE		0xF2
#define HX_SPI_READ		0xF3
#define HX_SPI_READ_HDR		3

/* Bus (pseudo-register) commands */
#define HX_BUS_AHB_ADDR		0x00	/* 4 addr bytes LE (+ data for write) */
#define HX_BUS_AHB_RDATA	0x08
#define HX_BUS_AHB_DIR		0x0C	/* write 0x00 = read access */
#define HX_BUS_INCR4		0x0D	/* 0x10 | auto-increment(1) */
#define HX_BUS_CONTI		0x13	/* 0x31 = continuous */
#define HX_BUS_EVENT_STACK	0x30
#define HX_BUS_PSW_LB		0x31
#define HX_BUS_PSW_UB		0x32

/* AHB registers */
#define HX_REG_SYSTEM_RESET	0x90000018
#define HX_REG_RELOAD_ACTIVE	0x90000048
#define HX_REG_CTRL_FW		0x9000005C
#define HX_REG_CS_STATE		0x900000A8
#define HX_REG_IC_ID		0x900000D0
#define HX_REG_RESET_EVENT	0x900000E4
#define HX_REG_TCON_RST		0x80020020
#define HX_REG_CRC_STATUS	0x80050000
#define HX_REG_CRC_RESULT	0x80050018
#define HX_REG_CRC_ADDR		0x80050020
#define HX_REG_CRC_CMD		0x80050028
#define HX_REG_FLASH_RELOAD	0x10007F00
#define HX_REG_SORTING_MODE	0x10007F04
#define HX_REG_HAND_BLADE	0x10007F28
#define HX_REG_SET_FRAME	0x10007294
#define HX_REG_RELOAD_DONE	0x100072C0
#define HX_REG_RAW_OUT_SEL	0x100072EC

/* Event packet (10 points, Samsung SEC_PALM_FUNC layout) */
#define HX_MAX_POINTS		10
#define HX_COORD_SIZE		(HX_MAX_POINTS * 4)		/* 40 */
#define HX_AREA_SIZE		(DIV_ROUND_UP(HX_MAX_POINTS, 4) * 4) /* 12 */
#define HX_INFO_OFF		(HX_COORD_SIZE + HX_AREA_SIZE)	/* 52 */
#define HX_CSUM_LEN		(HX_INFO_OFF + 4)		/* 56 */
#define HX_SEC_INFO_SIZE	24
#define HX_EVENT_SIZE		(HX_CSUM_LEN + HX_SEC_INFO_SIZE) /* 80 */

/* Firmware upload */
#define HX_FW_PART_TABLE	0x10000
#define HX_DSRAM_SIZE		0x8000
#define HX_FW_CHUNK		4096

#define HX_ID_HX83102E		0x83102e

static bool fw_upload;
module_param(fw_upload, bool, 0444);
MODULE_PARM_DESC(fw_upload, "Pulse reset and upload firmware at probe (default: no, keep running fw)");

static char *fw_name = "himax/hx83102e_xy_hsd_firmware.bin";
module_param(fw_name, charp, 0444);
MODULE_PARM_DESC(fw_name, "Firmware file for fw_upload=1");

static bool kick_active;
module_param(kick_active, bool, 0444);
MODULE_PARM_DESC(kick_active, "Write the 'reload to active' handshake (0x90000048=0xEC) at probe");

static int dump_events = 3;
module_param(dump_events, int, 0644);
MODULE_PARM_DESC(dump_events, "Hex-dump this many raw events to the log (debug)");

struct gta8_hx {
	struct spi_device *spi;
	struct input_dev *input;
	struct gpio_desc *reset;
	struct firmware fw;		/* own copy: the file is only in the initramfs */
	unsigned int excp;		/* exception events in a row */
	unsigned int recoveries;
	unsigned long recover_at;	/* jiffies: not before */
	struct touchscreen_properties prop;
	struct mutex bus_lock;
	u8 *tx;
	u8 *rx;
	size_t buf_size;
	u8 event[HX_EVENT_SIZE];
	unsigned int bad_csum;
};

/* ---------------- bus level ---------------- */

static int hx_bus_write(struct gta8_hx *ts, u8 cmd, const u8 *data, size_t len)
{
	/* spi-sprd rejects word_delay units other than SCK (-EINVAL), and the default unit is usecs */
	struct spi_transfer t = { .tx_buf = ts->tx, .len = len + 2,
				  .word_delay = { .value = 0, .unit = SPI_DELAY_UNIT_SCK } };
	int ret;

	if (len + 2 > ts->buf_size)
		return -EINVAL;

	mutex_lock(&ts->bus_lock);
	ts->tx[0] = HX_SPI_WRITE;
	ts->tx[1] = cmd;
	memcpy(ts->tx + 2, data, len);
	ret = spi_sync_transfer(ts->spi, &t, 1);
	mutex_unlock(&ts->bus_lock);
	return ret;
}

static int hx_bus_write1(struct gta8_hx *ts, u8 cmd, u8 val)
{
	return hx_bus_write(ts, cmd, &val, 1);
}

static int hx_bus_read(struct gta8_hx *ts, u8 cmd, u8 *data, size_t len)
{
	struct spi_transfer t = {
		.word_delay = { .value = 0, .unit = SPI_DELAY_UNIT_SCK },
		.tx_buf = ts->tx,
		.rx_buf = ts->rx,
		.len = len + HX_SPI_READ_HDR,
	};
	int ret;

	if (len + HX_SPI_READ_HDR > ts->buf_size)
		return -EINVAL;

	mutex_lock(&ts->bus_lock);
	memset(ts->tx, 0, t.len);
	ts->tx[0] = HX_SPI_READ;
	ts->tx[1] = cmd;
	ts->tx[2] = 0x00;	/* dummy */
	ret = spi_sync_transfer(ts->spi, &t, 1);
	if (!ret)
		memcpy(data, ts->rx + HX_SPI_READ_HDR, len);
	mutex_unlock(&ts->bus_lock);
	return ret;
}

/* ---------------- AHB register access ---------------- */

static int hx_burst_enable(struct gta8_hx *ts, bool auto_inc)
{
	int ret;

	ret = hx_bus_write1(ts, HX_BUS_CONTI, 0x31);
	if (ret)
		return ret;
	return hx_bus_write1(ts, HX_BUS_INCR4, 0x10 | (auto_inc ? 1 : 0));
}

static int hx_reg_read(struct gta8_hx *ts, u32 addr, u8 *buf, size_t len)
{
	u8 a[4];
	int ret;

	ret = hx_burst_enable(ts, len > 4);
	if (ret)
		return ret;
	put_unaligned_le32(addr, a);
	ret = hx_bus_write(ts, HX_BUS_AHB_ADDR, a, 4);
	if (ret)
		return ret;
	ret = hx_bus_write1(ts, HX_BUS_AHB_DIR, 0x00);
	if (ret)
		return ret;
	ret = hx_bus_read(ts, HX_BUS_AHB_RDATA, buf, len);
	if (ret)
		return ret;
	if (len > 4)
		ret = hx_burst_enable(ts, false);
	return ret;
}

static int hx_reg_read32(struct gta8_hx *ts, u32 addr, u32 *val)
{
	u8 b[4];
	int ret = hx_reg_read(ts, addr, b, 4);

	if (!ret)
		*val = get_unaligned_le32(b);
	return ret;
}

/* addr(4, LE) + data in one bus write of cmd 0x00 */
static int hx_reg_write(struct gta8_hx *ts, u32 addr, const u8 *data, size_t len)
{
	size_t off = 0;
	int ret;

	ret = hx_burst_enable(ts, len > 4);
	if (ret)
		return ret;

	while (off < len) {
		size_t n = min_t(size_t, len - off, HX_FW_CHUNK);
		u8 *p;

		/* build "addr + data" in a bounce buffer, then hx_bus_write */
		p = kmalloc(n + 4, GFP_KERNEL);
		if (!p)
			return -ENOMEM;
		put_unaligned_le32(addr + off, p);
		memcpy(p + 4, data + off, n);
		ret = hx_bus_write(ts, HX_BUS_AHB_ADDR, p, n + 4);
		kfree(p);
		if (ret)
			return ret;
		off += n;
		if (len > 4)
			udelay(100);
	}
	return 0;
}

static int hx_reg_write32(struct gta8_hx *ts, u32 addr, u32 val)
{
	u8 b[4];

	put_unaligned_le32(val, b);
	return hx_reg_write(ts, addr, b, 4);
}

/* vendor himax_mcu_interface_on(): wake the bus, set burst config */
static void hx_interface_on(struct gta8_hx *ts)
{
	u8 d[4], d2[1];
	int i;

	hx_bus_read(ts, HX_BUS_AHB_RDATA, d, 4);	/* dummy read */
	for (i = 0; i < 10; i++) {
		hx_burst_enable(ts, false);
		hx_bus_read(ts, HX_BUS_CONTI, d, 1);
		hx_bus_read(ts, HX_BUS_INCR4, d2, 1);
		if (d[0] == 0x31 && d2[0] == 0x10)
			return;
		usleep_range(1000, 1100);
	}
	dev_warn(&ts->spi->dev, "interface_on: burst config not confirmed (%02x %02x)\n",
		 d[0], d2[0]);
}

/* vendor hx83102e_reload_to_active() */
static void hx_reload_to_active(struct gta8_hx *ts)
{
	u32 v = 0;
	int i;

	for (i = 0; i < 10; i++) {
		hx_reg_write32(ts, HX_REG_RELOAD_ACTIVE, 0xEC);
		usleep_range(1000, 1100);
		if (!hx_reg_read32(ts, HX_REG_RELOAD_ACTIVE, &v) &&
		    (v & 0xffff) == 0x01EC)
			return;
	}
	dev_warn(&ts->spi->dev, "reload_to_active: got %08x\n", v);
}

/* ---------------- optional reset + firmware upload ---------------- */

static void hx_pin_reset(struct gta8_hx *ts, unsigned int low_us, unsigned int high_us)
{
	gpiod_direction_output(ts->reset, 1);	/* assert (line low) */
	usleep_range(low_us, low_us + 100);
	gpiod_set_value_cansleep(ts->reset, 0);
	usleep_range(high_us, high_us + 100);
}

/* vendor hx83102e_sense_off(false): stop fw, enter safe mode, reset TCON */
static int hx_sense_off(struct gta8_hx *ts)
{
	u32 v = 0;
	int i;

	hx_reg_write32(ts, HX_REG_CTRL_FW, 0xA5);
	usleep_range(100, 200);

	for (i = 0; i < 6; i++) {
		hx_bus_write1(ts, HX_BUS_PSW_LB, 0x27);
		hx_bus_write1(ts, HX_BUS_PSW_UB, 0x95);
		hx_reg_read32(ts, HX_REG_CS_STATE, &v);
		if ((v & 0xff) == 0x0C) {
			hx_reg_write32(ts, HX_REG_TCON_RST, 0);
			return 0;
		}
		usleep_range(5000, 5100);
		hx_pin_reset(ts, 10000, 20000);
	}
	dev_err(&ts->spi->dev, "sense_off: safe mode not entered (state %02x)\n", v & 0xff);
	return -EIO;
}

/* Same as vendor himax_mcu_Calculate_CRC_with_AP (CRC32C poly, no final xor) */
static u32 hx_sw_crc(const u8 *p, size_t len)
{
	u32 crc = 0xFFFFFFFF;
	size_t i;
	int j;

	for (i = 0; i + 4 <= len; i += 4) {
		crc ^= get_unaligned_le32(p + i);
		for (j = 0; j < 32; j++)
			crc = (crc & 1) ? (crc >> 1) ^ 0x82F63B78 : crc >> 1;
	}
	return crc;
}

static int hx_hw_crc(struct gta8_hx *ts, u32 addr, size_t len, u32 *crc)
{
	u32 words = len / 4, st;
	int i, ret;

	ret = hx_reg_write32(ts, HX_REG_CRC_ADDR, addr);
	if (ret)
		return ret;
	ret = hx_reg_write32(ts, HX_REG_CRC_CMD, 0x00990000 | (words & 0xffff));
	if (ret)
		return ret;
	for (i = 0; i < 100; i++) {
		ret = hx_reg_read32(ts, HX_REG_CRC_STATUS, &st);
		if (ret)
			return ret;
		if (!(st & 1))
			return hx_reg_read32(ts, HX_REG_CRC_RESULT, crc);
		usleep_range(1000, 1100);
	}
	return -ETIMEDOUT;
}

static int hx_sram_write_check(struct gta8_hx *ts, u32 addr, const u8 *data,
			       size_t len, u32 want)
{
	u32 crc = ~want;
	int i, ret;

	for (i = 0; i < 3; i++) {
		ret = hx_reg_write(ts, addr, data, len);
		if (ret)
			return ret;
		ret = hx_hw_crc(ts, addr, len, &crc);
		if (!ret && crc == want)
			return 0;
	}
	dev_err(&ts->spi->dev, "SRAM @%08x len %zu: CRC %08x != %08x\n",
		addr, len, crc, want);
	return -EIO;
}

/* vendor himax_mcu_firmware_update_0f() + himax_zf_part_info(), no overlays */
static int hx_upload_fw(struct gta8_hx *ts, const struct firmware *fw)
{
	struct device *dev = &ts->spi->dev;
	const u8 *tbl = NULL;
	u32 base = U32_MAX, top = 0, top_sz = 0, cfg_sz;
	u32 code_addr, code_size, code_off;
	int pnum, i, ret;
	size_t t;
	u8 *cfg;

	/* the vendor searches for the table (incell_core.c:2124); xy_hsd has it at 0x10400.
	 * Entry 0 = code: sram 0x20000000, partition count in byte 12. */
	for (t = HX_FW_PART_TABLE; t + 16 <= fw->size; t += 0x400) {
		const u8 *e = fw->data + t;

		if (get_unaligned_le32(e) == 0x20000000 && e[12] >= 2 && e[12] <= 32) {
			tbl = e;
			break;
		}
	}
	if (!tbl) {
		dev_err(dev, "fw: partition table not found\n");
		return -EINVAL;
	}
	dev_info(dev, "fw: partition table at 0x%zx\n", t);
	pnum = tbl[12];
	if (pnum < 2 || t + pnum * 16 > fw->size)
		return -EINVAL;

	code_addr = get_unaligned_le32(tbl);
	code_size = get_unaligned_le32(tbl + 4);
	code_off = get_unaligned_le32(tbl + 8);
	if ((u64)code_off + code_size > fw->size)
		return -EINVAL;

	for (i = 1; i < pnum; i++) {
		const u8 *e = tbl + i * 16;
		u32 a = get_unaligned_le32(e) & ~3u;
		u32 sz = get_unaligned_le32(e + 4);

		if (a < base)
			base = a;
		if (a >= top) {
			top = a;
			top_sz = sz;
		}
	}
	cfg_sz = ALIGN(top - base + top_sz, 16);
	if (cfg_sz > HX_DSRAM_SIZE)
		return -EINVAL;

	cfg = kzalloc(cfg_sz, GFP_KERNEL);
	if (!cfg)
		return -ENOMEM;
	for (i = 1; i < pnum; i++) {
		const u8 *e = tbl + i * 16;
		u32 a = get_unaligned_le32(e) & ~3u;
		u32 sz = get_unaligned_le32(e + 4);
		u32 off = get_unaligned_le32(e + 8);

		if ((u64)off + sz > fw->size || a - base + sz > cfg_sz) {
			ret = -EINVAL;
			goto out;
		}
		memcpy(cfg + (a - base), fw->data + off, sz);
	}

	dev_info(dev, "fw: %d partitions, code %u B @%08x, cfg %u B @%08x\n",
		 pnum, code_size, code_addr, cfg_sz, base);

	/* 1. system reset + stop fw / safe mode */
	hx_reg_write32(ts, HX_REG_SYSTEM_RESET, 0x55);
	ret = hx_sense_off(ts);
	if (ret)
		goto out;

	/* 2. code: HW CRC over a block that embeds its own CRC must be 0 */
	ret = hx_sram_write_check(ts, code_addr, fw->data + code_off, code_size, 0);
	if (ret)
		goto out;

	/* 3. config block, HW CRC must match SW CRC */
	ret = hx_sram_write_check(ts, base, cfg, cfg_sz, hx_sw_crc(cfg, cfg_sz));
	if (ret)
		goto out;

	/* 4. vendor power_on_init() */
	hx_reg_write32(ts, HX_REG_FLASH_RELOAD, 0);	/* reload enable */
	hx_reg_write32(ts, HX_REG_RAW_OUT_SEL, 0);
	hx_reg_write32(ts, HX_REG_SORTING_MODE, 0);
	hx_reg_write32(ts, HX_REG_SET_FRAME, 1);
	hx_reg_write32(ts, HX_REG_RELOAD_DONE, 0);
	hx_reg_write32(ts, HX_REG_HAND_BLADE, 0xA55AA55A);

	/* 5. vendor hx83102e_sense_on(0): clear ctrl, pin reset, reload to active */
	hx_interface_on(ts);
	hx_reg_write32(ts, HX_REG_CTRL_FW, 0);
	usleep_range(100, 200);
	hx_pin_reset(ts, 3000, 2000);
	hx_reload_to_active(ts);

	/* 6. wait for "FW reload done" */
	for (i = 0; i < 30; i++) {
		u32 v = 0;

		hx_reg_read32(ts, HX_REG_RELOAD_DONE, &v);
		if (v == 0x000072C0) {
			dev_info(dev, "fw: reload done\n");
			ret = 0;
			goto out;
		}
		usleep_range(5000, 5100);
	}
	dev_warn(dev, "fw: reload-done flag not seen, continuing\n");
	ret = 0;
out:
	kfree(cfg);
	return ret;
}

static int hx_do_fw_upload(struct gta8_hx *ts)
{
	const struct firmware *fw;
	int ret;

	if (!ts->reset) {
		dev_err(&ts->spi->dev, "fw_upload needs reset-gpios\n");
		return -EINVAL;
	}
	ret = request_firmware(&fw, fw_name, &ts->spi->dev);
	if (ret) {
		dev_err(&ts->spi->dev, "firmware %s: %d\n", fw_name, ret);
		return ret;
	}
	ts->fw.data = devm_kmemdup(&ts->spi->dev, fw->data, fw->size, GFP_KERNEL);
	if (ts->fw.data)
		ts->fw.size = fw->size;
	ret = hx_upload_fw(ts, fw);
	release_firmware(fw);
	return ret;
}

/* Dec 22 2026: sometimes the IC comes up without running firmware (suspect: the panel init resets this
 * touch+display chip after our upload). It then sends one exception event every 1.25 s and no touches at all.
 * Runs in the irq thread (irq masked by ONESHOT), so nothing else talks to the IC meanwhile. */
static void hx_recover(struct gta8_hx *ts)
{
	int ret;

	if (ts->excp < 2 || !ts->fw.size || !ts->reset || time_before(jiffies, ts->recover_at))
		return;
	if (ts->recoveries >= 20)
		return;
	ts->recoveries++;
	ts->excp = 0;
	/* let go of fingers that were down when the firmware died */
	input_mt_sync_frame(ts->input);
	input_sync(ts->input);
	ret = hx_upload_fw(ts, &ts->fw);
	ts->recover_at = jiffies + 5 * HZ;
	dev_info(&ts->spi->dev, "firmware reloaded after exception events (try %u): %d\n", ts->recoveries, ret);
	/* release INT, or no new edge comes */
	hx_bus_read(ts, HX_BUS_EVENT_STACK, ts->event, HX_EVENT_SIZE);
}

/* ---------------- events ---------------- */

static bool hx_event_valid(struct gta8_hx *ts, const u8 *b)
{
	unsigned int sum = 0, zeros = 0, excp = 0;
	int i;

	for (i = 0; i < HX_CSUM_LEN; i++) {
		sum += b[i];
		zeros += !b[i];
		excp += (b[i] == 0xEB || b[i] == 0xEC || b[i] == 0xED);
	}
	if (zeros == HX_CSUM_LEN)
		return false;
	if (excp + zeros == HX_CSUM_LEN) {
		ts->excp++;
		dev_warn_ratelimited(&ts->spi->dev,
				     "exception event (%02x) - IC firmware reset/ESD?\n", b[0]);
		return false;
	}
	if (sum & 0xff) {
		if (!(ts->bad_csum++ % 100))
			dev_warn(&ts->spi->dev, "bad event checksum (%u so far)\n",
				 ts->bad_csum);
		return false;
	}
	ts->excp = 0;
	if (time_after(jiffies, ts->recover_at + 60 * HZ))
		ts->recoveries = 0;
	/* raw_out_sel nibble: 0xF or 0 (= diag off) for normal coordinate events */
	i = b[HX_INFO_OFF] >> 4;
	return i == 0xF || i == 0;
}

static void hx_report(struct gta8_hx *ts, const u8 *b)
{
	struct input_dev *in = ts->input;
	int i;

	for (i = 0; i < HX_MAX_POINTS; i++) {
		unsigned int x = get_unaligned_be16(b + i * 4);
		unsigned int y = get_unaligned_be16(b + i * 4 + 2);

		if (x > ts->prop.max_x || y > ts->prop.max_y)
			continue;	/* 0xFFFF = slot not touched */

		input_mt_slot(in, i);
		input_mt_report_slot_state(in, MT_TOOL_FINGER, true);
		touchscreen_report_pos(in, &ts->prop, x, y, true);
		input_report_abs(in, ABS_MT_TOUCH_MAJOR, b[HX_CSUM_LEN + i * 2]);
		input_report_abs(in, ABS_MT_TOUCH_MINOR, b[HX_CSUM_LEN + i * 2 + 1]);
		input_report_abs(in, ABS_MT_WIDTH_MAJOR, b[HX_COORD_SIZE + i]);
	}
	input_mt_sync_frame(in);
	input_sync(in);
}

static irqreturn_t hx_irq_thread(int irq, void *dev_id)
{
	struct gta8_hx *ts = dev_id;
	u8 *b = ts->event;

	/* Reading the event stack is what releases INT on the IC. */
	if (hx_bus_read(ts, HX_BUS_EVENT_STACK, b, HX_EVENT_SIZE))
		return IRQ_HANDLED;

	if (dump_events > 0) {
		dump_events--;
		print_hex_dump(KERN_INFO, "hx83102e ev: ", DUMP_PREFIX_OFFSET,
			       16, 1, b, HX_EVENT_SIZE, false);
	}

	if (!hx_event_valid(ts, b)) {
		hx_recover(ts);
		return IRQ_HANDLED;
	}

	/* point count 0xFF = no fingers: report an empty frame (releases all) */
	hx_report(ts, b);
	return IRQ_HANDLED;
}

/* ---------------- probe ---------------- */

static int hx_probe(struct spi_device *spi)
{
	struct device *dev = &spi->dev;
	struct gta8_hx *ts;
	u32 id = 0, state = 0;
	unsigned long irqflags;
	int ret;

	if (!spi->irq)
		return dev_err_probe(dev, -EINVAL, "no interrupt\n");

	ts = devm_kzalloc(dev, sizeof(*ts), GFP_KERNEL);
	if (!ts)
		return -ENOMEM;
	ts->spi = spi;
	mutex_init(&ts->bus_lock);
	spi_set_drvdata(spi, ts);
	ts->recover_at = jiffies;

	ts->buf_size = HX_FW_CHUNK + 16;
	ts->tx = devm_kzalloc(dev, ts->buf_size, GFP_KERNEL);
	ts->rx = devm_kzalloc(dev, ts->buf_size, GFP_KERNEL);
	if (!ts->tx || !ts->rx)
		return -ENOMEM;

	/* GPIOD_ASIS: never change the reset line unless fw_upload=1 */
	ts->reset = devm_gpiod_get_optional(dev, "reset", GPIOD_ASIS);
	if (IS_ERR(ts->reset))
		return dev_err_probe(dev, PTR_ERR(ts->reset), "reset gpio\n");

	spi->mode = SPI_MODE_3;
	spi->bits_per_word = 8;
	if (!spi->max_speed_hz || spi->max_speed_hz > 10000000)
		spi->max_speed_hz = 9600000;
	ret = spi_setup(spi);
	if (ret)
		return dev_err_probe(dev, ret, "spi_setup\n");

	if (fw_upload) {
		ret = hx_do_fw_upload(ts);
		if (ret)
			dev_err(dev, "firmware upload failed: %d (continuing)\n", ret);
	} else {
		hx_interface_on(ts);
		if (kick_active)
			hx_reload_to_active(ts);
	}

	hx_reg_read32(ts, HX_REG_IC_ID, &id);
	hx_reg_read32(ts, HX_REG_CS_STATE, &state);
	dev_info(dev, "IC id %06x%s, central state %02x (05 = fw active), %s\n",
		 id >> 8, (id >> 8) == HX_ID_HX83102E ? " (HX83102E)" : " (unexpected!)",
		 state & 0xff, fw_upload ? "fw uploaded" : "kept running fw");

	ts->input = devm_input_allocate_device(dev);
	if (!ts->input)
		return -ENOMEM;
	ts->input->name = "Himax HX83102E Touchscreen";
	ts->input->id.bustype = BUS_SPI;

	input_set_abs_params(ts->input, ABS_MT_POSITION_X, 0, 1199, 0, 0);
	input_set_abs_params(ts->input, ABS_MT_POSITION_Y, 0, 1919, 0, 0);
	input_set_abs_params(ts->input, ABS_MT_TOUCH_MAJOR, 0, 255, 0, 0);
	input_set_abs_params(ts->input, ABS_MT_TOUCH_MINOR, 0, 255, 0, 0);
	input_set_abs_params(ts->input, ABS_MT_WIDTH_MAJOR, 0, 255, 0, 0);
	touchscreen_parse_properties(ts->input, true, &ts->prop);

	ret = input_mt_init_slots(ts->input, HX_MAX_POINTS,
				  INPUT_MT_DIRECT | INPUT_MT_DROP_UNUSED);
	if (ret)
		return ret;

	ret = input_register_device(ts->input);
	if (ret)
		return ret;

	irqflags = irq_get_trigger_type(spi->irq);
	if (!irqflags)
		irqflags = IRQF_TRIGGER_FALLING;	/* vendor: int-is-edge */
	ret = devm_request_threaded_irq(dev, spi->irq, NULL, hx_irq_thread,
					irqflags | IRQF_ONESHOT, "gta8-himax", ts);
	if (ret)
		return dev_err_probe(dev, ret, "request irq %d\n", spi->irq);

	/*
	 * Edge irq: if INT was already asserted before we got here, no new
	 * edge comes until the stack is read. Drain once so the IC re-arms.
	 */
	hx_bus_read(ts, HX_BUS_EVENT_STACK, ts->event, HX_EVENT_SIZE);

	return 0;
}

static const struct of_device_id hx_of_match[] = {
	{ .compatible = "samsung,gta8-himax" },
	{ }
};
MODULE_DEVICE_TABLE(of, hx_of_match);

static const struct spi_device_id hx_spi_ids[] = {
	{ "gta8-himax" },
	{ }
};
MODULE_DEVICE_TABLE(spi, hx_spi_ids);

static struct spi_driver hx_driver = {
	.driver = {
		.name = "gta8-himax",
		.of_match_table = hx_of_match,
	},
	.probe = hx_probe,
	.id_table = hx_spi_ids,
};
module_spi_driver(hx_driver);

MODULE_DESCRIPTION("Himax HX83102E SPI touchscreen (Galaxy Tab A8)");
MODULE_LICENSE("GPL");
