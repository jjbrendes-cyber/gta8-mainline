#!/bin/bash
# Mainline tree: add our Tab A8 USB glue (ml-usb/gta8_musb.c) + a small rx hook in the musb gadget core.
# USBHOST=1 also adds the host-side hooks (Unisoc RX DMA for host IN transfers, charger/USB-HOST-STATUS.md):
#   musb_platform_ops.host_rx_start (called in musb_ep_program before REQPKT), .host_rx_abort (musb_cleanup_urb),
#   musb_host_rx_dma_done() (completion from the glue's DMA irq). Without USBHOST the core files carry only the gadget hook.
# Undo: cd ~/code/mainline && git checkout drivers/usb/musb/Makefile drivers/usb/musb/musb_core.h drivers/usb/musb/musb_gadget.c drivers/usb/musb/musb_host.c drivers/usb/musb/musb_host.h && rm drivers/usb/musb/gta8_musb.c
set -e
cd ~/code/mainline
tr -d '\r' < /path/to/gta8-mainline/mainline/ml-usb/gta8_musb.c > drivers/usb/musb/gta8_musb.c
grep -q gta8_musb drivers/usb/musb/Makefile || echo 'obj-$(CONFIG_USB_MUSB_HDRC) += gta8_musb.o' >> drivers/usb/musb/Makefile
# start from pristine core files every time, so switching USBHOST on/off is clean
git checkout -q drivers/usb/musb/musb_core.h drivers/usb/musb/musb_gadget.c drivers/usb/musb/musb_host.c drivers/usb/musb/musb_host.h
USBHOST=${USBHOST:-0} python3 - <<'PY'
import os
def patch(p, a, b):
    s = open(p).read()
    assert s.count(a) == 1, (p, a)
    open(p, 'w').write(s.replace(a, b, 1))
# gadget: rx_start hook at the top of rxstate()
a='\tvoid\t(*write_fifo)(struct musb_hw_ep *hw_ep, u16 len, const u8 *buf);\n'
patch('drivers/usb/musb/musb_core.h', a, a+'\t/* gta8: glue-driven rx (Unisoc DMA); return 0 if it took the request */\n\tint\t(*rx_start)(struct musb *musb, struct musb_ep *musb_ep, struct musb_request *req);\n'
      '\t/* gta8: requests of this rx endpoint are being dropped: stop the glue transfer */\n\tvoid\t(*rx_abort)(struct musb *musb, u8 epnum);\n'
      '\t/* gta8: the same for tx */\n\tint\t(*tx_start)(struct musb *musb, struct musb_ep *musb_ep, struct musb_request *req);\n\tvoid\t(*tx_abort)(struct musb *musb, u8 epnum);\n')
