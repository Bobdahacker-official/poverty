#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "bluetooth_hid.h"
#include "bluetooth_l2cap.h"

static uint32_t ticks;
static unsigned capacity, disconnects, forgotten, sent, size_sent;
static int credit = 1;
static uint8_t tx[1024], key_report[8], buttons;
static unsigned mouse_events, keyboard_events;
static int move_x, move_y;

/* Single 16 kHz, 4-block, 4-band mono SBC frame for the AVDTP packetizer. */
static const uint8_t sbc[] = {0x9c, 0, 2, 0, 0, 0, 0};
int fs_size(const char *path) {
  assert(!strcmp(path, "sample.sbc"));
  return sizeof(sbc);
}
int fs_read_at(const char *path, uint64_t offset, void *dst, uint32_t size) {
  assert(!strcmp(path, "sample.sbc") && !offset && size <= sizeof(sbc));
  memcpy(dst, sbc, size);
  return size;
}
uint32_t clock_ticks(void) { return ticks; }
unsigned usb_bluetooth_acl_capacity(void) { return capacity; }
int usb_bluetooth_acl_send(const void *data, unsigned size) {
  assert(size <= capacity && size <= sizeof(tx));
  if (credit <= 0) return credit;
  memcpy(tx, data, size);
  size_sent = size;
  sent++;
  return size;
}
void usb_bluetooth_disconnect(void) { disconnects++; }
void usb_bluetooth_forget(void) { forgotten++; }
void mouse_feed_relative(int x, int y, uint8_t mask) {
  mouse_events++;
  move_x = x;
  move_y = y;
  buttons = mask;
}
void usb_keyboard_report(uint8_t keys[6], uint8_t *modifiers, const uint8_t *data) {
  assert(!memcmp(keys, key_report + 2, 6) && *modifiers == key_report[0]);
  keyboard_events++;
  memcpy(key_report, data, sizeof(key_report));
  memcpy(keys, data + 2, 6);
  *modifiers = data[0];
}
static unsigned word(const uint8_t *p) { return p[0] | (p[1] << 8); }
static void poll(void) {
  bluetooth_audio_poll();
  bluetooth_hid_poll();
  l2cap_poll();
}
static void expect(unsigned cid, unsigned code, unsigned size) {
  unsigned previous = sent;
  poll();
  assert(sent == previous + 1 && size_sent == size + 4);
  assert(word(tx) == size && word(tx + 2) == cid && tx[4] == code);
}
static void acl(unsigned cid, const uint8_t *data, unsigned length, unsigned split) {
  uint8_t packet[80] = {0x20, 0x20, 4 + split, 0, length, 0, cid, cid >> 8};
  assert(split <= length && length <= sizeof(packet) - 8);
  memcpy(packet + 8, data, split);
  l2cap_receive(packet, 8 + split);
  if (split == length) return;
  packet[1] = 0x10;
  packet[2] = length - split;
  memcpy(packet + 4, data + split, length - split);
  l2cap_receive(packet, 4 + length - split);
}
#define INPUT(cid, ...) do { \
  const uint8_t data[] = { __VA_ARGS__ }; \
  acl(cid, data, sizeof(data), sizeof(data)); \
} while (0)

