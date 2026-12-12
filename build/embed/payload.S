	.section .rodata.embedded_payload, "a"
	.balign 16
	.global _binary_embedded_payload_start
_binary_embedded_payload_start:
	.incbin "build/embed/payload.img"
	.global _binary_embedded_payload_end
_binary_embedded_payload_end:
	.balign 16
