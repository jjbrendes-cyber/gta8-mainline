// SPDX-License-Identifier: GPL-2.0
/*
 * Galaxy Tab A8 (SM-X200): USB Power Delivery on the Unisoc SC2730 PMIC, as a tcpc_dev for the mainline tcpm.
 * Goal: power role SINK + data role HOST with a hub that has a charger on its PD input.
 * Register use follows Samsung's 4.14 drivers/usb/typec/tcpm/sc27xx_pd.c and sc27xx_typec.c. See NOTES.md.
 *
 * Module or built in, no DT node: finds the PMIC, its irq domain and efuse itself, connector = software node.
 * The PMIC's Type-C block does attach/toggle by itself; we poll its state and tell tcpm.
 */
#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/interrupt.h>
#include <linux/irqdomain.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/nvmem-consumer.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/property.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>
#include <linux/spi/spi.h>
#include <linux/usb/pd.h>
#include <linux/usb/tcpm.h>
#include <linux/usb/typec.h>
#include <linux/workqueue.h>

enum { MODE_OFF, MODE_LOG, MODE_LISTEN, MODE_RUN };

#ifdef MODULE
static int mode = MODE_LOG;
#else
static int mode = MODE_OFF;
#endif
module_param(mode, int, 0644);
MODULE_PARM_DESC(mode, "0 off, 1 log only (reads only), 2 listen (receive PD, never answer), 3 run; read at bind");
static bool src;
module_param(src, bool, 0644);
MODULE_PARM_DESC(src, "mode 3: also act as power source and accept PR_Swap (this driver then owns the 5 V boost)");
static int rev = 3;
module_param(rev, int, 0644);
MODULE_PARM_DESC(rev, "highest PD revision, 2 or 3");
static int sink_ma = 2000;
module_param(sink_ma, int, 0644);
MODULE_PARM_DESC(sink_ma, "most current asked for at 5 V (500..2000)");

/* PMIC global */
#define GLB_MODULE_EN		0x1808
#define  GLB_TYPEC_PD_EN	BIT(13)
#define GLB_ARM_CLK_EN0		0x180c
#define  GLB_CLK_PD_EN		BIT(9)
#define GLB_XTL_WAIT		0x1b78
#define  GLB_XTL_EN		BIT(8)
/* Type-C block */
#define TC_EN			0x380
#define  TC_TRY_SRC		BIT(7)
#define  TC_TRY_SNK		BIT(8)
#define TC_MODE			0x384
#define  TC_RP_LEVEL		GENMASK(3, 2)
#define TC_PD_CFG		0x388
#define  TC_PD_SUPPORT		BIT(0)
#define  TC_PD_CONTRACT		BIT(6)
#define TC_INT_EN		0x38c
#define TC_INT_CLR		0x390
#define TC_INT_RAW		0x394
#define TC_STATUS		0x39c
#define  TC_STATE		GENMASK(4, 0)
#define  TC_CC1			BIT(5)
#define  TC_RP_SEEN		GENMASK(7, 6)
#define TC_SW_CFG		0x3d4
#define  TC_SW_CC1		GENMASK(13, 12)
#define  TC_SW_CC2		GENMASK(15, 14)
#define TC_WC			0x3d8
#define  TC_WC_PR_SWAP		BIT(2)
#define TC_DBG1			0x3e0
#define  TC_VBUS_OK		BIT(8)
#define TC_IBIAS		0x3f0
#define  TC_RX_REF_DEC		BIT(7)
/* PD block */
#define PD_TX_BUF		0xe00
#define PD_RX_BUF		0xe04
#define PD_HEAD			0xe08
#define PD_CTRL			0xe0c
#define  PD_TX_START		BIT(0)
#define  PD_SEND_HRST		BIT(2)
#define  PD_TX_FLUSH		BIT(3)
#define  PD_RX_FLUSH		BIT(4)
#define  PD_RX_ID_CLR		BIT(8)
#define PD_CFG0			0xe10
#define  PD_IS_SOURCE		BIT(9)
#define  PD_CTL_EN		BIT(10)
#define  PD_BIST_EN		BIT(11)
#define PD_CFG1			0xe14
#define  PD_RETRY		GENMASK(2, 1)
#define  PD_AUTO_GCRC		BIT(9)
#define  PD_PHY_13M		BIT(11)
#define PD_MSG_ID		0xe18
#define PD_STS0			0xe1c
#define PD_STS1			0xe20
#define  PD_RX_COUNT		GENMASK(8, 0)
#define PD_INT_FLG		0xe28
#define PD_INT_CLR		0xe2c
#define PD_INT_EN		0xe30
#define  PD_I_HRST		BIT(0)
#define  PD_I_SRST		BIT(2)
#define  PD_I_RX		BIT(4)
#define  PD_I_TX_OK		BIT(5)
#define  PD_I_TX_ERR		BIT(6)
#define  PD_I_TX_COLL		BIT(7)
#define  PD_I_RX_ERR		BIT(8)
#define  PD_I_OVF		BIT(10)
#define  PD_INT_ALL		0x3fff
#define  PD_INT_USED		0x85ff	/* vendor value: everything but fast role swap */
#define PD_PHY0			0xe50
#define PD_PHY1			0xe54
#define PD_PHY2			0xe58

#define PMIC_IRQ_PD		9
#define EFUSE_DELTA		0x02
#define EFUSE_RC		0x06
#define EFUSE_REF		0x1e

#define ST_SNK			2
#define ST_SRC			5
#define ST_DEBUG		8	/* the vendor driver treats it as sink */

enum { SWAP_NONE, SWAP_TO_SNK, SWAP_TO_SRC };

/* Hooks in the patched built-in drivers (patches/). Looked up at bind; the module also loads without them. */
int gta8_usb_pd_update(bool active, bool owns_vbus, bool attached, bool source, bool host);
int gta8_sgm_pd_limit(int ma);

/* everything we may change, put back in reverse order at unbind */
static const struct { u32 reg, mask; } saved_regs[] = {
	{ GLB_MODULE_EN, GLB_TYPEC_PD_EN }, { GLB_ARM_CLK_EN0, GLB_CLK_PD_EN }, { GLB_XTL_WAIT, GLB_XTL_EN },
	{ TC_MODE, TC_RP_LEVEL }, { TC_IBIAS, TC_RX_REF_DEC }, { TC_PD_CFG, TC_PD_SUPPORT | TC_PD_CONTRACT },
	{ TC_EN, TC_TRY_SRC | TC_TRY_SNK }, { TC_SW_CFG, TC_SW_CC1 | TC_SW_CC2 },
	{ PD_PHY0, 0x1cf }, { PD_PHY1, 0x70cc }, { PD_PHY2, 0xc0 },
	{ PD_CFG1, PD_RETRY | PD_AUTO_GCRC | PD_PHY_13M },
	{ PD_CFG0, PD_IS_SOURCE | PD_CTL_EN | PD_BIST_EN }, { PD_INT_EN, 0xffff },
};

