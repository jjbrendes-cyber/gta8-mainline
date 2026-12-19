# USB host role (A/B) on the Tab A8: what the vendor kernel does, and our fix (Dec 18 2026, compile-only)

Problem: mainline host mode powers VBUS (charger OTG boost) but the MUSB stays a B-device
(DEVCTL 0x99: BDEVICE=1, HM=0). Ubuntu Touch with the same hub: DEVCTL 0x5d (HM=1), OTG_EXT_CSR 0x41,
and the PHY regs we set are identical (aon 0x208 0x40000002, g2 0x58/0x60/0x74).

Vendor tree: WSL gta8-build `~/code/kernel-gta8`. Paths below are relative to it.

## 1. How the vendor kernel goes to host

Chain: SC2730 Type-C hardware sees Rd on CC -> PMIC irq 8 -> `sc27xx_typec_interrupt` -> extcon
EXTCON_USB_HOST -> `musb_sprd_id_notifier` -> `sprd_musb_work` -> runtime PM resume of the glue ->
PHY init + host bits -> 150 ms -> SESSION + HOST_FORCE_EN.

- `drivers/usb/typec/sc27xx_typec.c`
  - 520-552 `sc27xx_typec_interrupt`: reads INT_MASK (+0x18) and STATUS (+0x1c, state = bits 4:0), connects on
    the attach bit, clears via INT_CLR (+0x10).
  - 327-420 `sc27xx_typec_connect`: ATTACHED_SRC (state 5) gives power role SOURCE and data role HOST. With
    `use_pdhub_c2c` (set on this board) 259-266 sets extcon EXTCON_SOURCE + EXTCON_USB_HOST.
  - 554-619 `sc27xx_typec_enable`: MODE (+0x04) [1:0] = DRP (DT `mode = <2>`), TCCDE_CNT (+0x20) = 0xc7f,
    INT_EN (+0x0c) |= attach|detach.
  - Nothing here touches the AP USB PHY or controller. The Type-C block only reports through extcon.
- `drivers/usb/musb/musb_sprd.c`
  - 722-798 `musb_sprd_id_notifier`: USB_HOST=1 sets `vbus_active` and `wq_mode = HOST`, then queues the work.
  - 990-1214 `sprd_musb_work`: `musb_host_start` (1048-1052), `MUSB_HST_MODE` (1132-1133). With
    `use_pdhub_c2c` the VBUS regulator is NOT enabled here (1146): the PD/TCPM driver does it instead
    (`sc27xx_pd.c` 972-1035 `sc27xx_pd_set_vbus` -> charger OTG regulator). DP/DM go to the PHY (1116-1117,
    PMIC 0x1ba0 bits 14+0, `include/linux/power/sc2730-usb-charger.h` 56-80). Then `pm_runtime_get_sync` (1177)
    and OTG state A_HOST (1200-1201).
  - 2050-2085 `musb_sprd_runtime_suspend`: `usb_phy_vbus_off` (= `sprd_hostphy_set(0)`), clk off,
    `usb_phy_shutdown`.
  - 2087-2120 `musb_sprd_runtime_resume`: `usb_phy_init`, then `usb_phy_vbus_on`, then **msleep(150)**, then
    `sprd_musb_enable`.
  - 129-176 `sprd_musb_enable`, host branch: DEVCTL |= SESSION, then OTG_EXT_CSR (0x34b) |= HOST_FORCE_EN 0x01
    (| TX_CMPL_MODE 0x40 when multipoint).
