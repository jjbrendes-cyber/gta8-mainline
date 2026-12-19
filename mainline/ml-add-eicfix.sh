#!/bin/bash
# WSL: mainline gpio-pmic-eic-sprd calls handle_nested_irq() for every pending PMIC EIC line, even when nothing
# mapped that line (irq_find_mapping() = 0) -> NULL deref in handle_nested_irq, the PMIC irq thread dies (test 90:
# a charger/VBUS line fired when the hub's power changed). Skip unmapped lines. Idempotent; undo:
# git -C ~/code/mainline checkout drivers/gpio/gpio-pmic-eic-sprd.c
F=~/code/mainline/drivers/gpio/gpio-pmic-eic-sprd.c
grep -q 'gta8: skip unmapped' $F || sed -i 's/^\(\t\t\)handle_nested_irq(girq);/\1if (girq)\t\/* gta8: skip unmapped lines *\/\n\1\thandle_nested_irq(girq);/' $F
grep -c 'gta8: skip unmapped' $F && echo EICFIX_ADDED