struct gta8_pd {
	struct device *dev, *pmic;
	struct regmap *map;
	struct tcpc_dev tcpc;
	struct tcpm_port *port;
	struct fwnode_handle *fw;
	struct regulator *boost;
	struct workqueue_struct *wq;
	struct delayed_work poll;
	struct mutex lock;	/* everything below + multi-register sequences */
	int mode, irq;
	bool src, irq_on, dead;
	u32 saved[ARRAY_SIZE(saved_regs)];
	bool have_saved;
	/* Type-C block as last seen */
	u32 last_log[8];
	int state;		/* raw state, only the attached ones, else 0 */
	int state_miss;
	int alias;		/* raw state the block may still show after a finished power swap */
	bool cc1, vbus;
	int rp;
	/* what tcpm asked for */
	bool attached, vbus_on, charge;
	enum typec_role role;
	enum typec_data_role data;
	unsigned long boost_since;
	int boost_bad;
	/* messages */
	bool tx_busy;
	int tx_ctrl;		/* last control message sent / received, 0 = data */
	int rx_ctrl;
	bool contract_set;
	int rx_errs;
	/* power role swap */
	int swap;
	bool swap_ours;
	int swap_rdy;
	bool cc_is_rd;
	unsigned long swap_end, quiet_until;
	/* hooks */
	int (*usb_update)(bool, bool, bool, bool, bool);
	int (*sgm_limit)(int);
	int told;
};

static struct platform_device *gta8_pd_pdev;

static int rd(struct gta8_pd *pd, u32 reg)
{
	u32 v;

	return regmap_read(pd->map, reg, &v) ? -EIO : (int)(v & 0xffff);
}

static int upd(struct gta8_pd *pd, u32 reg, u32 mask, u32 val)
{
	return regmap_update_bits(pd->map, reg, mask, val);
}

/* self-clearing command bits: always written */
static int cmd(struct gta8_pd *pd, u32 bits)
{
	return regmap_write_bits(pd->map, PD_CTRL, bits, bits);
}

/* ---- log ---- */
static const char * const ctrl_name[] = {
	"?", "GoodCRC", "GotoMin", "Accept", "Reject", "Ping", "PS_RDY", "Get_Source_Cap", "Get_Sink_Cap", "DR_Swap",
	"PR_Swap", "VCONN_Swap", "Wait", "Soft_Reset", "?", "?", "Not_Supported", "Get_Source_Cap_Ext", "Get_Status",
	"FR_Swap", "Get_PPS_Status", "Get_Country_Codes", "Get_Sink_Cap_Ext",
};

static void log_msg(struct gta8_pd *pd, const char *dir, const struct pd_message *m)
{
	unsigned int type = pd_header_type_le(m->header), n = pd_header_cnt_le(m->header), i;
	u16 h = le16_to_cpu(m->header);

	if (!n) {
		if (type != PD_CTRL_GOOD_CRC)
			dev_info(pd->dev, "%s %s (0x%04x: %s %s rev %u)\n", dir,
				 type < ARRAY_SIZE(ctrl_name) ? ctrl_name[type] : "?", h,
				 h & PD_HEADER_PWR_ROLE ? "source" : "sink", h & PD_HEADER_DATA_ROLE ? "host" : "device",
				 pd_header_rev_le(m->header) + 1);
		return;
	}
	dev_info(pd->dev, "%s %s%s (0x%04x: %s %s rev %u) %*ph\n", dir, h & PD_HEADER_EXT_HDR ? "extended " : "",
		 type == PD_DATA_SOURCE_CAP ? "Source_Cap" : type == PD_DATA_REQUEST ? "Request" :
		 type == PD_DATA_SINK_CAP ? "Sink_Cap" : type == PD_DATA_VENDOR_DEF ? "VDM" : "data",
		 h, h & PD_HEADER_PWR_ROLE ? "source" : "sink", h & PD_HEADER_DATA_ROLE ? "host" : "device",
		 pd_header_rev_le(m->header) + 1, n * 4, m->payload);
	if (type != PD_DATA_SOURCE_CAP || (h & PD_HEADER_EXT_HDR))
		return;
	for (i = 0; i < n && i < PD_MAX_PAYLOAD; i++) {
		u32 p = le32_to_cpu(m->payload[i]);

		if (pdo_type(p) != PDO_TYPE_FIXED)
			continue;
		dev_info(pd->dev, "  offer %u: %u mV %u mA%s%s%s%s\n", i + 1, pdo_fixed_voltage(p), pdo_max_current(p),
			 !i && p & PDO_FIXED_DUAL_ROLE ? " [can swap power]" : "",
			 !i && p & PDO_FIXED_DATA_SWAP ? " [can swap data]" : "",
			 !i && p & PDO_FIXED_EXTPOWER ? " [has outside power]" : "",
			 !i && p & PDO_FIXED_USB_COMM ? " [does USB]" : "");
	}
}

static void log_regs(struct gta8_pd *pd, bool all)
{
	static const u32 regs[8] = { TC_MODE, TC_PD_CFG, TC_STATUS, TC_DBG1, TC_INT_RAW, TC_SW_CFG, PD_CFG0, PD_INT_FLG };
	u32 v[8];
	int i, s;

	for (i = 0; i < 8; i++)
		if (regmap_read(pd->map, regs[i], &v[i]))
			return;
	s = v[2] & TC_STATE;
	if (!all) {
		if (!memcmp(v, pd->last_log, sizeof(v)))
			return;
		/* DRP toggles all the time while nothing is plugged in */
		i = pd->last_log[2] & TC_STATE;
		if (s != ST_SNK && s != ST_SRC && s != ST_DEBUG && i != ST_SNK && i != ST_SRC && i != ST_DEBUG)
			return;
	}
	memcpy(pd->last_log, v, sizeof(v));
	dev_info(pd->dev, "typec state %d%s cc%d vbus %d rp %u | mode 0x%x pdcfg 0x%x status 0x%x dbg1 0x%x raw 0x%x sw 0x%x | pd cfg0 0x%x flg 0x%x\n",
		 s, s == ST_SNK ? " SINK" : s == ST_SRC ? " SOURCE" : "", v[2] & TC_CC1 ? 1 : 2, !!(v[3] & TC_VBUS_OK),
		 (u32)FIELD_GET(TC_RP_SEEN, v[2]), v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7]);
	if (all)
		dev_info(pd->dev, "glb module 0x%x clk 0x%x xtl 0x%x | pd cfg1 0x%x sts0 0x%x sts1 0x%x int_en 0x%x phy 0x%x 0x%x 0x%x\n",
			 rd(pd, GLB_MODULE_EN), rd(pd, GLB_ARM_CLK_EN0), rd(pd, GLB_XTL_WAIT), rd(pd, PD_CFG1),
			 rd(pd, PD_STS0), rd(pd, PD_STS1), rd(pd, PD_INT_EN), rd(pd, PD_PHY0), rd(pd, PD_PHY1),
			 rd(pd, PD_PHY2));
}

