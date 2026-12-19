# Tab A8 charger on mainline: SGM41542 (Dec 18 2026, compile-only)

## Files
- `dt-snippet.dtsi`: AP I2C4 controller (`i2c@700000` under `/soc/apb@70000000` = 0x70700000) + `/aliases i2c4` + `charger@3b` ("sgmicro,sgm41542") with `regulators/otg-vbus`. ml-make-dts.sh appends it when CHG=1.
- `ml-add-charger.sh`: patches mainline `drivers/power/supply/sgm41542_charger.c` so it is read-only by default (python string replacements, `git checkout` first, so running it again is safe). To undo: `git checkout drivers/power/supply/sgm41542_charger.c`.
- `USB-HOST.md`: research and plan for USB host (hub + keyboard dongle).
- Wiring: `ml-build.sh` with CHG=1 runs `charger/ml-add-charger.sh` and sets `-e I2C_SPRD -e CHARGER_SGM41542`. Without CHG it reverts the driver file and sets `-d` on both, so switching back is clean. `ml-make-dts.sh` with CHG=1 appends the snippet.
- New in ml-build.sh: `MLOUT=<dir>` sends Image-ml and the dtb somewhere other than push/. Use it for compile checks so a pushed test image isn't overwritten.

## Build result
`DISP=drm CHG=1 MLOUT=scratchpad/chgout` gave ML_BUILD_OK on Dec 18 at 03:33. Image is 75.1 MB, dtb 24 KB. No new warnings; the only warning is the old rebootescrow unit-name one. The dtb checks out:
- `/aliases/i2c4` = /soc/apb@70000000/i2c@700000
- charger `interrupts-extended` = <ap_gpio 156 EDGE_FALLING>
- clocks = <apapb_gate 13> <ap_clk 9> <ext_26m>

I used DISP=drm because the tree was last built that way. A plain `CHG=1` build works the same way, but it reverses the DRM patch, as every default build does.

## Hardware facts (from live.dts and the vendor tree)
- Bus: live `i2c@70700000` is "sprd,sharkl5pro-i2c", GIC SPI 15 level, 400 kHz, clocks <apapb-gate 13 = CLK_I2C4_EB>, <ap-clk 9 = CLK_AP_I2C4>, <ext-26m>. The vendor and mainline i2c-sprd.c use the same register layout. The vendor driver adds only a syscon reset (`i2c_rst`, 0x71000004 bit 12) for stuck-bus recovery, plus NACK_EN. Mainline matches "sprd,sc9860-i2c". It needs an `i2cN` alias, or `i2c_add_numbered_adapter(-ENODEV)` fails, so the snippet adds one. No pinctrl: the bootloader already muxed the pins.
- Other devices on this bus (not declared): flash LED ocp8137@63, vl53l0@52, tcs3430@39, ucp1301@58. The sy6970@68 and bq25890@6a nodes are alternate charger footprints. The fitted chip is the SGM at 0x3b.
- Charger IRQ: live `irq-gpio = <0x20 0x9c 0x01>`. Phandle 0x20 is gpio@32070000 = our `&ap_gpio` (aon + 0x70000), so this is GPIO 156, active low. The chip pulses INT low, and mainline requests IRQF_TRIGGER_FALLING.
- Part ID: the vendor reads REG0B bits 6:3 and expects 13 (0b1101). Mainline expects `(REG0B & GENMASK(6,3)) == BIT6|BIT5|BIT3`, which is the same value, and only warns on a mismatch. No difference.
- Charge enable: the vendor also drives the chip's CE pin through an SC2730 PMIC bit (`charger_pd`, SGM4154X_DISABLE_PIN_MASK_2730). Mainline doesn't know about it and doesn't touch it, so charging stays in whatever state Android left it.
- Vendor charger setup (hw_init): REG_RST, then VINDPM = 4.3 V, VREG = 4.368 V (battery 4.38 V, 32 mV steps), ITERM from 64 mA (register 1), input limit 500 mA (unknown type), recharge 200 mV, safety timer OFF. When charging it raises the input/charge limits by charger type (DCP limit 2.0 A / charge 1.55 A, SDP 0.54 A / 0.5 A, CDP 1.15 A). It turns the chip watchdog on at 40 s and feeds it every 15 s.

## Register-write safety: what stock mainline writes at probe (only with `sgm41542_charger.gta8_rw=1`)
Our battery node: 4.38 V, no constant-charge-current-max, no charge-term-current, no precharge-current.

