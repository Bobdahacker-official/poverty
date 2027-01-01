#include "bluetooth_hid.h"
#include "bluetooth_l2cap.h"

/* HID Profile 1.1.2, sections 3.3.1-2. A Boot Protocol host can select a
 * peripheral by its inquiry class. Set the protocol before opening the
 * interrupt channel, otherwise report-mode data can be mistaken for keys. */
enum { CONTROL_PSM = 0x11, INTERRUPT_PSM = 0x13, SET_BOOT = 0x70,
       INPUT_REPORT = 0xa1, VIRTUAL_CABLE_UNPLUG = 0x15 };
enum hid_phase { IDLE, WAIT_ACL, CONTROL, HANDSHAKE, RETRY, INTERRUPT, READY, CLOSING };
static struct {
  struct l2cap_channel control, interrupt;
  enum hid_phase phase;
  unsigned devices, retries;
  uint32_t deadline, retry_at;
  uint8_t keys[6], modifiers, buttons;
} hid;

static void release_input(void) {
  if (hid.devices & BT_HID_KEYBOARD) {
    const uint8_t release[8] = {0};
    usb_keyboard_report(hid.keys, &hid.modifiers, release);
  }
  if (hid.buttons) mouse_feed_relative(0, 0, 0);
}
bool bluetooth_hid_close(void) {
  if (hid.phase == IDLE) return false;
  if (hid.phase != CLOSING) {
    release_input();
    hid.phase = CLOSING;
    hid.deadline = clock_ticks() + 200;
  }
  return true;
}
static void peer_closed(void) {
  (void)bluetooth_hid_close();
}
void bluetooth_hid_reset(void) {
  if (hid.phase == IDLE) return;
  if (hid.phase != CLOSING) release_input();
  memset(&hid, 0, sizeof(hid));
  l2cap_reset();
}
static void failed(int error) {
  (void)error;
  bluetooth_hid_reset();
  usb_bluetooth_disconnect();
}
static void hid_data(struct l2cap_channel *channel, const uint8_t *data,
                     unsigned size) {
  if (channel == &hid.control) {
    if (size != 1) return;
    if (data[0] == VIRTUAL_CABLE_UNPLUG) {
      usb_bluetooth_forget();
      (void)bluetooth_hid_close();
    } else if (hid.phase == HANDSHAKE && !(data[0] & 0xf0)) {
      if (!data[0]) {
        hid.phase = INTERRUPT;
        hid.deadline = clock_ticks() + 500;
        if (!l2cap_connect(&hid.interrupt, INTERRUPT_PSM)) failed(-5);
      } else if (data[0] == 1 && hid.retries++ < 3) {
        hid.phase = RETRY;
        hid.retry_at = clock_ticks() + 10;
      } else {
        failed(-95);
      }
    }
    return;
  }
  /* The first report may follow the last Configuration Response in the
   * same USB transfer. l2cap_receive dispatches only configured channels. */
  if (hid.phase == INTERRUPT) hid.phase = READY;
  if (hid.phase != READY || size < 2 || size > 47 || data[0] != INPUT_REPORT)
    return;
  if (data[1] == 1 && (hid.devices & BT_HID_KEYBOARD) && size >= 10) {
    usb_keyboard_report(hid.keys, &hid.modifiers, data + 2);
  } else if (data[1] == 2 && (hid.devices & BT_HID_MOUSE) && size >= 5) {
    hid.buttons = data[2] & 7;
    mouse_feed_relative((int8_t)data[3], -(int8_t)data[4], hid.buttons);
  }
}
static const struct l2cap_profile hid_profile = {
  &hid.control, &hid.interrupt, hid_data, failed, peer_closed
};
void bluetooth_hid_start(unsigned devices) {
  devices &= BT_HID_KEYBOARD | BT_HID_MOUSE;
  if (!devices || hid.phase != IDLE || !l2cap_bind(&hid_profile)) return;
  hid.devices = devices;
  hid.phase = WAIT_ACL;
  hid.deadline = clock_ticks() + 500;
}
void bluetooth_hid_poll(void) {
  if (hid.phase == IDLE) return;
  uint32_t now = clock_ticks();
  if (hid.phase != READY && (int32_t)(now - hid.deadline) >= 0) {
    failed(-110);
    return;
  }
  if (!usb_bluetooth_acl_capacity()) {
    if (hid.phase != WAIT_ACL) failed(-19);
    return;
  }
  if (hid.phase == CLOSING) {
    /* HID Profile 3.1.2.2.3 and Appendix A.4. Drain any peer disconnect
     * response first, then close Interrupt before Control, then ACL. */
    if (l2cap_busy()) return;
    if (hid.interrupt.remote) l2cap_close(&hid.interrupt);
    else if (hid.control.remote) l2cap_close(&hid.control);
    else {
      bluetooth_hid_reset();
      usb_bluetooth_disconnect();
    }
  } else if (hid.phase == WAIT_ACL) {
    hid.phase = CONTROL;
    hid.deadline = now + 500;
    if (!l2cap_connect(&hid.control, CONTROL_PSM)) failed(-5);
  } else if ((hid.phase == CONTROL && l2cap_ready(&hid.control)) ||
             (hid.phase == RETRY && (int32_t)(now - hid.retry_at) >= 0)) {
    const uint8_t command = SET_BOOT;
    hid.phase = HANDSHAKE;
    hid.deadline = now + 200;
    if (!l2cap_send(hid.control.remote, &command, 1)) failed(-5);
  } else if (hid.phase == INTERRUPT && l2cap_ready(&hid.interrupt)) {
    hid.phase = READY;
  }
}