/* ---- PD block setup ---- */
static int efuse_match(struct device *dev, const void *data)
{
	return dev->parent && dev->parent->of_node &&
	       of_device_is_compatible(dev->parent->of_node, "sprd,sc2730-efuse");
}

static int efuse_get(u16 *delta, u16 *rc, u16 *ref)
{
	struct nvmem_device *nv = nvmem_device_find(NULL, efuse_match);
	int ret;

	if (IS_ERR(nv))
		return PTR_ERR(nv);
	ret = nvmem_device_read(nv, EFUSE_DELTA, 2, delta);
	if (ret >= 0)
		ret = nvmem_device_read(nv, EFUSE_RC, 2, rc);
	if (ret >= 0)
		ret = nvmem_device_read(nv, EFUSE_REF, 2, ref);
	nvmem_device_put(nv);
	return ret < 0 ? ret : 0;
}

/* sc27xx_pd_delta_cal + sc27xx_pd_rc_ref_cal */
static int pd_calibrate(struct gta8_pd *pd)
{
	static const u8 rc_max[] = { 26, 37, 48, 59, 69, 80, 90, 127 };
	u16 delta, rc, ref;
	u32 vref = 0, cal = 0, vth = 0, vtl = 0, bit7 = 0, ibias = 0;
	int ret, i, mv;

	ret = efuse_get(&delta, &rc, &ref);
	if (ret)
		return dev_err_probe(pd->dev, ret, "cannot read the PD calibration (efuse)\n");
	mv = ((delta >> 7) & 0x7f) * 2 + 1000;
	rc = (rc >> 9) & 0x7f;
	ref = (ref >> 12) & 7;
	/* vendor table: one step per 10 mV below 1185 */
	i = mv >= 1185 ? 0 : (1194 - mv) / 10;
	if (i < 7) {
		cal = i;
	} else {
		vref = 1 + (i - 7) / 5;
		cal = 2 + (i - 7) % 5;
	}
	for (i = 0; rc > rc_max[i]; i++)
		;
	switch (ref) {
	case 0:
		vtl = 2;
		break;
	case 1:
		vth = 1, vtl = 1, ibias = 1;
		break;
	case 3:
		bit7 = 1;
		fallthrough;
	case 2:
		vth = 1, vtl = 1;
		break;
	case 4:
		vth = 2;
		break;
	default:		/* not in the vendor table: like 2 */
		vth = 1, vtl = 1;
	}
	dev_info(pd->dev, "calibration: delta %d mV -> vref %u cal %u, rc %u -> %d, ref %u -> vth %u vtl %u\n",
		 mv, vref, cal, rc, i, ref, vth, vtl);
	ret = upd(pd, PD_PHY1, 0x70cc, BIT(3) | BIT(2) | vref << 6 | cal << 12);
	ret = ret ?: upd(pd, TC_IBIAS, TC_RX_REF_DEC, ibias ? TC_RX_REF_DEC : 0);
	ret = ret ?: upd(pd, PD_PHY0, 0x1cf, i << 6 | vtl << 2 | vth);
	return ret ?: upd(pd, PD_PHY2, 0xc0, BIT(6) | bit7 << 7);
}

static int pd_flush(struct gta8_pd *pd, bool tx_id)
{
	int ret = cmd(pd, PD_RX_FLUSH);

	ret = ret ?: cmd(pd, PD_TX_FLUSH);
	ret = ret ?: cmd(pd, PD_RX_ID_CLR);
	if (!ret && tx_id)
		ret = upd(pd, PD_MSG_ID, 7, 0);
	return ret;
}

static int pd_hw_init(struct gta8_pd *pd)
{
	int ret, i;

	for (i = 0; i < ARRAY_SIZE(saved_regs); i++) {
		ret = regmap_read(pd->map, saved_regs[i].reg, &pd->saved[i]);
		if (ret)
			return ret;
	}
	pd->have_saved = true;
	ret = upd(pd, GLB_MODULE_EN, GLB_TYPEC_PD_EN, GLB_TYPEC_PD_EN);
	ret = ret ?: upd(pd, GLB_ARM_CLK_EN0, GLB_CLK_PD_EN, GLB_CLK_PD_EN);
	ret = ret ?: upd(pd, GLB_XTL_WAIT, GLB_XTL_EN, GLB_XTL_EN);
	ret = ret ?: regmap_write(pd->map, PD_INT_EN, 0);
	ret = ret ?: pd_calibrate(pd);
	ret = ret ?: upd(pd, PD_CFG1, PD_PHY_13M | PD_RETRY | PD_AUTO_GCRC, PD_PHY_13M | PD_RETRY);
	/* Rp level 3 also means "sink may start a message" in PD 3.0: a hub needs it to ask for a swap */
	if (pd->mode == MODE_RUN && pd->src)
		ret = ret ?: upd(pd, TC_MODE, TC_RP_LEVEL, TC_RP_LEVEL);
	ret = ret ?: upd(pd, TC_PD_CFG, TC_PD_SUPPORT, TC_PD_SUPPORT);
	ret = ret ?: upd(pd, PD_CFG0, PD_BIST_EN | PD_CTL_EN, PD_BIST_EN);	/* vendor sets the BIST bit too */
	ret = ret ?: pd_flush(pd, true);
	return ret ?: regmap_write(pd->map, PD_INT_CLR, PD_INT_ALL);
}

