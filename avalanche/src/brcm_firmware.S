.section .radio,"a",@progbits
.balign 64
.global brcm43143_firmware, brcm43143_firmware_end
brcm43143_firmware:
.incbin "vendor/brcmfmac/brcmfmac43143.bin"
brcm43143_firmware_end:

.balign 64
.global brcm43236b_firmware
.global brcm43236b_firmware_end
brcm43236b_firmware:
.incbin "vendor/brcmfmac/brcmfmac43236b.bin"
brcm43236b_firmware_end:

.balign 64
.global brcm43242a_firmware, brcm43242a_firmware_end
brcm43242a_firmware:
.incbin "vendor/brcmfmac/brcmfmac43242a.bin"
brcm43242a_firmware_end:

.balign 64
.global brcm43569_firmware, brcm43569_firmware_end
brcm43569_firmware:
.incbin "vendor/brcmfmac/brcmfmac43569.bin"
brcm43569_firmware_end:

.balign 64
.global brcm4373_firmware, brcm4373_firmware_end
brcm4373_firmware:
.incbin "vendor/brcmfmac/brcmfmac4373.bin"
brcm4373_firmware_end:

.section .note.GNU-stack,"",@progbits
