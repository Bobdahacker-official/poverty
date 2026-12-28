# Broadcom BCM43236B USB Wi-Fi

The USB boot protocol, BCDC framing, and FullMAC station commands follow the
[Linux v6.12 brcmfmac driver](https://github.com/torvalds/linux/tree/v6.12/drivers/net/wireless/broadcom/brcm80211/brcmfmac).
The relevant ISC-licensed files are `usb.c`, `bcdc.c`, `cfg80211.c`,
`fweh.h`, `fwil.h`, and `fwil_types.h`. The USB ID definitions are in
[`brcm_hw_ids.h`](https://github.com/torvalds/linux/blob/v6.12/drivers/net/wireless/broadcom/brcm80211/include/brcm_hw_ids.h).

The BCM43236B station sends passphrases and hexadecimal keys in the
[Linux v4.14 `brcmf_wsec_pmk_le` layout](https://github.com/torvalds/linux/blob/v4.14/drivers/net/wireless/broadcom/brcm80211/brcmfmac/fwil_types.h).
The firmware carries out WPA2 authentication and encryption.

`brcmfmac43236b.bin` is the complete, unmodified Broadcom TRX image from
[linux-firmware commit `6569e83`](https://gitlab.com/kernel-firmware/linux-firmware/-/blob/6569e83cfaab540272bc7ae4a28957a00e9f8d1a/brcm/brcmfmac43236b.bin).
Its separate redistribution terms are in `LICENSE.firmware`. The driver
loads it only on the BCM43235, BCM43236, and BCM43238 revision 3 chips for
which the upstream USB driver selects that image. The image SHA-256 is
`2138a2edca76a1f808250fd89381b30529938e04b2a9befa138afda71a9c96e4`.