static void pd_hw_restore(struct gta8_pd *pd)
{
	int i;

	if (!pd->have_saved)
		return;
	for (i = ARRAY_SIZE(saved_regs) - 1; i >= 0; i--)
		upd(pd, saved_regs[i].reg, saved_regs[i].mask, pd->saved[i]);
	regmap_write(pd->map, PD_INT_CLR, PD_INT_ALL);
}

static int pd_rx_enable(struct gta8_pd *pd, bool on, bool answer)
{
	int ret = pd_flush(pd, false);

	ret = ret ?: upd(pd, PD_CFG1, PD_AUTO_GCRC, on && answer ? PD_AUTO_GCRC : 0);
	return ret ?: upd(pd, PD_CFG0, PD_CTL_EN, on ? PD_CTL_EN : 0);
}

/* ---- our 5 V ---- */
static bool vbus_there(struct gta8_pd *pd)
{
	int v = rd(pd, TC_DBG1);

	return v < 0 || (v & TC_VBUS_OK);	/* unreadable = assume there is power */
}

static int boost_off(struct gta8_pd *pd)
{
	int ret = 0;

	if (pd->vbus_on) {
		ret = regulator_disable(pd->boost);
		if (ret)
			dev_err(pd->dev, "5 V boost NOT switched off (%d)\n", ret);
		else
			pd->vbus_on = false;
	}
	return ret;
}

static int tcpc_set_vbus(struct tcpc_dev *t, bool on, bool charge)
{
	struct gta8_pd *pd = container_of(t, struct gta8_pd, tcpc);
	unsigned long end = jiffies + msecs_to_jiffies(300);
	int ret = 0;

	mutex_lock(&pd->lock);
	if (pd->charge != charge)
		dev_info(pd->dev, "charging from the port: %s\n", charge ? "allowed" : "not allowed");
	pd->charge = charge;
	if (!on) {
		ret = boost_off(pd);
		goto out;
	}
	if (pd->vbus_on)
		goto out;
	ret = -EPERM;
	if (!pd->src || pd->dead)
		goto out;
	for (;;) {
		/* never against somebody else's 5 V; the charger chip checks again (VBUS_GD) */
		ret = -EBUSY;
		if (!pd->swap && pd->state != ST_SRC)
			break;
		if (!vbus_there(pd))
			ret = regulator_enable(pd->boost);
		if (ret != -EBUSY || time_after(jiffies, end))
			break;
		mutex_unlock(&pd->lock);
		msleep(20);
		mutex_lock(&pd->lock);
	}
	if (!ret) {
		pd->vbus_on = true;
		pd->boost_since = jiffies;
		pd->boost_bad = 0;
	} else if (pd->swap) {
		tcpm_port_error_recovery(pd->port);	/* tcpm ignores the result here */
	}
	dev_info(pd->dev, "5 V boost on: %d\n", ret);
out:
	mutex_unlock(&pd->lock);
	return ret;
}

/* ---- power role swap: the Type-C block must not see it as unplug + plug ---- */
static void swap_begin(struct gta8_pd *pd, bool ours)
{
	pd->swap = pd->role == TYPEC_SOURCE ? SWAP_TO_SNK : SWAP_TO_SRC;
	pd->swap_ours = ours;
	pd->swap_rdy = 0;
	pd->swap_end = jiffies + 5 * HZ;
	upd(pd, TC_EN, TC_TRY_SRC | TC_TRY_SNK, pd->swap == SWAP_TO_SNK ? TC_TRY_SNK : TC_TRY_SRC);
	dev_info(pd->dev, "power swap to %s begins\n", pd->swap == SWAP_TO_SNK ? "SINK" : "SOURCE");
}

static void swap_finish(struct gta8_pd *pd, bool ok, const char *why)
{
	if (!pd->swap)
		return;
	upd(pd, TC_SW_CFG, TC_SW_CC1 | TC_SW_CC2, 0);	/* CC back to the hardware */
	upd(pd, TC_EN, TC_TRY_SRC | TC_TRY_SNK, 0);
	regmap_write(pd->map, TC_INT_CLR, 0x3ff);
	dev_info(pd->dev, "power swap to %s ends: %s\n", pd->swap == SWAP_TO_SNK ? "SINK" : "SOURCE", why);
	pd->alias = ok ? (pd->swap == SWAP_TO_SNK ? ST_SRC : ST_SNK) : 0;
	pd->quiet_until = jiffies + (ok ? HZ / 2 : 0);
	if (ok) {		/* no unplug event: the attached state just changed sides */
		pd->state = pd->swap == SWAP_TO_SNK ? ST_SNK : ST_SRC;
		tcpm_cc_change(pd->port);
	}
	pd->swap = SWAP_NONE;
}

static bool state_frozen(struct gta8_pd *pd)
{
	return pd->swap || time_before(jiffies, pd->quiet_until);
}

/* second PS_RDY from the new source = the new contract stands */
static void swap_ps_rdy(struct gta8_pd *pd, bool sent)
{
	if (pd->swap && sent == (pd->swap == SWAP_TO_SRC) && ++pd->swap_rdy == 2)
		swap_finish(pd, true, "new contract");
}

/* ---- messages ---- */
static void tx_done(struct gta8_pd *pd, enum tcpm_transmit_status st)
{
	if (!pd->tx_busy)
		return;
	pd->tx_busy = false;
	if (st == TCPC_TX_SUCCESS) {
		if (pd->tx_ctrl == PD_CTRL_ACCEPT && pd->rx_ctrl == PD_CTRL_PR_SWAP)
			swap_begin(pd, false);
		else if (pd->tx_ctrl == PD_CTRL_PS_RDY)
			swap_ps_rdy(pd, true);
	}
	tcpm_pd_transmit_complete(pd->port, st);
}

