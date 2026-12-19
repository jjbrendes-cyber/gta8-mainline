#!/bin/bash
# Mainline: route-3 speaker drivers (sound/gta8-aw88266.c codec + sound/gta8-ap-i2s.c AP I2S0 DAI/PCM). DRAFT.
# NOT wired into ml-build.sh. To use for a test build (SND=1 already adds i2c3 + the amp reset hog):
#   1. run this script (copies the drivers into the tree, built in when SND_SOC / SND_SOC_SPRD are on)
#   2. ml-build.sh: replace the SND=1 "-d SND_SOC" with
#        -e SND_SOC -e SND_SOC_SPRD -e SPRD_DMA -e DMADEVICES -e SND_AUDIO_GRAPH_CARD2
#   3. ml-make-dts.sh: after the amp-dt-snippet line append sound/sound-dt-snippet.dtsi the same way
#   bootargs (see sound/NOTES.md "Route 3 drafts"): gta8_aw88266.stage_a=1 / allow_start=0 / atten_db=N,
#   gta8_ap_i2s.pad_sel=0 (pad_inf=1 default) once the pad mux is confirmed.
# Undo: cd ~/code/mainline && rm sound/soc/codecs/gta8-aw88266.c sound/soc/sprd/gta8-ap-i2s.c &&
#       sed -i '/gta8-aw88266/d' sound/soc/codecs/Makefile && sed -i '/gta8-ap-i2s/d' sound/soc/sprd/Makefile
set -e
W=/path/to/gta8-mainline/mainline/sound
cd ~/code/mainline
tr -d '\r' < $W/gta8-aw88266.c > sound/soc/codecs/gta8-aw88266.c
tr -d '\r' < $W/gta8-ap-i2s.c > sound/soc/sprd/gta8-ap-i2s.c
grep -q gta8-aw88266 sound/soc/codecs/Makefile || echo 'obj-$(CONFIG_SND_SOC) += gta8-aw88266.o' >> sound/soc/codecs/Makefile
grep -q gta8-ap-i2s sound/soc/sprd/Makefile || echo 'obj-$(CONFIG_SND_SOC_SPRD) += gta8-ap-i2s.o' >> sound/soc/sprd/Makefile
echo SOUND_ADDED
