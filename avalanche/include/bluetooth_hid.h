#ifndef AVALANCHE_BLUETOOTH_HID_H
#define AVALANCHE_BLUETOOTH_HID_H
#include "usb.h"

/* Peripheral minor device class bits, Bluetooth Assigned Numbers. */
enum { BT_HID_KEYBOARD = 0x40, BT_HID_MOUSE = 0x80 };
void bluetooth_hid_start(unsigned devices);
bool bluetooth_hid_close(void);
void bluetooth_hid_reset(void);
void bluetooth_hid_poll(void);
void usb_bluetooth_forget(void);

#endif
