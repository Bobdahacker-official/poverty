.section .radio,"a",@progbits
.macro firmware name
.balign 4
.global \name\()_start, \name\()_end
\name\()_start:
.incbin "vendor/rtl_bt/\name\().bin"
\name\()_end:
.endm

firmware rtl8723a_fw
firmware rtl8723b_fw
firmware rtl8723d_fw
firmware rtl8761a_fw
firmware rtl8761bu_fw
firmware rtl8821a_fw
firmware rtl8821c_fw
firmware rtl8822b_fw
firmware rtl8822cu_fw
firmware rtl8851bu_fw
firmware rtl8852au_fw
firmware rtl8852bu_fw
firmware rtl8852cu_fw_v2
firmware rtl8852btu_fw
firmware rtl8922au_fw
firmware rtl8761bu_config
firmware rtl8821c_config
firmware rtl8822b_config
firmware rtl8922au_config

.section .note.GNU-stack,"",@progbits
