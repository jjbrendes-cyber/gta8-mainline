# Changes needed in existing files (NOT applied)
Apply from `scripts\mainline` with `patch -p1 < typec-pd/patches/<file>` (made against the files of Dec 22, 05:39).

**1. `patches/0001-gta8_musb-pd-roles.patch` -> ml-usb/gta8_musb.c.** Needed for charge + host (stage 3 on). Needs a new image.
- exports `gta8_usb_pd_update()`; the module finds it with `symbol_get()`, so it also loads on an image without the patch.
- `parameters/typec_state` answers 5 or 2 from the PD *data* role while PD is attached, so usb-auto.sh needs no new rule.
  Our own boost keeps using the raw hardware state.
- host by PD: starts the MUSB host session once without our boost (`gta8_role_cycle_run("power delivery")`), and the
  existing retry also works then.
- `gta8_pd.src=1`: gta8_musb hands the boost over (switches its own off first) and stops touching it.
- without the module every new flag is false: behaviour as today.

**2. `patches/0002-charger-pd-input-limit.patch` -> charger/ml-add-charger.sh.** Needed before a long charge from a weak hub.
- exports `gta8_sgm_pd_limit(mA)`: lowers REG00 IINDPM to what the hub promised, never above the value found at start.
- off unless `sgm41542_charger.gta8_ilim=1`. This is a charger register write, so it needs its own yes.

**3. `patches/0003-usb-auto-pd.patch` -> distro/rootfs/etc/distro/usb-auto.sh.** Needed for hubs that do not swap by themselves.
- charging, data role "device", no computer has configured us for 6 s: write `host` once to `/sys/class/typec/port0/data_role`.
- hub to laptop only after 3 s, so pulling the hub's charger does not rebind USB twice.
- does nothing unless gta8_pd is loaded or built in (then the 3 s wait also applies with mode 0 to 2).

**ml-build.sh**: only if it is to be built in, see CONFIG.txt. `usb-mode`, ml-make-dts.sh: no change.
