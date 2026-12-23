/* gta8 LK boot stub (Dec 21 2026). Samsung LK always starts the kernel at 0x80080000 and hands over the
 * STOCK dtb merged with the stock dtbo. Mainline (text_offset 0) wants a 2 MiB aligned address and OUR dtb.
 * So: stock-style Image header, move the payload up to the next 2 MiB boundary, x0 = the dtb embedded here.
 * Runs with the MMU and D-cache off (arm64 boot protocol). Idea of moving the kernel: encipherdev/linux-7.1-ums512.
 * Layout: [header+code 4K][our dtb ... up to 64K][payload = Image]; sizes are patched by make-flash-boot2.py. */
	.text
	.globl	_start
_start:
	b	code
	.word	0
	.quad	0x80000			// text_offset, like the stock kernel
	.quad	0			// image_size (patched)
	.quad	0x0a			// LE, 4K pages, any physical address
	.quad	0, 0, 0
	.ascii	"ARMd"
	.word	0
code:
	adrp	x9, _start
	add	x9, x9, #:lo12:_start	// x9 = where LK put us
	add	x20, x9, #0x1000	// x20 = our dtb
	add	x21, x9, #0x10000	// x21 = payload start
	ldr	x10, payload_size	// file bytes, multiple of 64
	ldr	x22, kernel_mem		// bytes the kernel uses incl. bss
	mov	x16, #0x1fffff
	add	x11, x9, x16
	bic	x11, x11, x16		// x11 = dst, next 2 MiB boundary (> stub + dtb)
	add	x12, x21, x10		// src end
	add	x13, x11, x10		// dst end
	/* write back + drop any stale cache lines over everything we read or write */
	mov	x0, x9
	add	x1, x11, x22
	bl	clean
1:	ldp	x14, x15, [x12, #-16]!	// backwards: dst is above src and overlaps
	ldp	x16, x17, [x12, #-16]!
	stp	x14, x15, [x13, #-16]!
	stp	x16, x17, [x13, #-16]!
	cmp	x12, x21
	b.hi	1b
	dsb	sy
	mov	x0, x11
	add	x1, x11, x22
	bl	clean
	ic	iallu
	dsb	sy
	isb
	mov	x0, x20			// our dtb
	mov	x1, xzr
	mov	x2, xzr
	mov	x3, xzr
	br	x11
clean:	/* dc civac over [x0, x1), smallest line size from CTR_EL0 */
	mrs	x3, ctr_el0
	ubfx	x3, x3, #16, #4
	mov	x4, #4
	lsl	x4, x4, x3
	sub	x5, x4, #1
	bic	x0, x0, x5
2:	dc	civac, x0
	add	x0, x0, x4
	cmp	x0, x1
	b.lo	2b
	dsb	sy
	ret
	.balign	8
	.globl	payload_size, kernel_mem
payload_size:	.quad 0
kernel_mem:	.quad 0
