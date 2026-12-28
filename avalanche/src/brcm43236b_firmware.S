.section .rodata
.balign 64
.global brcm43236b_firmware
.global brcm43236b_firmware_end
brcm43236b_firmware:
.incbin "vendor/brcmfmac/brcmfmac43236b.bin"
brcm43236b_firmware_end:
.section .note.GNU-stack,"",@progbits
