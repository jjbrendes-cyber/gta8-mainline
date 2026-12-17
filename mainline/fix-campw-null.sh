#!/bin/bash
# kexec fix 4: camsys_pw_domain_r7p0.c sprd_cam_pw_on/off error paths print atomic_read(&pw_info->users_pw)
# when pw_info is NULL (camera power domain never initialised, e.g. after kexec where MM is skipped)
# -> NULL deref in the camera HAL (test 14, 61 s). Guard the print. Real upstream-style bug fix.
# Undo: cd ~/code/kernel-gta8 && git checkout drivers/soc/sprd/domain/camsys_pw_domain_r7p0.c
set -e
cd ~/code/kernel-gta8
F=drivers/soc/sprd/domain/camsys_pw_domain_r7p0.c
grep -q GTA8_CAMPW $F && { echo already; exit 0; }
c=$(grep -c 'atomic_read(&pw_info->users_pw),' $F); echo "sites: $c"
sed -i 's/atomic_read(&pw_info->users_pw),/pw_info ? atomic_read(\&pw_info->users_pw) : -1 \/* GTA8_CAMPW *\/,/' $F
grep -n GTA8_CAMPW $F
