#!/bin/bash
# TEMPORARY instrumentation (kexec test 5): bracket each step of sprd_spi_probe with a print +
# dsb(sy)/isb() so a pending SError surfaces right after the step that caused it.
# Undo: cd ~/code/kernel-gta8 && git checkout drivers/spi/spi-sprd.c
set -e
cd ~/code/kernel-gta8
F=drivers/spi/spi-sprd.c
grep -q GTA8_DBG $F && { echo already instrumented; exit 0; }
python3 - "$F" <<'PY'
import sys,re
p=sys.argv[1]; s=open(p).read()
s=s.replace('#include <linux/spi/spi.h>\n','#include <linux/spi/spi.h>\n#include <asm/barrier.h>\n/* GTA8_DBG */\n#define GTA8_STEP(n) do { dsb(sy); isb(); dev_info(&pdev->dev, "gta8-dbg: after %s\\n", n); } while (0)\n',1)
start=s.index('static int sprd_spi_probe(struct platform_device *pdev)')
end=s.index('\nstatic int sprd_spi_remove', start)
body=s[start:end]
for call in ['ret = sprd_spi_clk_init(pdev, ss);','ret = sprd_spi_irq_init(pdev, ss);','ret = sprd_spi_dma_init(pdev, ss);',
             'ret = clk_prepare_enable(ss->clk);','ret = pm_runtime_get_sync(&pdev->dev);','ret = devm_spi_register_controller(&pdev->dev, sctlr);']:
    assert body.count(call)==1, call
    name=call.split('=')[1].split('(')[0].strip()
    body=body.replace(call, call+'\n\tGTA8_STEP("'+name+'");',1)
body=body.replace('\tpm_runtime_put_autosuspend(&pdev->dev);\n','\tpm_runtime_put_autosuspend(&pdev->dev);\n\tGTA8_STEP("probe end");\n',1)
s=s[:start]+body+s[end:]
open(p,'w').write(s)
PY
grep -c GTA8_STEP $F
