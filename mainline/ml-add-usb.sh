#!/bin/bash
# Mainline tree: add our Tab A8 USB glue (ml-usb/gta8_musb.c) + a small rx hook in the musb gadget core.
# Undo: cd ~/code/mainline && git checkout drivers/usb/musb/Makefile drivers/usb/musb/musb_core.h drivers/usb/musb/musb_gadget.c && rm drivers/usb/musb/gta8_musb.c
set -e
cd ~/code/mainline
tr -d '\r' < /path/to/gta8-mainline/mainline/ml-usb/gta8_musb.c > drivers/usb/musb/gta8_musb.c
grep -q gta8_musb drivers/usb/musb/Makefile || echo 'obj-$(CONFIG_USB_MUSB_HDRC) += gta8_musb.o' >> drivers/usb/musb/Makefile
python3 - <<'PY'
import re
p='drivers/usb/musb/musb_core.h'; s=open(p).read()
if 'rx_start' not in s:
    a='\tvoid\t(*write_fifo)(struct musb_hw_ep *hw_ep, u16 len, const u8 *buf);\n'
    assert a in s
    s=s.replace(a, a+'\t/* gta8: glue-driven rx (Unisoc DMA); return 0 if it took the request */\n\tint\t(*rx_start)(struct musb *musb, struct musb_ep *musb_ep, struct musb_request *req);\n',1)
    open(p,'w').write(s)
p='drivers/usb/musb/musb_gadget.c'; s=open(p).read()
if 'ops->rx_start' not in s:
    a='\tfifo_count = musb_ep->packet_sz;\n\n\t/* Check if EP is disabled */\n'
    assert a in s
    s=s.replace(a,'\tif (musb->ops->rx_start && epnum && musb_ep->desc &&\n\t    !musb->ops->rx_start(musb, musb_ep, req))\n\t\treturn;\n\n'+a,1)
    open(p,'w').write(s)
PY
grep -n 'rx_start' drivers/usb/musb/musb_core.h drivers/usb/musb/musb_gadget.c
echo USB_ADDED
