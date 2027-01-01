#ifndef AVALANCHE_BRCM_USB_H
#define AVALANCHE_BRCM_USB_H

#include "system.h"

struct brcm_usb_config {
  unsigned configuration, interface, input, output, input_packet, output_packet;
};

bool brcm_usb_match(unsigned vendor, unsigned product);
bool brcm_usb_parse(const uint8_t *, unsigned, struct brcm_usb_config *);
bool brcm_usb_attached(void);
void brcm_usb_attach(unsigned slot, unsigned vendor, unsigned product,
                     const struct brcm_usb_config *);
void brcm_usb_detach(unsigned slot);
int brcm_usb_start(void);
uint32_t brcm_usb_chip(void);
const char *brcm_usb_model(void);
int brcm_usb_dcmd(uint32_t command, bool set, void *payload, unsigned length);
bool brcm_usb_mac(uint8_t [6]);
bool brcm_usb_send(const void *, unsigned);
void brcm_usb_poll(void (*receive)(const uint8_t *, uint32_t));

#endif
