.section .radio,"a",@progbits
.macro firmware name
.balign 4
.global \name\()_start, \name\()_end
\name\()_start:
.incbin "vendor/mtk_bt/\name\().bin"
\name\()_end:
.endm

firmware BT_RAM_CODE_MT7902_1_1_hdr
firmware BT_RAM_CODE_MT7922_1_1_hdr
firmware BT_RAM_CODE_MT7925_1_1_hdr
firmware BT_RAM_CODE_MT7961_1_2_hdr
firmware BT_RAM_CODE_MT7961_1a_2_hdr

.section .note.GNU-stack,"",@progbits