static int tcpc_pd_transmit(struct tcpc_dev *t, enum tcpm_transmit_type type, const struct pd_message *m,
			    unsigned int nrev)
{
	struct gta8_pd *pd = container_of(t, struct gta8_pd, tcpc);
	unsigned int i, n, ctrl;
	int ret;

	mutex_lock(&pd->lock);
	ret = -ESHUTDOWN;
	if (pd->dead)
		goto out;
	if (type == TCPC_TX_HARD_RESET) {
		dev_info(pd->dev, "TX hard reset\n");
		swap_finish(pd, false, "hard reset");
		pd->tx_ctrl = pd->rx_ctrl = 0;
		ret = pd_flush(pd, true);
		ret = ret ?: cmd(pd, PD_SEND_HRST);
		pd->tx_busy = !ret;
		tx_done(pd, TCPC_TX_SUCCESS);
		goto out;
	}
	ret = -EINVAL;
	if (type != TCPC_TX_SOP || !m)
		goto out;
	n = pd_header_cnt_le(m->header);
	ctrl = n ? 0 : pd_header_type_le(m->header);
	/* PS_RDY is a promise: "my 5 V is off" / "my 5 V is on". Never send it when it is not true. */
	if (ctrl == PD_CTRL_PS_RDY &&
	    ((pd->role == TYPEC_SINK && (pd->vbus_on || vbus_there(pd))) || (pd->role == TYPEC_SOURCE && !pd->vbus_on))) {
		dev_err(pd->dev, "PS_RDY held back: boost %d, power on the port %d\n", pd->vbus_on, vbus_there(pd));
		ret = -EIO;
		goto out;
	}
	log_msg(pd, "TX", m);
	ret = cmd(pd, PD_TX_FLUSH);
	ret = ret ?: upd(pd, PD_CFG1, PD_RETRY, FIELD_PREP(PD_RETRY, nrev >= PD_REV30 ? 1 : 3));
	ret = ret ?: regmap_write(pd->map, PD_HEAD, le16_to_cpu(m->header));
	for (i = 0; !ret && i < n; i++) {
		u32 d = le32_to_cpu(m->payload[i]);

		ret = regmap_write(pd->map, PD_TX_BUF, d & 0xffff);
		ret = ret ?: regmap_write(pd->map, PD_TX_BUF, d >> 16);
	}
	if (ret)
		goto out;
	pd->tx_ctrl = ctrl;
	pd->tx_busy = true;
	ret = cmd(pd, PD_TX_START);
	if (ret)
		pd->tx_busy = false;
out:
	mutex_unlock(&pd->lock);
	return ret;
}

static void rx_one(struct gta8_pd *pd, const struct pd_message *m)
{
	int ctrl = pd_header_cnt_le(m->header) ? 0 : pd_header_type_le(m->header);

	if (ctrl == PD_CTRL_GOOD_CRC) {
		if (pd->mode != MODE_RUN)
			return;
		if (!pd->contract_set && !upd(pd, TC_PD_CFG, TC_PD_CONTRACT, TC_PD_CONTRACT))
			pd->contract_set = true;
		tx_done(pd, TCPC_TX_SUCCESS);
		return;
	}
	log_msg(pd, "RX", m);
	if (pd->mode != MODE_RUN)
		return;
	if (ctrl == PD_CTRL_ACCEPT && pd->tx_ctrl == PD_CTRL_PR_SWAP)
		swap_begin(pd, true);
	else if (ctrl == PD_CTRL_PS_RDY)
		swap_ps_rdy(pd, false);
	pd->rx_ctrl = ctrl;
	tcpm_pd_receive(pd->port, m, TCPC_TX_SOP);
}

static int rx_words(struct gta8_pd *pd, u16 header, struct pd_message *m)
{
	unsigned int i, n;
	int lo, hi;

	memset(m, 0, sizeof(*m));
	m->header = cpu_to_le16(header);
	n = pd_header_cnt(header);
	for (i = 0; i < n; i++) {
		lo = rd(pd, PD_RX_BUF);
		hi = rd(pd, PD_RX_BUF);
		if (lo < 0 || hi < 0)
			return -EIO;
		m->payload[i] = cpu_to_le32((u32)hi << 16 | lo);
	}
	return 0;
}

static void pd_receive(struct gta8_pd *pd)
{
	struct pd_message m;
	int h, left, i;
	u32 v;

	usleep_range(500, 700);		/* datasheet, says the vendor driver: data is readable after 500 us */
	if (regmap_read_poll_timeout(pd->map, PD_STS1, v, v & PD_RX_COUNT, 50, 2000)) {
		dev_warn(pd->dev, "packet flagged, nothing in the fifo\n");
		return;
	}
	for (i = 0; i < 3; i++) {
		h = rd(pd, PD_RX_BUF);
		if (h < 0 || rx_words(pd, h, &m))
			break;
		rx_one(pd, &m);
		/* a second message only if the byte count fits exactly (unit of the count = inferred) */
		left = rd(pd, PD_STS1);
		left = left < 0 ? 0 : left & PD_RX_COUNT;
		if (left)
			dev_dbg(pd->dev, "%d left in the fifo\n", left);
		if (left < 2 || (left - 2) % 4)
			break;
	}
	cmd(pd, PD_RX_FLUSH);
}

static irqreturn_t pd_irq(int irq, void *data)
{
	struct gta8_pd *pd = data;
	int f;

	mutex_lock(&pd->lock);
	f = rd(pd, PD_INT_FLG);
	if (f <= 0) {
		mutex_unlock(&pd->lock);
		return IRQ_NONE;
	}
	regmap_write(pd->map, PD_INT_CLR, f & PD_INT_ALL);
	if (pd->dead)
		goto out;
	if (f & PD_I_HRST) {
		dev_warn(pd->dev, "RX hard reset\n");
		pd_flush(pd, true);
		pd->tx_ctrl = pd->rx_ctrl = 0;
		if (pd->mode == MODE_RUN) {
			swap_finish(pd, false, "hard reset");
			tcpm_pd_hard_reset(pd->port);
		}
		goto out;
	}
	if (f & PD_I_TX_OK)		/* before RX: the answer can already be in the fifo */
		tx_done(pd, TCPC_TX_SUCCESS);
	if (f & PD_I_RX)
		pd_receive(pd);
	if (f & PD_I_SRST) {
		dev_info(pd->dev, "RX soft reset flag\n");
		upd(pd, PD_MSG_ID, 7, 0);
	}
	if (f & (PD_I_TX_ERR | PD_I_TX_COLL)) {
		dev_info(pd->dev, "TX failed (flags 0x%x)\n", f);
		tx_done(pd, TCPC_TX_FAILED);
	}
	if (f & PD_I_OVF)
		cmd(pd, PD_RX_FLUSH);
	if ((f & PD_I_RX_ERR) && ++pd->rx_errs == 100) {
		dev_warn(pd->dev, "100 receive errors, that irq is off until the next plug-in\n");
		upd(pd, PD_INT_EN, PD_I_RX_ERR, 0);
	}
out:
	mutex_unlock(&pd->lock);
	return IRQ_HANDLED;
}

/* ---- rest of tcpc_dev ---- */
static int tcpc_init(struct tcpc_dev *t)
{
	return 0;	/* pd_hw_init ran before the port was registered */
}

