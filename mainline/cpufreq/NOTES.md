# CPU speed (cpufreq) for mainline on the Tab A8

State Dec 22 (r2, after the review): compile-checked and table-checked only. No register was read or written on the tablet by this work.

## How the hardware does it
Linux writes one number per cluster (the "work index"). The chip looks it up in a map table, votes a voltage grade,
changes the voltage itself, waits, then switches the clock. Shared clocks (SCU, periph, GIC) follow by the same table.
- cpu0-5: PMIC SC2730 DCDC_CPU (0x1844, 3125 uV per step) over ADI hardware channels 17/19. Mainline's ADI driver
  already programs these channels from `sprd,hw-channels` in ums512.dtsi.
- cpu6-7: separate FAN53555-type buck, I2C address 0x60, over the **hardware I2C block 0x32060000**.
  **Mainline has no driver for that block and nothing in our kernel enables it.** This driver sets it up itself
  (same steps as vendor i2c-sprd-hw.c, 1 MHz). No other kernel option or DT node is needed for it.

## Files
- `gta8-cpufreq.c` the driver, module or built in, no DT node needed
- `ml-add-cpufreq.sh` puts it in the tree (`CPUFREQ=y` = built in, default module); `ML_TREE=` = other tree
- `dt-snippet.dtsi` optional: cooling maps, cpu capacity, fuse cells. Goes after thermal/dt-snippet.dtsi
- `check-compile.sh` compile check in ~/code/ml-cpufreq-check; `check-tables.py` compares the C tables with live.dts

Config: MODULES, CPU_FREQ, CPU_FREQ_GOV_SCHEDUTIL, CPU_THERMAL, CPU_FREQ_THERMAL, THERMAL, SPI_SPRD_ADI,
MFD_SC27XX_PMIC. All already on in ~/code/mainline/.config.

## Trying it live
    insmod gta8-cpufreq.ko              # stage 0: log only
    dmesg | grep gta8-cpufreq           # last line: STAGE1_OK or STAGE1_NO: reasons
    rmmod gta8-cpufreq
    insmod gta8-cpufreq.ko stage=1 big=0   # cpu0-5 only, up to 1536 MHz; then rmmod
    insmod gta8-cpufreq.ko stage=1      # cpu6-7 too, up to 1228.8 MHz: first use of the buck
    rmmod gta8-cpufreq                  # goes back to 1536 / 1228.8 MHz and measures it
    insmod gta8-cpufreq.ko stage=2      # up to 2002 MHz
Extra: `throttle_c=80` (limiter, see below).
`echo 1 > /sys/module/gta8_cpufreq/parameters/dump` logs all registers again.
The .ko must come from the same source and .config as the running Image (`make drivers/cpufreq/gta8-cpufreq.ko` in
~/code/mainline after ml-add-cpufreq.sh; its vermagic must say 7.3.9+, a copy without .git makes 7.3.9). Built in: `gta8_cpufreq.stage=N` bootarg.

