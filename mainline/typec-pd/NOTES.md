# USB-C Power Delivery (SC2730) for the Tab A8: charge through a hub and stay USB host

State Dec 22: COMPILE-CHECKED ONLY. Never loaded on the tablet. Markers: [src] = read in Samsung's 4.14 driver or in
mainline tcpm; [inf] = concluded, not tested; [?] = open question that only a live test answers.

## How it works
- `gta8-pd.c` is a `tcpc_dev` for the mainline tcpm. PMIC blocks: Type-C 0x380 (attach, toggle, orientation, done by the
  hardware) and PD 0xe00 (packets, CRC, GoodCRC, retries). tcpm does the protocol. [src]
- PMIC irq 9 = PD. The Type-C state and VBUS_OK (0x3e0 bit 8) are polled every 30 to 100 ms. [src for the bits]
- `mode` is read when the driver binds (default 1 as module, 0 built in):
  0 off. 1 log: register READS only. 2 listen: PD clock and receiver on, but no GoodCRC, so the charger sees "no PD here".
  3 run.
- `src` (default 0): 0 = we are only ever the power sink; gta8_musb keeps the 5 V boost. 1 = also source and PR_Swap; this
  driver owns the boost. src=1 is refused on an image without patch 0001.
- `rev=2` forces PD 2.0. `sink_ma` = most current asked for (default 2000). Only 5 V can ever be asked for.
- rmmod puts back every register bit it changed.

## Which messages give sink + host
A. Charger already in the hub when it is plugged in, src=0 is enough. The hub shows Rp, so the block goes to state 2:
   Source_Cap (hub) -> Request -> Accept -> PS_RDY: we charge, still USB device
   -> DR_Swap (from the hub, or from us through usb-auto.sh) -> Accept: **sink + host**. The boost is never on.
B. Hub first, charger plugged into it later, needs src=1. State 5, we are source + host, boost on:
   PR_Swap (hub) -> Accept -> our boost off -> PS_RDY (us) -> PS_RDY (hub) -> Source_Cap/Request/Accept/PS_RDY:
   **sink**, and a power swap does not change the data role, so still **host**.
   With src=0 the hub's request cannot be accepted: it stays as today (hub on our power) until it is replugged -> case A.
C. Charger pulled out while in use: the 5 V disappears. Fast role swap is not supported, so keyboard and mouse drop out,
   the hub shows Rd, state 5, boost on, they come back. Expect 1 to 3 s [inf]. A hub may also ask for PR_Swap first (src=1).
D. Plain charger: contract, no data. usb-auto.sh asks once for DR_Swap, the charger rejects it.
E. Laptop: sets us up as USB device within 6 s, so usb-auto.sh never asks.
A hub that offers no PD to the device side cannot do any of this: then sink + host is not possible with it.

## Risks
| Risk | Prevention |
|---|---|
| our 5 V against outside 5 V | src=0: this driver has no boost code path at all. src=1: boost only in state 5 or in a swap, and only after VBUS_OK is gone (300 ms, else abort); "my 5 V is off" (PS_RDY) is not sent while it is on; poll turns it off in state 2 at once, in other wrong states after 3 polls. The charger chip's own refusal, 1 s guard and 40 s watchdog stay |
| two drivers switching the boost | src=1 needs patch 0001, which takes it away from gta8_musb first |
| more than 5 V | the only sink PDO is 5 V |
| hub promises less than the chip draws (up to its 2.4 A) | patch 0002 (off by default). Until then: strong charger (30 W or more), short tests |
| PD hard reset: port power drops for a moment | listen mode never answers. In run mode it can happen with a laptop too: USB link drops, returns [inf]. First run tests on battery above 50 % |
| wrong .ko for the image | no MODVERSIONS: the kernel checks only the version string. Rebuild with build-ko.sh after EVERY image |
| crash in the module | use insmod by hand, never autoload before stage 4 passes; a reboot is then clean |
| restart or kexec with PD active | shutdown hook: answers stop, boost off, registers back |

Open questions [?]: does VBUS_OK also show our own boost (needed for src=1, stage 0 answers it); does STATUS change in a
power swap (both cases handled); does MUSB host work with the hub's power (VBUS valid is forced, should); unit of the
receive byte count (only matters for two packets in one irq); is the vendor's swap handling (TRY bits, SW_CFG) enough.

## Live test plan (each stage needs the one before; the laptop cable NEVER goes into the hub)
**Stage 0, log only, no flash if the image has MODULES + TYPEC_TCPM.** `insmod gta8-pd.ko` (mode=1), `dmesg -w | grep gta8-pd`.
  Plug one after another: nothing, laptop, charger, hub alone, hub with charger. Then `rmmod gta8_pd`.
  Look for: state 2/5, cc1/cc2, rp, vbus. Hub alone with boost on: is `vbus 1`? If it stays 0, do NOT use src=1.
  Hub with charger in: is it really state 2?
**Stage 1, listen.** `insmod gta8-pd.ko mode=2`, plain PD charger first, then hub + charger. Pass: "calibration" line, then
  "RX Source_Cap" with plausible offers. Hub: note [can swap power] / [can swap data]. Garbage or nothing = calibration/clock.
**Stage 2, negotiate as sink, plain PD charger.** `mode=3`. Pass: "the port gives ... mA at 5000 mV", stable 10 minutes, no
  hard resets, still charging, clean rmmod. Then the laptop: USB link must stay.
**Stage 3, hub with charger (case A).** Image with patch 0001 (0003 for automatic). Pass: "ROLE: attached, power SINK, data
  HOST", keyboard works, battery current positive. Without 0003: `echo host > /sys/class/typec/port0/data_role`.
  Pull the charger (case C), plug the hub again. 10 times each.
**Stage 4, power swap (case B).** Only if stage 0 showed vbus 1 with our boost. `mode=3 src=1`, hub alone first (keyboard
  works as today), then the charger into the hub. Pass: "power swap to SINK ends: new contract", keyboard never drops.
**Stage 5.** patch 0002 with gta8_ilim=1, then autoload, long run.
Stop at any stage: `rmmod gta8_pd`, or restart.
tcpm's own log: `cat /sys/kernel/debug/usb/tcpm-gta8-pd*`.

## Files
gta8-pd.c driver; build-ko.sh builds the .ko in a private copy (~/code/mainline-pd, output ~/code/mainline-pd-out);
ml-add-pd.sh adds it to a kernel tree; CONFIG.txt, dt-snippet.dtsi (no node needed), CHANGES.md + patches/ (not applied).

## Compile check (Dec 22, private copy, gcc 13.3, W=1)
- gta8-pd.ko against the ml-build.sh kernel copied at about 05:44 ("7.3.9+", TYPEC/TCPM/ROLE_SWITCH=y): no warnings, no missing symbols.
- built in (obj-y) together with patches 0001 + 0002: whole vmlinux links. Patch 0003: `sh -n` only.
- calibration formula compared with the vendor table for all 128 efuse values: equal.