static int tcpc_get_vbus(struct tcpc_dev *t)
{
	struct gta8_pd *pd = container_of(t, struct gta8_pd, tcpc);

	return READ_ONCE(pd->vbus);
}

/* only during a swap; otherwise the hardware owns CC (as in the vendor driver) */
static int tcpc_set_cc(struct tcpc_dev *t, enum typec_cc_status cc)
{
	struct gta8_pd *pd = container_of(t, struct gta8_pd, tcpc);
	int ret = 0, v;

	mutex_lock(&pd->lock);
	if (pd->swap && cc != TYPEC_CC_OPEN && !pd->dead) {
		pd->cc_is_rd = cc == TYPEC_CC_RD;
		v = pd->cc_is_rd ? 2 : 3;
		if (pd->swap_ours)
			ret = upd(pd, TC_WC, TC_WC_PR_SWAP, TC_WC_PR_SWAP);
		if (pd->cc1)
			ret = ret ?: upd(pd, TC_SW_CFG, TC_SW_CC1, FIELD_PREP(TC_SW_CC1, v));
		else
			ret = ret ?: upd(pd, TC_SW_CFG, TC_SW_CC2, FIELD_PREP(TC_SW_CC2, v));
	}
	mutex_unlock(&pd->lock);
	return ret;
}

static int tcpc_get_cc(struct tcpc_dev *t, enum typec_cc_status *cc1, enum typec_cc_status *cc2)
{
	struct gta8_pd *pd = container_of(t, struct gta8_pd, tcpc);
	enum typec_cc_status cc = TYPEC_CC_OPEN;

	mutex_lock(&pd->lock);
	if (state_frozen(pd))
		cc = pd->cc_is_rd ? TYPEC_CC_RP_DEF : TYPEC_CC_RD;
	else if (pd->state == ST_SNK || pd->state == ST_DEBUG)
		cc = pd->rp == 2 ? TYPEC_CC_RP_3_0 : pd->rp == 1 ? TYPEC_CC_RP_1_5 : TYPEC_CC_RP_DEF;
	else if (pd->state == ST_SRC && pd->src)
		cc = TYPEC_CC_RD;
	*cc1 = pd->cc1 ? cc : TYPEC_CC_OPEN;
	*cc2 = pd->cc1 ? TYPEC_CC_OPEN : cc;
	mutex_unlock(&pd->lock);
	return 0;
}

static int tcpc_set_polarity(struct tcpc_dev *t, enum typec_cc_polarity p)
{
	return 0;	/* hardware */
}

static int tcpc_set_vconn(struct tcpc_dev *t, bool on)
{
	return on ? -EOPNOTSUPP : 0;	/* the stock DT has no VCONN supply either */
}

static int tcpc_set_current_limit(struct tcpc_dev *t, u32 ma, u32 mv)
{
	struct gta8_pd *pd = container_of(t, struct gta8_pd, tcpc);

	if (ma || pd->charge)
		dev_info(pd->dev, "the port gives %u mA at %u mV%s\n", ma, mv,
			 pd->sgm_limit ? "" : " (charger chip limit not changed)");
	if (pd->sgm_limit)
		pd->sgm_limit(ma);
	return 0;
}

static int tcpc_set_pd_rx(struct tcpc_dev *t, bool on)
{
	struct gta8_pd *pd = container_of(t, struct gta8_pd, tcpc);
	int ret = 0;

	mutex_lock(&pd->lock);
	if (!pd->dead)
		ret = pd_rx_enable(pd, on, true);
	mutex_unlock(&pd->lock);
	return ret;
}

static void tell_usb(struct gta8_pd *pd)
{
	int s = pd->attached | (pd->role == TYPEC_SOURCE) << 1 | (pd->data == TYPEC_HOST) << 2;

	if (s == pd->told)
		return;
	pd->told = s;
	dev_info(pd->dev, "ROLE: %s, power %s, data %s\n", pd->attached ? "attached" : "nothing attached",
		 pd->role == TYPEC_SOURCE ? "SOURCE" : "SINK", pd->data == TYPEC_HOST ? "HOST" : "DEVICE");
	if (pd->usb_update)
		pd->usb_update(true, pd->src, pd->attached, pd->role == TYPEC_SOURCE, pd->data == TYPEC_HOST);
}

static int tcpc_set_roles(struct tcpc_dev *t, bool attached, enum typec_role role, enum typec_data_role data)
{
	struct gta8_pd *pd = container_of(t, struct gta8_pd, tcpc);
	int ret = 0;

	mutex_lock(&pd->lock);
	pd->attached = attached;
	pd->role = role;
	pd->data = data;
	if (!attached)
		swap_finish(pd, false, "port reset");
	if (!pd->dead)
		ret = upd(pd, PD_CFG0, PD_IS_SOURCE, role == TYPEC_SOURCE ? PD_IS_SOURCE : 0) ?:
		      upd(pd, PD_HEAD, PD_HEADER_PWR_ROLE | PD_HEADER_DATA_ROLE,	/* automatic GoodCRC */
			  (role == TYPEC_SOURCE ? PD_HEADER_PWR_ROLE : 0) |
			  (data == TYPEC_HOST ? PD_HEADER_DATA_ROLE : 0));
	tell_usb(pd);
	mutex_unlock(&pd->lock);
	return ret;
}

/* the hardware toggles by itself; what is already plugged in has to be reported again */
static int tcpc_start_toggling(struct tcpc_dev *t, enum typec_port_type type, enum typec_cc_status cc)
{
	struct gta8_pd *pd = container_of(t, struct gta8_pd, tcpc);
	struct tcpm_port *port = READ_ONCE(pd->port);

	if (port)
		tcpm_cc_change(port);	/* handled after tcpm is in TOGGLING (same worker) */
	return 0;
}