**STAGE1_OK needs all of these; stage 1 and 2 run the same check and refuse to start otherwise:**
PLL entries of group B right (MPLL1 not counted with big=0), hardware DVFS off for both clusters (both software bits
set) or on with exactly our map rows and voltages (reload, kexec), cpu0 sel 2 div 0, cpu6 sel 1 div 0, measured
1536 / 1228.8 MHz within 2 %, PMIC raw >= 0x11d, top-dvfs clock 3. If the DVFS clock is off, stage 0 says NO because
sel/div cannot be read; stage 1 then turns only that clock on (the vendor's first step) and checks again.

Then stage 1 and 2 test themselves before cpufreq starts:
1. cpu6-7 only: raw buck register 0x00 must have bit 7 (enable) = 1 and at least 750 mV. Checked before the start, right
   after hardware DVFS goes on, after every grade and every speed
2. voltage only: the clock stays at 768 / 1228.8 MHz while each grade is selected; the PMIC / buck must report exactly
   that value. This goes up to 1.05 V even in stage 1, because it tests all grades
3. each speed is selected and measured with a timed instruction loop (2 % tolerance); a wrong one is dropped
If the voltage does not follow, the cluster is set to the highest boot-or-lower speed its real voltage can carry and is
not registered. For cpu6-7 both software bits are also set again (0x94 bit 0, 0x150 bit 7), about 0.2 ms after going
to row 1. The vendor never does that; it is our own safety step. If cpu0-5 fail, cpu6-7 are not tried.

## Voltage tables
Fuse bytes read live by the lead: 0x17 = 0x02 (cpu0-5), 0x1b = 0x0a (low 3 bits = 2, cpu6-7), 0x13 = 0x02 (dsu)
-> **bin 2, tables T618-2 and T618-2-65**. T618-2 has the same voltages as plain T618, the highest set.
No fuse copy, or a bin other than 1 or 2: the same highest set. Bin 1: T618-1 / T618-1-65.

**Different from the vendor on purpose:** the vendor rewrites voltages and map tables on the running chip each time it
crosses 65 C. Here each grade permanently has the higher of the vendor's cold and hot voltage, so nothing is rewritten.
Cost: at most 19 mV more than the vendor's cold table. Every value is a vendor value and none is above the vendor's
top voltage. The rows are the vendor's cold rows, unchanged; check-tables.py proves both (ALL OK).

| cpu0-5 MHz | 614-1144 | 1228.8 | 1482 | 1536 | 1716 | 1820 | 2002 |
|---|---|---|---|---|---|---|---|
| mV, bin 2 | 762.5 | 793.75 | 884.375 | 906.25 | 971.875 | 1009.375 | 1050 |

| cpu6-7 MHz | 1228.8 | 1482 | 1536 | 1742 | 1872 | 2002 |
|---|---|---|---|---|---|---|
| mV, bin 2 | 750 | 850 | 880 | 960 | 1020 | 1050 |

## Temperature limits
Zones big0-2, lit0-5 and cputop are read by name every 0.5 s; the hottest counts.
- >= 65 C: at most 1820 / 1872 MHz (bin 2, the vendor's -2-65 table), until 2 s below 65 C.
- >= 80 C (`throttle_c`): one speed down every 0.5 s, not below 1536 / 1228.8 MHz. 75-80 C: hold. Below 75 C: one up
  every 2 s. 85 C or more: boot speeds at once.
- no sensor readable: boot speeds. The driver also starts there and climbs one speed per 2 s.
- loaded at 65 C or more: 2002 MHz is not tested and not offered. At 75 C or more, or without sensors: only the boot speeds.

What it means: measured Dec 22, the boot speeds with all 8 cores + GPU loaded already go 34 -> 83 C in 75 s. So 2002 MHz
is for short work from a cool chip, 65 C will come within a minute or so of full load, and in long full load the
limiter ends at the boot speeds and **cannot keep the chip below 80 C**. It only takes away the heat that we add. For a real limit the
thermal framework must go lower (cpu0-5 down to 614 MHz, GPU to 384 MHz); that needs the cooling maps in the snippet.

The lowest cpu6-7 speed is 1228.8 MHz: the vendor table has nothing lower.
Cooling device: CPUFREQ_IS_COOLING_DEV registers it only when the CPU nodes have `#cooling-cells`, so it needs the
snippet (next image). Until then only the driver's own 80 C limit works.

## Set-up order (vendor sprd_cpudvfs_common_init + cpufreq init)
0. hardware I2C: clock 0x327d0008 bit 7, source 0x3208027c = 1 (26 MHz), CTL, DVD0 0x00030005, DVD1 0, STA0 20,
   CTL |= 6, HW_CTL 0x30, PRIL 0x64; read the buck
1. DVFS clock 0x327d0004 bit 7
2. per MPLL: relock + power-down bits, hand N/icp/postdiv to the index, write the vendor's index entries
3. per DCDC: buck type (0x120), grades, start grade 0, wait times ((max step / slew + margin) at 128 MHz),
   PMU 0x4fc bit 0 / 1, idle grade = highest
   With big=0 the hardware I2C, the buck, MPLL1 and the cpu6-7 voltages are skipped.
4. idle-disable bits, map tables, work index 2 / 1 / 3 (cpu0-5 768 MHz, cpu6-7 1228.8 MHz, SCU)
5. SCU, periph, GIC follow; then clear the "software" bits (0x68 bit 20, 0x94 bit 0, 0x150 bits 6 / 7)
Differences: final tables are written directly instead of defaults first; the wait times use our voltages; hardware
already running with our tables (reload, kexec) is first moved to index 2 / 1.

Restart, power off, kexec, emergency restart (priority 256, just before gta8-failsafe's 255) and rmmod: index back to
1536 / 1228.8 MHz, then 2 ms wait so that no buck transfer is cut. No existing file needs an edit for this. The hardware
DVFS itself stays on after rmmod, holding those speeds; only a restart brings back the bootloader's exact registers.

## Why big=0 still writes the cpu6-7 map rows
SCU, periph and GIC follow the votes of both clusters, so with the bootloader's cpu6-7 rows they could be set wrong.
All cpu6-7 rows + index 1 are written, but the cpu6-7 software bits stay set. Inferred to be safe because:
row 1 = LPLL 1228.8 MHz div 1, exactly the clock they already run on (checked just before: sel 1, div 0, measured);
it uses no MPLL1; its SCU/periph/GIC votes are the vendor's for that speed; and in software mode the buck gets a
transfer only from the software request bits (0x138 bits 0 and 7), which we never set. Only the tablet can prove it.

## Does the hardware write 7 or 8 bits to the buck?
Not answered by any source found. The register fields are 7 bits: voltage 0x7f, and a separate 7-bit config 0x3f80
with its own request (REQ1), which fits channels 5 (0x6002, buck CONTROL) and 7 (0x6000, VSEL0). Bit 7 of VSEL0 is the
enable bit in vendor and upstream fan53555.c, and no vendor voltage value contains it. So the hardware must add or keep
it. Indirect evidence that it does: the stock 4.14 log says "Cluster1's hardware dvfs is enable" on every boot and cpu6-7
stay alive. Also from that log: "FAN53555 Option[14] Rev[1] ... Chip ID 14 not supported", so this is a look-alike chip
that neither fan53555.c knows; its bit layout is assumed, not documented. The vendor's DVFS code uses the same
600 mV + 10 mV per step for it. If bit 7 reads 0 while cpu6-7 run, the driver leaves them alone.

## Register map
| Block | Base | Used |
|---|---|---|
| AON gates | 0x327d0000 | 0x4 bit 7 DVFS, 0x8 bit 7 hardware I2C (+0x1000 = set) |
| AON clocks | 0x32080000 | 0x27c I2C source, 0x2d8 DVFS clock (3 = 128 MHz) |
| PMU | 0x327e0000 | 0x4fc, MPLL gates 0x190-0x198 |
| Analog G2 / G3 | 0x323b0000 / 0x323c0000 | MPLL1 0x24-0x44 / MPLL0 0x78-0x98, MPLL2 0xbc-0xdc |
| TOP_DVFS | 0x322a0000 | voltages, delays, software bits, state |
| APCPU_DVFS | 0x322a8000 | map tables, indexes, state |
| Hardware I2C | 0x32060000 | the cpu6-7 buck |
0x150 and 0x16c also hold bits of other subsystems: only the CPU fields are changed.

## Safe reads to do first (plain 32-bit reads)
Stage 0 does all of these except where noted. **Reading a block whose clock is off can crash the kernel**, so group A
comes first. "Expected" for a cold boot is inferred from the measured speeds and vendor code unless it says otherwise.

A. always on
| Address | Expected |
|---|---|
| 0x327d0004 | bit 7 = 1 if the bootloader uses DVFS (unknown). If 0: do NOT read groups C and D |
| 0x327d0008 | bit 7 (unknown). If 0: do NOT read group E |
| 0x320802d8 | low 2 bits = 3. Other values only make voltage waits longer |
| 0x3208027c | low 3 bits, 1 = 26 MHz |
| 0x327e04fc | bits 0, 1; the vendor sets both |
| 0x818, 0x81c | 02000000, 0a000000 (already read) |

B. analog, no gate known to us (mainline's clock driver uses the same blocks)
| Address | Expected |
|---|---|
| 0x323c0078, 7c, 80, 84, 88 | bits 14:4 = 0x25, 0x2c, 0x39, 0x42, 0x46 (962, 1144, 1482, 1716, 1820 MHz), bit 3 = 0 |
| 0x323b0024, 28 | 0x39, 0x43 (1482, 1742 MHz) |
| 0x323c00bc, c0, c4 | 0x15, 0x19, 0x25 (546, 650, 962 MHz), or double with bit 3 = 1 |
| 0x323c008c, 90, 94 / 0x323b002c-40 / 0x323c00c8-d8 | vendor kernel values only; anything on a cold boot |
**Group B decides most**: the vendor kernel never writes the first three rows, so the bootloader or hardware must.

C. APCPU_DVFS, needs 0x327d0004 bit 7
| Address | Expected |
|---|---|
| 0x322a8038 | [1:0] = 2, [4:2] = 0: cpu0 on TWPLL 1536 |
| 0x322a8040 | [11:10] = 1, [14:12] = 0: cpu6 on LPLL 1228.8 |
| 0x322a8214, 224, 22c | the bootloader's indexes: unknown |
| 0x322a8060-88, a0-b8 | the bootloader's map tables: unknown. After stage 1: row 7 at 0x7c = 001188c2, big row 1 at 0xa4 = 00200261 |

D. TOP_DVFS, needs 0x327d0004 bit 7
| Address | Expected |
|---|---|
| 0x322a0068, 94, 150 | bit 20, bit 0, bits 6 / 7: 1 = hardware DVFS still off |
| 0x322a0070, 9c | [3:0] / [8:4] state |
| 0x322a00f4-fc, 12c-130 | bootloader grades: unknown. After stage 1: f4 = 046dfcf4, 12c = 0c972ccf |
| 0x322a0120 | bit 0 = 1 for the external buck |

E. hardware I2C, needs 0x327d0008 bit 7
| Address | Expected |
|---|---|
| 0x32060000, 14, 20, 24, 28, 30, 34 | running and set as by the vendor: CTL has 0x106, 00030005, 0, 14, 30, 64 |
Do not read 0x3206000c / 10 (data FIFOs) or write 0x3206013c: that starts a transfer to the buck.

F. PMIC 0x1844 through ADI (regmap / your ADI tool): x 3125 uV. At 1536 MHz at least 0x11d (890.6 mV) is expected.

Do not read 0x32880000 (core clocks): the vendor kernel only reaches it through the secure firmware.

## Unproven, by importance
1. cpu6-7 buck: `sprd,hw-channels = <5 0x6002 7 0x6000>` in live.dts is read by NO vendor driver, so the link from DVFS
   to the buck must be a hardware default or set by the bootloader. If not, test 2 fails and cpu6-7 stay at 1228.8 MHz.
   That test is also the first automatic write to the buck. If it wrote a wrong register or cleared the buck's enable bit,
   cpu6-7 would lose power and the tablet would hang until the watchdog restarts it. The bit 7 checks come 1.5 ms after
   each write: they catch a wrong value that the cores survive, they cannot save cores that already lost power.
2. The unwritten PLL entries (group B): the stage 0 log answers it.
3. The set-up drops cpu0-5 from 1536 to 768 MHz and tells the hardware "grade 0" while the real voltage is higher. The
   vendor kernel does the same on every cold boot of this tablet, so it should be fine; not seen by us.
4. Reload and kexec run the set-up on live hardware. The vendor never does that. First reload = with someone present.
5. That PMIC 0x1844 and buck register 0x00 read back what the DVFS hardware wrote. If they do not, the driver refuses to run.
6. Suspend: only the idle-disable bits are restored on resume, as in the vendor driver.
7. PLL icp (loop current) of the unwritten entries is logged but cannot be judged.
