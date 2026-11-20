! CMOS defaults. The ROM is read from the disc at boot and is never committed.
	.section .rodata
	.balign 4
	.global _cmos_image
_cmos_image:
#ifdef MACH_RPC
	.incbin "assets/cmos37.bin"
#else
	.incbin "assets/cmos.bin"
#endif
