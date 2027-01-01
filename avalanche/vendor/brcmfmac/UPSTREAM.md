# Broadcom and Cypress FullMAC USB Wi-Fi

The USB boot protocol, BCDC framing, and FullMAC station commands follow the
[Linux v6.12 brcmfmac driver](https://github.com/torvalds/linux/tree/v6.12/drivers/net/wireless/broadcom/brcm80211/brcmfmac).
The relevant ISC-licensed files are `usb.c`, `bcdc.c`, `cfg80211.c`,
`fweh.h`, `fwil.h`, and `fwil_types.h`. The USB ID definitions are in
[`brcm_hw_ids.h`](https://github.com/torvalds/linux/blob/v6.12/drivers/net/wireless/broadcom/brcm80211/include/brcm_hw_ids.h).

The BCM43236B family uses the
[Linux v4.14 `brcmf_wsec_pmk_le` layout](https://github.com/torvalds/linux/blob/v4.14/drivers/net/wireless/broadcom/brcm80211/brcmfmac/fwil_types.h).
Other families first try a raw 32-byte PMK in the v6.12 layout. Passphrases
are converted to PMKs with PBKDF2-HMAC-SHA1 using BearSSL, the access point
SSID and 4096 iterations. The firmware handles the WPA2 handshake and CCMP.

## Firmware

The TRX files come from
[linux-firmware commit `6569e83`](https://gitlab.com/kernel-firmware/linux-firmware/-/tree/6569e83cfaab540272bc7ae4a28957a00e9f8d1a/brcm).
Each file is bundled unmodified. The driver checks the boot ROM chip ID
and revision before transferring a file and checks the runtime identity
before accepting network traffic.

| File | Chip selection | Redistribution terms |
| --- | --- | --- |
| `brcmfmac43143.bin` | BCM43143 | [Broadcom](LICENSE.firmware) |
| `brcmfmac43236b.bin` | BCM43235, BCM43236, BCM43238 revision 3 | [Broadcom](LICENSE.firmware) |
| `brcmfmac43242a.bin` | BCM43242 | [Broadcom](LICENSE.firmware) |
| `brcmfmac43569.bin` | BCM43566, BCM43569 | [Broadcom](LICENSE.firmware) |
| `brcmfmac4373.bin` | CYW4373 | [Cypress](LICENSE.cypress) |

Run `sha256sum -c SHA256SUMS` in this directory to check the images against
the pinned copies.
