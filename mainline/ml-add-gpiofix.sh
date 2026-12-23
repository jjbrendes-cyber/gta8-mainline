#!/bin/bash
# WSL: mainline gpio-sprd never resets the controller's interrupt state at probe. Its default flow handler
# is handle_bad_irq (no ack), so any line left enabled (IE=1) by whoever ran before - the previous kernel
# on a kexec, or the bootloader - with its condition active re-fires forever as soon as the chained
# parent irq is installed. Test 136 (Dec 20, mainline->mainline kexec): kernel 2 stuck in sprd_gpio_probe
# -> irq_set_chained_handler_and_data, CPU0 soft lockup 126-260 s, AP watchdog reset.
# Fix (root cause, harmless on any boot): before registering, mask every line (IE=0) and clear latched
# edges (IC), per bank. Lines are re-enabled by their users through irq_unmask as usual.
# Idempotent; undo: git -C ~/code/mainline checkout drivers/gpio/gpio-sprd.c
F=~/code/mainline/drivers/gpio/gpio-sprd.c
if ! grep -q 'gta8: quiesce' $F; then
python3 - "$F" <<'EOF'
import sys
p = sys.argv[1]; s = open(p).read()
old = "\traw_spin_lock_init(&sprd_gpio->lock);\n"
new = old + """
	/* gta8: quiesce all GPIO interrupts left on by the previous kernel / bootloader (test 136) */
	{
		u32 b;

		for (b = 0; b < SPRD_GPIO_NR / SPRD_GPIO_BANK_NR; b++) {
			void __iomem *bb = sprd_gpio->base + SPRD_GPIO_BANK_SIZE * b;
			u32 ie = readl_relaxed(bb + SPRD_GPIO_IE) & SPRD_GPIO_BANK_MASK;

			if (ie)
				dev_info(&pdev->dev, "gta8: bank %u had irqs enabled 0x%04x (mis 0x%04x) - masked\\n",
					 b, ie, readl_relaxed(bb + SPRD_GPIO_MIS) & SPRD_GPIO_BANK_MASK);
			writel_relaxed(0, bb + SPRD_GPIO_IE);
			writel_relaxed(SPRD_GPIO_BANK_MASK, bb + SPRD_GPIO_IC);
		}
	}
"""
assert s.count(old) == 1
open(p, 'w').write(s.replace(old, new))
EOF
fi
grep -c 'gta8: quiesce' $F && echo GPIOFIX_ADDED