- `drivers/usb/phy/phy-sprd-sharkl5.c`
  - 102-153 `sprd_hostphy_set` (= `phy.set_vbus`, line 602): on = aon 0x327d0208 bit3 IDDIG = 0, g2 0x74 |= 0x6,
    0x60 |= 0x18, 0x58[15:0] = 0x200. Off = IDDIG = 1 and those bits cleared.
  - 262-299 `sprd_hsphy_shutdown`: **vbus-valid OFF** (aon 0x204 bit24 VBUS_VALID_PHYREG = 0, g2 0x58 bit16
    VBUSVLDEXT = 0), PHY power down, isolation on, ref clocks off, and the reset flag cleared.
  - 176-260 `sprd_hsphy_init`: vbus-valid ON (213-220), then the PHY + UTMI soft reset (252-255, aon 0x0c), because
    shutdown cleared the reset flag.

The difference to us: vendor switching B->A always goes through suspend/resume, so the controller sees
**vbus-valid drop** (B-session ends), then a PHY/UTMI reset, then IDDIG=0 before SESSION is set again. Our glue
forces vbus-valid at probe and never drops it, so the B-session the old kernel left (gadget to the PC) never
ends. Clearing SESSION alone (test 94) doesn't help: with VBUS valid, a B-device holds its session. Test 90
fits this. Host only came up after the hub's power input was pulled. That was a real VBUS drop, then our boost.
Whether the forced PHYREG path or the real VBUS comparator ended the session is not proven. aon 0x204 is
0x01000000 on UT (bit23 PHYREG_SEL = 0).

No register outside the AP USB PHY/controller takes part in the A/B decision. The PMIC Type-C/PD drivers only
pass on events (extcon) and switch VBUS (regulator). There is no IDDIG mux in the PMIC.

## 2. SC2730 Type-C block (PMIC regmap, base 0x380; DT `typec@380`, PMIC irq 8)

| reg | off | bits |
|---|---|---|
| EN | 0x380 | 4 USB20_ONLY, 7 TRY_SRC_EN, 8 TRY_SNK_EN (`sc27xx_pd.c` 51-52, 743-823) |
| MODE | 0x384 | [1:0] 0 SNK / 1 SRC / 2 DRP; [3:2] Rp level (PD sets 3 = 3 A, `sc27xx_pd.c` 1702) |
| PD_CFG | 0x388 | 0 PD_SUPPORT, 6 contract, 9 no-check-detach, 13/12 VCONN LDO en/rdy |
| INT_EN | 0x38c | 0 attach, 1 detach |
| INT_CLR | 0x390 | write-1 clear |
| INT_RAW | 0x394 | raw events (mask 0x3ff) |
| INT_MASK | 0x398 | masked status (read by the irq handler) |
| STATUS | 0x39c | [4:0] state (0 det_snk, 2 ATTACHED_SNK, 3 det_src, 5 ATTACHED_SRC, 7 audio, 8 debug...), 5 final switch = CC1, [7:6] Rp current seen |
| TCCDE_CNT | 0x3a0 | debounce (vendor writes 0xc7f) |
| RTRIM | 0x3bc | CC trim from efuse 0x1a |
| SW_CFG | 0x3d4 | [13:12]/[15:14] CC1/CC2 software switch (PR swap) |
| WC_REG | 0x3d8 | 2 PR_SWAP, 1 VCONN_SWAP |
| DBG1 | 0x3e0 | 8 VBUS_OK, 9 CONN_CC, [7:0] CC code (0x01/0xf1/0xf7 = CC1, 0x10/0x1f/0x7f = CC2) |

PD block: base 0xe00 (`sc27xx_pd.c` 55-70); PD_CFG0 +0x10 bit9 = PD power role (`sc27xx_pd_set_roles`
1064-1085). Module enable PMIC 0x1808 bit13 TYPEC_PD_EN (PD driver only; we do not write it).

- Forcing source/DFP without TCPM: MODE[1:0] = 1 (SRC). The hardware toggles in SRC only and goes to
  ATTACHED_SRC (5) when it sees Rd. VBUS still has to come from the charger boost (which we already do). The data
  role is purely the AP-side sequence above.