/* ---- the Type-C block, polled ---- */
static void poll_fn(struct work_struct *w)
{
	struct gta8_pd *pd = container_of(to_delayed_work(w), struct gta8_pd, poll);
	bool cc_ev = false, vb_ev = false, bad = false, vbus;
	int st, db, s, rp;

	mutex_lock(&pd->lock);
	if (pd->dead)
		goto out;
	log_regs(pd, false);
	if (pd->mode != MODE_RUN)
		goto out;
	st = rd(pd, TC_STATUS);
	db = rd(pd, TC_DBG1);
	if (st < 0 || db < 0)
		goto out;
	vbus = db & TC_VBUS_OK;
	if (vbus != pd->vbus) {
		WRITE_ONCE(pd->vbus, vbus);
		vb_ev = true;
	}
	if (pd->swap && time_after(jiffies, pd->swap_end)) {
		swap_finish(pd, false, "TIMEOUT");
		bad = true;
	}
	if (!state_frozen(pd)) {
		s = st & TC_STATE;
		if (s != ST_SNK && s != ST_SRC && s != ST_DEBUG)
			s = 0;
		/* unknown: does the block change its state in a swap? If it keeps the old one, read it as the new one */
		if (pd->alias && s == pd->alias && (s == ST_SNK || vbus))
			s = s == ST_SNK ? ST_SRC : ST_SNK;
		else
			pd->alias = 0;
		rp = FIELD_GET(TC_RP_SEEN, st);
		if (s != pd->state) {
			if (s) {
				pd->cc1 = st & TC_CC1;
				pd->cc_is_rd = s != ST_SRC;
				pd->rx_errs = 0;
				pd->tx_ctrl = pd->rx_ctrl = 0;
				upd(pd, PD_INT_EN, PD_I_RX_ERR, PD_I_RX_ERR);
				pd_flush(pd, true);
			}
			pd->state = s;
			pd->rp = rp;
			cc_ev = true;
		} else if (s == ST_SNK && rp != pd->rp) {
			pd->rp = rp;
			cc_ev = true;
		}
		/* backstop, should tcpm be late: our 5 V only while a sink is attached */
		pd->state_miss = pd->vbus_on && s != ST_SRC ? pd->state_miss + 1 : 0;
		if (pd->vbus_on && (s == ST_SNK || pd->state_miss >= 3)) {
			dev_warn(pd->dev, "boost off: typec state %d\n", s);
			boost_off(pd);
			bad = true;
		}
	}
	/* the charger chip dropped the boost by itself (overload, outside power) */
	if (pd->vbus_on && !vbus && time_after(jiffies, pd->boost_since + HZ / 2)) {
		if (++pd->boost_bad == 5) {
			dev_warn(pd->dev, "boost on but no 5 V on the port\n");
			boost_off(pd);
			bad = true;
		}
	} else {
		pd->boost_bad = 0;
	}
	if (vb_ev)
		tcpm_vbus_change(pd->port);
	if (cc_ev)
		tcpm_cc_change(pd->port);
	if (bad)
		tcpm_port_error_recovery(pd->port);
out:
	mutex_unlock(&pd->lock);
	if (!pd->dead)
		queue_delayed_work(pd->wq, &pd->poll,
				   msecs_to_jiffies(pd->mode == MODE_RUN && (pd->state || pd->swap) ? 30 : 100));
}

/* ---- bind / unbind ---- */
static int find_pmic(struct gta8_pd *pd)
{
	struct device_node *np = of_find_compatible_node(NULL, NULL, "sprd,sc2730");

	if (!np)
		return -ENODEV;
	pd->pmic = bus_find_device_by_of_node(&spi_bus_type, np);
	of_node_put(np);
	if (!pd->pmic)
		return -EPROBE_DEFER;
	pd->map = dev_get_regmap(pd->pmic, NULL);
	return pd->map ? 0 : -EPROBE_DEFER;
}

static int make_connector(struct gta8_pd *pd)
{
	u32 ma = clamp(sink_ma, 500, 2000);
	/* 5 V only, on purpose: nothing above 5 V can ever be negotiated */
	u32 snk[] = { PDO_FIXED(5000, ma, PDO_FIXED_USB_COMM | PDO_FIXED_DATA_SWAP | (pd->src ? PDO_FIXED_DUAL_ROLE : 0)) };
	u32 out[] = { PDO_FIXED(5000, 900, PDO_FIXED_USB_COMM | PDO_FIXED_DATA_SWAP | PDO_FIXED_DUAL_ROLE) };
	u8 prev[] = { rev == 2 ? 2 : 3, 0, 1, 0 };
	struct property_entry p[] = {
		PROPERTY_ENTRY_STRING("compatible", "usb-c-connector"),
		PROPERTY_ENTRY_STRING("label", "USB-C"),
		PROPERTY_ENTRY_STRING("data-role", "dual"),
		PROPERTY_ENTRY_STRING("power-role", pd->src ? "dual" : "sink"),
		PROPERTY_ENTRY_U32("op-sink-microwatt", 2500000),
		PROPERTY_ENTRY_U32_ARRAY("sink-pdos", snk),
		PROPERTY_ENTRY_U32_ARRAY("source-pdos", out),
		PROPERTY_ENTRY_U8_ARRAY("pd-revision", prev),
		{ }
	};

	pd->fw = fwnode_create_software_node(p, NULL);	/* copies p */
	return PTR_ERR_OR_ZERO(pd->fw);
}

static void unhook(struct gta8_pd *pd)
{
	if (pd->sgm_limit) {
		pd->sgm_limit(0);
		symbol_put(gta8_sgm_pd_limit);
	}
	if (pd->usb_update) {
		pd->usb_update(false, false, false, false, false);
		symbol_put(gta8_usb_pd_update);
	}
	pd->sgm_limit = NULL;
	pd->usb_update = NULL;
}

static void pd_teardown(struct gta8_pd *pd)
{
	mutex_lock(&pd->lock);
	if (pd->have_saved)
		regmap_write(pd->map, PD_INT_EN, 0);
	pd->dead = true;
	mutex_unlock(&pd->lock);
	if (pd->wq)
		cancel_delayed_work_sync(&pd->poll);
	if (pd->irq_on)
		free_irq(pd->irq, pd);
	pd->irq_on = false;
	if (pd->port)
		tcpm_unregister_port(pd->port);
	pd->port = NULL;
	mutex_lock(&pd->lock);
	boost_off(pd);
	pd->swap = SWAP_NONE;
	pd_hw_restore(pd);
	mutex_unlock(&pd->lock);
	unhook(pd);
	if (pd->irq > 0)
		irq_dispose_mapping(pd->irq);
	if (pd->wq)
		destroy_workqueue(pd->wq);
	if (!IS_ERR_OR_NULL(pd->fw))
		fwnode_remove_software_node(pd->fw);
	put_device(pd->pmic);
}