g='drivers/usb/musb/musb_gadget.c'
a='\twhile (!list_empty(&ep->req_list)) {\n\t\treq = list_first_entry(&ep->req_list, struct musb_request, list);\n\t\tmusb_g_giveback(ep, &req->request, status);\n'
patch(g, a, '\tif (!ep->is_in && ep->current_epnum && musb->ops->rx_abort)\n\t\tmusb->ops->rx_abort(musb, ep->current_epnum);\n\tif (ep->is_in && ep->current_epnum && musb->ops->tx_abort)\n\t\tmusb->ops->tx_abort(musb, ep->current_epnum);\n\n'+a)
a='\t\t/* NOTE: by sticking to easily tested hardware/driver states,\n'
patch(g, a, '\t\tif (!musb_ep->is_in && musb_ep->current_epnum && musb->ops->rx_abort)\n\t\t\tmusb->ops->rx_abort(musb, musb_ep->current_epnum);\n\t\tif (musb_ep->is_in && musb_ep->current_epnum && musb->ops->tx_abort)\n\t\t\tmusb->ops->tx_abort(musb, musb_ep->current_epnum);\n'+a)
a='\tfifo_count = musb_ep->packet_sz;\n\n\t/* Check if EP is disabled */\n'
patch('drivers/usb/musb/musb_gadget.c', a, '\tif (musb->ops->rx_start && epnum && musb_ep->desc &&\n\t    !musb->ops->rx_start(musb, musb_ep, req))\n\t\treturn;\n\n'+a)
a='\t/* we shouldn\'t get here while DMA is active ... but we do ... */\n\tif (dma_channel_status(musb_ep->dma) == MUSB_DMA_STATUS_BUSY) {\n\t\tmusb_dbg(musb, "dma pending...");\n'
patch(g, a, '\tif (musb->ops->tx_start && epnum && !musb->ops->tx_start(musb, musb_ep, req))\n\t\treturn;\n\n'+a)
if os.environ.get('USBHOST') == '1':
    p='drivers/usb/musb/musb_core.h'
    patch(p, 'struct musb_platform_ops {\n', 'struct musb_qh;\n\nstruct musb_platform_ops {\n')
    a='\tint\t(*rx_start)(struct musb *musb, struct musb_ep *musb_ep, struct musb_request *req);\n'
    patch(p, a, a+'\t/* gta8: host IN via Unisoc DMA: returns extra RXCSR bits (0 = PIO); abort stops it */\n'
              '\tu16\t(*host_rx_start)(struct musb *musb, struct musb_hw_ep *hw_ep, struct musb_qh *qh,\n'
              '\t\t\t\t struct urb *urb, u32 offset, u32 len);\n'
              '\tvoid\t(*host_rx_abort)(struct musb *musb, u8 epnum);\n')
    p='drivers/usb/musb/musb_host.c'
    patch(p, '\t\tcsr |= MUSB_RXCSR_H_REQPKT;\n\t\tmusb_dbg(musb, "RXCSR%d := %04x", epnum, csr);\n',
             '\t\tif (!dma_channel && epnum && musb->ops->host_rx_start)\n'
             '\t\t\tcsr |= musb->ops->host_rx_start(musb, hw_ep, qh, urb, offset, len);\n\n'
             '\t\tcsr |= MUSB_RXCSR_H_REQPKT;\n\t\tmusb_dbg(musb, "RXCSR%d := %04x", epnum, csr);\n')
    patch(p, '\t/* turn off DMA requests, discard state, stop polling ... */\n\tif (ep->epnum && is_in) {\n',
             '\tif (ep->epnum && is_in && musb->ops->host_rx_abort)\n\t\tmusb->ops->host_rx_abort(musb, ep->epnum);\n\n'
             '\t/* turn off DMA requests, discard state, stop polling ... */\n\tif (ep->epnum && is_in) {\n')
    s=open(p).read()
    s+='''
/* gta8: a glue-driven (Unisoc DMA) host IN transfer finished; called from the glue irq with musb->lock held */
void musb_host_rx_dma_done(struct musb *musb, u8 epnum, u32 actual, int status)
{
	struct musb_hw_ep	*hw_ep = musb->endpoints + epnum;
	struct musb_qh		*qh = hw_ep->in_qh;
	struct urb		*urb = next_urb(qh);
	u16			csr;

	if (!urb)
		return;
	musb_ep_select(musb->mregs, epnum);
	csr = musb_readw(hw_ep->regs, MUSB_RXCSR);
	csr &= ~(MUSB_RXCSR_DMAENAB | MUSB_RXCSR_AUTOCLEAR | MUSB_RXCSR_H_AUTOREQ | MUSB_RXCSR_H_REQPKT);
	musb_writew(hw_ep->regs, MUSB_RXCSR, csr | MUSB_RXCSR_H_WZC_BITS);
	musb_writew(hw_ep->regs, MUSB_RXCSR, (csr & ~MUSB_RXCSR_DMAMODE) | MUSB_RXCSR_H_WZC_BITS);
	urb->actual_length += actual;
	qh->offset += actual;
	if (urb->status == -EINPROGRESS)
		urb->status = status;
	musb_advance_schedule(musb, urb, hw_ep, USB_DIR_IN);
}
EXPORT_SYMBOL_GPL(musb_host_rx_dma_done);
'''
    open(p,'w').write(s)
    p='drivers/usb/musb/musb_host.h'
    patch(p, 'extern void musb_host_finish_resume(struct work_struct *work);\n#else\n',
             'extern void musb_host_finish_resume(struct work_struct *work);\n'
             'extern void musb_host_rx_dma_done(struct musb *musb, u8 epnum, u32 actual, int status);\n#else\n')
    print('USBHOST=1: host rx dma hooks added')
PY
grep -n 'rx_start\|host_rx_abort\|musb_host_rx_dma_done' drivers/usb/musb/musb_core.h drivers/usb/musb/musb_gadget.c drivers/usb/musb/musb_host.c drivers/usb/musb/musb_host.h | cut -c1-120
echo USB_ADDED