static unsigned open_channel(unsigned psm, unsigned remote) {
  expect(1, 2, 8);
  unsigned id = tx[5], local = word(tx + 10);
  assert(id && local >= 0x40 && word(tx + 6) == 4 && word(tx + 8) == psm);
  INPUT(1, 3, id, 8, 0, 0, 0, local, local >> 8, 1, 0, 1, 0);
  assert(!l2cap_busy());
  INPUT(1, 3, id, 8, 0, remote, remote >> 8, local, local >> 8, 0, 0, 0, 0);
  expect(1, 4, 12);
  assert(word(tx + 8) == remote && tx[12] == 1 && word(tx + 14) == L2CAP_MTU);
  id = tx[5];
  INPUT(1, 5, id, 6, 0, local, local >> 8, 0, 0, 0, 0);
  unsigned count = keyboard_events + mouse_events;
  INPUT(local, 0xa1, 2, 7, 4, 5);
  assert(count == keyboard_events + mouse_events && !l2cap_busy());
  INPUT(1, 4, 30, 7, 0, local, local >> 8, 0, 0, 1, 2, 3);
  expect(1, 5, 10);
  assert(word(tx + 12) == 2);
  INPUT(1, 4, 31, 8, 0, local, local >> 8, 0, 0, 1, 2, 48, 0);
  expect(1, 5, 10);
  assert(tx[5] == 31 && word(tx + 8) == remote && !word(tx + 12));
  return local;
}
static void audio_after_hid(void) {
  credit = 1;
  assert(bluetooth_audio_start("sample.sbc") == 0);
  unsigned signal = open_channel(0x19, 0x301);
  expect(0x301, 0x10, 2);
  assert(tx[5] == 1);
  INPUT(signal, 0x12, 1, 4, 8);
  expect(0x301, 0x20, 3);
  assert(tx[5] == 2);
  INPUT(signal, 0x22, 2, 1, 0, 7, 6, 0, 0, 0x88, 0x89, 2, 2);
  expect(0x301, 0x30, 14);
  assert(tx[5] == 3);
  INPUT(signal, 0x32, 3);
  expect(0x301, 0x40, 3);
  assert(tx[5] == 6);
  INPUT(signal, 0x42, 6);
  unsigned media = open_channel(0x19, 0x302);
  assert(media != signal);
  expect(0x301, 0x50, 3);
  assert(tx[5] == 7);
  INPUT(signal, 0x52, 7);
  expect(0x302, 0x80, 13 + sizeof(sbc));
  assert(tx[16] == 1 && !memcmp(tx + 17, sbc, sizeof(sbc)));
  assert(bluetooth_audio_bytes() == sizeof(sbc));
  expect(0x301, 0x60, 3);
  assert(tx[5] == 8);
  INPUT(signal, 0x62, 8);
  expect(1, 6, 8);
  assert(word(tx + 8) == 0x302 && word(tx + 10) == media);
  expect(1, 6, 8);
  assert(word(tx + 8) == 0x301 && word(tx + 10) == signal);
  assert(bluetooth_audio_status() == 0 && !l2cap_busy());
  l2cap_reset();
  puts("PASS shared L2CAP A2DP discovery, SBC media and close after HID");
}
int main(void) {
  ticks = UINT32_MAX - 12;
  bluetooth_hid_start(0);
  poll();
  assert(!sent);
  bluetooth_hid_start(BT_HID_KEYBOARD | BT_HID_MOUSE);
  poll();
  assert(!sent);
  capacity = 1021;
  assert(bluetooth_audio_start("sample.sbc") == -16);
  credit = 0;
  poll();
  assert(!sent && l2cap_busy());
  credit = 1;
  unsigned control = open_channel(0x11, 0x100);
  expect(0x100, 0x70, 1);
  INPUT(control, 1);
  ticks += 9;
  poll();
  assert(!l2cap_busy());
  ticks++;
  expect(0x100, 0x70, 1);
  INPUT(control, 0);
  unsigned interrupt = open_channel(0x13, 0x101);
  assert(interrupt != control && !disconnects && !keyboard_events && !mouse_events);
  const uint8_t keys[] = {0xa1, 1, 2, 0, 4, 5, 0, 0, 0, 0, 0xaa};
  acl(interrupt, keys, sizeof(keys), 3);
  assert(keyboard_events == 1 && !memcmp(key_report, keys + 2, 8));
  INPUT(interrupt, 0xa1, 2, 0xf9, 0xf0, 0x30, 0xff);
  assert(mouse_events == 1 && buttons == 1 && move_x == -16 && move_y == -48);
  INPUT(control, 0xa1, 2, 0, 0, 0);
  INPUT(interrupt, 0xa1, 1, 0, 0, 0, 0);
  INPUT(interrupt, 0xa1, 2, 0, 0);
  INPUT(interrupt, 0xa2, 2, 0, 0, 0);
  INPUT(interrupt, 0xa1, 3, 0, 0, 0);
  const uint8_t oversize[48] = {0xa1, 2, 7, 1, 1};
  acl(interrupt, oversize, sizeof(oversize), 1);
  assert(mouse_events == 1 && keyboard_events == 1);
  ticks += 60000;
  poll();
  assert(!disconnects);
  INPUT(control, 0x15);
  assert(forgotten == 1 && !disconnects);
  expect(1, 6, 8);
  assert(word(tx + 8) == 0x101 && word(tx + 10) == interrupt);
  INPUT(1, 7, tx[5], 4, 0, 1, 1, interrupt, interrupt >> 8);
  expect(1, 6, 8);
  assert(word(tx + 8) == 0x100 && word(tx + 10) == control);
  INPUT(1, 7, tx[5], 4, 0, 0, 1, control, control >> 8);
  poll();
  assert(disconnects == 1);
  assert(!key_report[0] && !key_report[2] && !buttons);
  INPUT(interrupt, 0xa1, 2, 1, 5, 6);
  assert(mouse_events == 2 && !buttons);
  bluetooth_hid_start(BT_HID_MOUSE);
  control = open_channel(0x11, 0x440);
  expect(0x440, 0x70, 1);
  INPUT(control, 0);
  interrupt = open_channel(0x13, 0x441);
  acl(interrupt, keys, sizeof(keys), sizeof(keys));
  assert(keyboard_events == 2);
  INPUT(interrupt, 0xa1, 2, 7, 127, 128);
  assert(move_x == 127 && move_y == 128 && buttons == 7);
  capacity = 0;
  poll();
  assert(!buttons && disconnects == 2);
  bluetooth_hid_start(BT_HID_MOUSE);
  ticks += 501;
  poll();
  assert(disconnects == 3);
  capacity = 64;
  bluetooth_hid_start(BT_HID_KEYBOARD);
  control = open_channel(0x11, 0x401);
  expect(0x401, 0x70, 1);
  INPUT(control, 3);
  assert(disconnects == 4 && !l2cap_busy());
  bluetooth_hid_start(BT_HID_MOUSE);
  credit = -5;
  poll();
  assert(disconnects == 5 && !l2cap_busy());
  puts("PASS Classic HID boot negotiation, ACL fragments, input and link cleanup");
  audio_after_hid();
  return 0;
}