- Reading the attach state: STATUS & 0x1f, DBG1 bit 8 (VBUS_OK) and bit 9 (CONN_CC).
- The normal kernel's typec probe rewrites MODE = DRP (`sc27xx_typec_enable`), so a forced mode can't outlive a
  reboot into the normal kernel. We also restore it in a reboot notifier.

## 3. Test 90 Oops vs the Type-C irq

Not the Type-C irq. That is PMIC (mfd) irq 8, which mainline never requests, so it stays masked. The Oops was in
`sprd_pmic_eic_irq_handler` = the PMIC **EIC** block (gpio@280, PMIC irq 4). The live DT uses PMIC EIC line 0 as
`extcon-gpio` `vbus-gpio` (display/live.dts 7374): the VBUS-detect line. Mainline has no consumer for it, so it was
unmapped. It fired when the hub's power was pulled, which fits the VBUS change. Lines 1/4 = power/vol-down keys
and 3 = battery detect are mapped in mainline. The exact line number is in the test 90 log
(`~/kexec-work/last_kmsg-kexec-test90.txt` on the tablet), not checked here.

## 4. What changed (ml-usb/gta8_musb.c, host builds only = USBHOST=1, active only with gta8_musb.mode=host)

- `gta8_role_cycle_run()`: the vendor suspend->resume sequence, run once right after the OTG boost turns on
  (instead of the old session restart). Steps: SESSION off, HOST_FORCE_EN off; `hostphy_set(0)`; vbus-valid off;
  200 ms; vbus-valid on; [mode 2: PHY+UTMI soft reset]; `hostphy_set(1)`; 150 ms; SESSION + HOST_FORCE_EN. It is
  skipped if the controller is already host. Log line:
  `gta8-usb: role cycle N (...): devctl 0xAA -> vbus-valid off 0xBB -> 0xCC = HOST / A-device / still B-device`.
  Retries every 15 s while still B (up to `role_retries`).
- The role logger (every 1 s, logs only on change) adds a read-only Type-C line:
  `gta8-usb: typec t=..s state N NAME cc1|cc2 | en mode int_en int_raw status dbg1 (vbus_ok, cc) dpdm`
  (PMIC regmap through the sc2730 spi device; no DT change).
- Bootargs: `gta8_musb.role_cycle=0|1|2` (default 2; 0 = old restart_session path), `gta8_musb.role_retries=3`,
  `gta8_musb.typec=0` (no Type-C reads), `gta8_musb.typec_mode=src|snk|drp` (default: none = no PMIC write; writes
  ONLY PMIC 0x384 bits 1:0, restored at reboot).
- PMIC writes: only `typec_mode`, and only Type-C MODE. Nothing in regulators or the charger. AP writes: aon
  0x204/0x208/0x0c and g2 0x58/0x60/0x74, all already written by this glue before.

## 5. Test plan (next on-tablet test, variant usbhost rebuilt)

Never plug the PC cable into the hub (boot-loop rule).
1. Test A (default cycle): bootargs `sgm41542_charger.gta8_otg=1 gta8_musb.mode=host gta8_musb.vbus_wait=420`.
   Jump over the PC cable. Jake unplugs the PC cable and plugs the UNPOWERED hub + keyboard dongle.
   Look for: `VBUS boost on`, then `role cycle 1 (after boost) ... = HOST/A-device`, then `usb 1-1: new high-speed`,
   plus `typec ... state 5 ATTACHED_SRC` once the hub is in.
   If the hub goes in before the boost is on, fine. If after: the retry (15 s) covers it, or HM goes 1 on connect.
2. If still B-device: Test B = same + `gta8_musb.typec_mode=src`. Compare the typec lines (state 5 with VBUS_OK?).
3. If the cycle itself misbehaves (USB dead or Oops right after `role cycle`): `gta8_musb.role_cycle=1` (no PHY
   reset).
4. Report the `role cycle`, `typec` and `role t=` lines (grep `gta8-usb: role\|typec`).