static int pd_start(struct gta8_pd *pd)
{
	struct irq_fwspec fs = { .param_count = 1, .param = { PMIC_IRQ_PD } };
	struct tcpm_port *port;
	int ret;

	pd->wq = alloc_ordered_workqueue("gta8-pd", 0);
	if (!pd->wq)
		return -ENOMEM;
	log_regs(pd, true);
	if (pd->mode == MODE_LOG) {
		queue_delayed_work(pd->wq, &pd->poll, 0);
		return 0;
	}
	if (pd->mode == MODE_RUN) {
		pd->usb_update = symbol_get(gta8_usb_pd_update);
		pd->sgm_limit = symbol_get(gta8_sgm_pd_limit);
		if (!pd->usb_update)
			dev_warn(pd->dev, "this kernel's gta8_musb has no PD hook: negotiation only, USB does not follow\n");
		if (pd->src && !pd->usb_update) {
			dev_err(pd->dev, "src=1 refused: gta8_musb would switch the same 5 V boost\n");
			return -EOPNOTSUPP;
		}
	}
	if (pd->src) {
		pd->boost = devm_regulator_get_optional(pd->dev, "sgm41542-otg-vbus");
		if (IS_ERR(pd->boost))
			return dev_err_probe(pd->dev, PTR_ERR(pd->boost), "no 5 V boost regulator\n");
	}
	fs.fwnode = dev_fwnode(pd->pmic);
	pd->irq = irq_create_fwspec_mapping(&fs);
	if (pd->irq <= 0)
		return dev_err_probe(pd->dev, -ENXIO, "no PMIC irq %d\n", PMIC_IRQ_PD);
	ret = pd_hw_init(pd);
	if (ret)
		return ret;

	if (pd->mode == MODE_RUN) {
		ret = make_connector(pd);
		if (ret)
			return ret;
		if (pd->usb_update)	/* takes the boost away from gta8_musb first */
			pd->usb_update(true, pd->src, false, false, false);
		WRITE_ONCE(pd->vbus, vbus_there(pd));
		pd->tcpc.fwnode = pd->fw;
		pd->tcpc.init = tcpc_init;
		pd->tcpc.get_vbus = tcpc_get_vbus;
		pd->tcpc.set_cc = tcpc_set_cc;
		pd->tcpc.get_cc = tcpc_get_cc;
		pd->tcpc.set_polarity = tcpc_set_polarity;
		pd->tcpc.set_vconn = tcpc_set_vconn;
		pd->tcpc.set_vbus = tcpc_set_vbus;
		pd->tcpc.set_current_limit = tcpc_set_current_limit;
		pd->tcpc.set_pd_rx = tcpc_set_pd_rx;
		pd->tcpc.set_roles = tcpc_set_roles;
		pd->tcpc.start_toggling = tcpc_start_toggling;
		pd->tcpc.pd_transmit = tcpc_pd_transmit;
		port = tcpm_register_port(pd->dev, &pd->tcpc);
		if (IS_ERR(port))
			return dev_err_probe(pd->dev, PTR_ERR(port), "tcpm port\n");
		WRITE_ONCE(pd->port, port);
	}
	ret = request_threaded_irq(pd->irq, NULL, pd_irq, IRQF_ONESHOT, "gta8-pd", pd);
	if (ret)
		return dev_err_probe(pd->dev, ret, "irq\n");
	pd->irq_on = true;
	mutex_lock(&pd->lock);
	if (pd->mode == MODE_LISTEN)
		ret = pd_rx_enable(pd, true, false);	/* no GoodCRC: the other side sees "no PD here" */
	ret = ret ?: regmap_write(pd->map, PD_INT_EN, PD_INT_USED);
	mutex_unlock(&pd->lock);
	if (ret)
		return ret;
	if (pd->port) {
		tcpm_vbus_change(pd->port);
		tcpm_cc_change(pd->port);
	}
	queue_delayed_work(pd->wq, &pd->poll, 0);
	return 0;
}

static int gta8_pd_probe(struct platform_device *pdev)
{
	struct gta8_pd *pd;
	int ret;

	if (mode <= MODE_OFF || mode > MODE_RUN)
		return -ENODEV;
	pd = devm_kzalloc(&pdev->dev, sizeof(*pd), GFP_KERNEL);
	if (!pd)
		return -ENOMEM;
	pd->dev = &pdev->dev;
	pd->mode = mode;
	pd->src = src && mode == MODE_RUN;
	pd->told = -1;
	pd->quiet_until = jiffies;
	mutex_init(&pd->lock);
	INIT_DELAYED_WORK(&pd->poll, poll_fn);
	ret = find_pmic(pd);
	if (ret) {
		put_device(pd->pmic);
		return ret;
	}
	platform_set_drvdata(pdev, pd);
	dev_info(pd->dev, "mode %d (%s)%s\n", pd->mode, pd->mode == MODE_LOG ? "log only, nothing is written" :
		 pd->mode == MODE_LISTEN ? "listen, never answers" : "run", pd->src ? ", source + power swap" : "");
	ret = pd_start(pd);
	if (ret)
		pd_teardown(pd);
	return ret;
}

static void gta8_pd_remove(struct platform_device *pdev)
{
	pd_teardown(platform_get_drvdata(pdev));
	dev_info(&pdev->dev, "off, registers put back\n");
}

/* restart / kexec: stop answering, boost off, CC back to the hardware */
static void gta8_pd_shutdown(struct platform_device *pdev)
{
	struct gta8_pd *pd = platform_get_drvdata(pdev);

	mutex_lock(&pd->lock);
	pd->dead = true;
	boost_off(pd);
	pd_hw_restore(pd);
	mutex_unlock(&pd->lock);
	cancel_delayed_work_sync(&pd->poll);
}

static struct platform_driver gta8_pd_driver = {
	.probe	= gta8_pd_probe,
	.remove	= gta8_pd_remove,
	.shutdown = gta8_pd_shutdown,
	.driver	= { .name = "gta8-pd" },
};

static int __init gta8_pd_init(void)
{
	int ret = platform_driver_register(&gta8_pd_driver);

	if (ret)
		return ret;
	gta8_pd_pdev = platform_device_register_simple("gta8-pd", PLATFORM_DEVID_NONE, NULL, 0);
	if (IS_ERR(gta8_pd_pdev)) {
		platform_driver_unregister(&gta8_pd_driver);
		return PTR_ERR(gta8_pd_pdev);
	}
	return 0;
}
late_initcall(gta8_pd_init);

static void __exit gta8_pd_exit(void)
{
	platform_device_unregister(gta8_pd_pdev);
	platform_driver_unregister(&gta8_pd_driver);
}
module_exit(gta8_pd_exit);

MODULE_DESCRIPTION("Galaxy Tab A8 (SC2730) USB Power Delivery");
MODULE_LICENSE("GPL");
