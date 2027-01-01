#ifndef AVALANCHE_BLUETOOTH_DISCOVERY_H
#define AVALANCHE_BLUETOOTH_DISCOVERY_H
#include "usb.h"

void bluetooth_discovery_reset(bool attached);
bool bluetooth_discovery_request(enum bluetooth_scan_mode mode);
void bluetooth_discovery_event(const uint8_t *event, unsigned size);
void bluetooth_discovery_poll(bool (*send)(uint8_t *command, unsigned size));
unsigned bluetooth_discovery_hid(const uint8_t address[6]);
bool bluetooth_discovery_page(const uint8_t address[6], uint8_t *repetition,
                              uint16_t *offset);

#endif
