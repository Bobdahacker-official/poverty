#ifndef AVALANCHE_BLUETOOTH_USB_H
#define AVALANCHE_BLUETOOTH_USB_H
#include "system.h"

struct bluetooth_usb_config {
  uint16_t vendor, product;
  uint8_t configuration, interface, request_type;
  uint8_t interrupt, input, output, interval;
  uint16_t interrupt_packet, interrupt_transfer, input_packet, output_packet;
};
bool bluetooth_usb_parse(const uint8_t *descriptor, unsigned size,
                         unsigned device_class, unsigned device_subclass,
                         unsigned device_protocol, unsigned vendor,
                         unsigned product, struct bluetooth_usb_config *config);

typedef bool (*bluetooth_hci_exchange)(uint16_t opcode, const uint8_t *parameters,
                                       unsigned size, uint8_t *reply, unsigned reply_size);
bool bluetooth_usb_initialize(bluetooth_hci_exchange exchange);

#endif