| Reg | Field | Stock mainline value | Vendor/POR | Verdict |
|---|---|---|---|---|
| 05 | WDT timer | 00 = off, plus REG01 WDT_RST | vendor 40 s while charging | safe (settings just stop timing out) |
| 03 | IPRECHG | 180 mA | POR 180 mA | safe |
| 04 | VREG | 4.368 V (reg 16) | vendor 4.368 V | safe, same as vendor |
| 03 | ITERM | 180 mA (default, no DT value) | vendor ~120 mA | safe (ends charging a little earlier) |
| 02 | ICHG | **2.04 A** (default, no DT value) | vendor max 1.55 A (DCP), 0.5 A (SDP) | **above vendor**: about 0.3 C, likely inside the cell spec, but beyond what Samsung uses |
| 06/0F | VINDPM | 4.5 V | vendor 4.3 V | safe |
| 00 | IINDPM | **2.4 A** (also rewritten by the IRQ on every VBUS plug-in) | vendor 0.5 A for SDP/unknown, 2.0 A for DCP | **risky for the source**: on a PC port (500 mA) the chip may pull up to 2.4 A until VINDPM limits it |
| 06 | VAC OVP | **14 V** | POR 6.5 V; the vendor never changes it | **risky**: removes the 6.5 V input over-voltage cut |
| 0D | JEITA_EN | **0 = off** | POR / vendor untouched | **risky**: turns off the chip's own hot/cold charge reduction, and mainline has no software thermal charge control |
| 0A | VINDPM/IINDPM int masks | 1 = masked | - | safe |
| 04 | VRECHG | 200 mV | vendor 200 mV | safe |

The OTG regulator registers without voltage or current constraints, so the regulator core writes nothing at registration. If Android left OTG_EN=1, regulator late-cleanup (about 30 s after boot) clears it. That is a safe write: it only turns the 5 V boost off.

**Verdict: stock mainline is NOT acceptable on this board (OVP 14 V, JEITA off, 2.04 A / 2.4 A above vendor).** Patched behaviour (default, `gta8_rw=0`):
- Probe (`hw_init`) reads registers 0x00-0x0f, logs them in two `gta8 read-only: regs ...` lines, and fills init_data from the hardware (VREG / ICHG / IINDPM / VINDPM / ITERM). It writes nothing.
- sysfs `set_property` returns -EPERM.
- The VBUS-good IRQ only reads state and calls `power_supply_changed`. It no longer writes IINDPM.
- Suspend/resume write nothing (no watchdog changes).
- The OTG regulator stays fully functional, but only when a consumer enables it (needed for USB host).
- `sgm41542_charger.gta8_rw=1` on the command line restores the stock driver exactly.

**What to know about read-only mode.** If Android was charging, the chip watchdog is running at 40 s and nobody feeds it on mainline. Within 40 s the chip resets its registers to power-on defaults: VREG 4.208 V, ICHG 2.04 A, OVP 6.5 V, JEITA at default. This already happens in every mainline test today, because there was no charger driver before. It is battery-safe: 4.208 V is below the 4.38 V maximum. The probe dump shows which state the chip is in: REG05 bits 5:4 = WDT setting, REG09 bit 7 = watchdog fault.

## What works once it runs (expected; not tested on the tablet)
- `/sys/class/power_supply/sgm4154x-charger`: online, present (VBUS good), status, charge_type, constant_charge_voltage/current, input_current_limit (all read live from the chip).
- The fuel gauge's `status` is still separate (sc27xx-fgu).

## First test (when allowed)
1. Build with CHG=1 and jump.
2. In ml-shell: `dmesg | grep -i "sgm\|i2c"`. You should see the two register-dump lines plus "vreg ... (nothing written)".
3. `cat /sys/class/power_supply/sgm4154x-charger/{online,status,constant_charge_voltage}`.
4. Plug and unplug the charger and look for power_supply uevents.

If the I2C bus doesn't come up (-ETIMEDOUT or NACK), check the I2C4 clock gate and whether the old kernel left the controller in reset (the `i2c_rst` syscon bit).

## Open items
- Charger type detection (BC1.2 via SC2730 and the typec extcon) and setting IINDPM per type: needed before any write mode makes sense.
- If we ever enable writes, add `constant-charge-current-max-microamp = <1550000>`, `charge-term-current-microamp = <64000>` and `precharge-current-microamp` to `gta8_bat`, plus `input-current-limit-microamp = <500000>`. Also patch out the OVP 14 V and JEITA-off writes.
