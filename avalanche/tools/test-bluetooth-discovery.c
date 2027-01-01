#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "bluetooth_discovery.h"

static uint32_t ticks;
static uint8_t command[11];
static unsigned command_size, sends;
static bool send_ok = true;

uint32_t clock_ticks(void) { return ticks; }
static bool send_command(uint8_t *data, unsigned size) {
  assert(size >= 3 && size <= sizeof(command));
  memcpy(command, data, size);
  command_size = size;
  sends++;
  return send_ok;
}
static void expect_command(const uint8_t *expected, unsigned size) {
  unsigned before = sends;
  bluetooth_discovery_poll(send_command);
  assert(sends == before + 1 && command_size == size);
  assert(memcmp(command, expected, size) == 0);
}
#define EXPECT(...) do { \
  const uint8_t expected[] = {__VA_ARGS__}; \
  expect_command(expected, sizeof(expected)); \
} while (0)
static void no_command(void) {
  unsigned before = sends;
  bluetooth_discovery_poll(send_command);
  assert(sends == before);
}
static void command_reply(bool status_event, unsigned status) {
  uint8_t event[] = {0x0e, 4, 1, command[0], command[1], status};
  if (status_event) {
    event[0] = 0x0f;
    event[2] = status;
    event[3] = 1;
    event[4] = command[0];
    event[5] = command[1];
  }
  bluetooth_discovery_event(event, sizeof(event));
}
static void inquiry_complete(unsigned status) {
  const uint8_t event[] = {1, 1, status};
  bluetooth_discovery_event(event, sizeof(event));
}
static void start_classic(bool fallback) {
  assert(usb_bluetooth_state() == BT_IDLE || usb_bluetooth_state() == BT_FAILED);
  assert(bluetooth_discovery_request(BT_SCAN_CLASSIC));
  assert(!bluetooth_discovery_request(BT_SCAN_LE));
  assert(usb_bluetooth_state() == BT_STARTING);
  EXPECT(3, 0x0c, 0);
  command_reply(false, 0);
  EXPECT(1, 0x0c, 8, 3, 0, 0, 0, 2, 0x40, 0, 0);
  command_reply(false, 0);
  EXPECT(0x45, 0x0c, 1, 2);
  command_reply(false, fallback ? 0x11 : 0);
  if (fallback) {
    EXPECT(0x45, 0x0c, 1, 1);
    command_reply(false, 0x01);
  }
  EXPECT(1, 4, 5, 0x33, 0x8b, 0x9e, 8, 0);
  command_reply(false, 0);
  assert(usb_bluetooth_state() == BT_STARTING);
  command_reply(true, 0);
  assert(usb_bluetooth_state() == BT_SCANNING);
}
static void classic_reports(void) {
  const uint8_t peer_a[] = {1, 2, 3, 4, 5, 6};
  const uint8_t peer_b[] = {6, 5, 4, 3, 2, 1};
  const uint8_t normal[] = {
      0x02, 29, 2,
      1, 2, 3, 4, 5, 6, 1, 0, 0, 4, 4, 0x20, 0xcd, 0x12,
      6, 5, 4, 3, 2, 1, 2, 0, 0, 0x40, 5, 0, 0xad, 0x13
  };
  const uint8_t rssi[] = {
      0x22, 15, 1, 6, 5, 4, 3, 2, 1, 2, 0, 0x80, 5, 0, 0xaf, 0x13, -74
  };
  const uint8_t rssi_legacy[] = {
      0x22, 16, 1, 6, 5, 4, 3, 2, 1, 1, 0, 0, 0xc0, 5, 0, 0xb0, 0x13, -69
  };
  const uint8_t extended[257] = {
      0x2f, 255, 1, 1, 2, 3, 4, 5, 6, 1, 0, 0xc0, 4, 0x20, 0x33, 0x21, -49,
      5, 8, 'H', 'e', 'a', 'd',
      9, 9, 'H', 'e', 'a', 'd', 's', 'e', 't', 's',
  };
  start_classic(false);
  bluetooth_discovery_event(normal, sizeof(normal));
  struct bluetooth_peer peers[3];
  assert(usb_bluetooth_peers(BT_SCAN_CLASSIC, peers, 3) == 2);
  assert(peers[0].rssi == 127 && memcmp(peers[0].address, peer_a, 6) == 0);
  assert(peers[1].rssi == 127 && memcmp(peers[1].address, peer_b, 6) == 0);
  assert(bluetooth_discovery_hid(peer_a) == 0);
  assert(bluetooth_discovery_hid(peer_b) == 0x40);
  bluetooth_discovery_event(rssi, sizeof(rssi));
  assert(bluetooth_discovery_hid(peer_b) == 0x80);
  assert(usb_bluetooth_peers(BT_SCAN_CLASSIC, peers, 3) == 2);
  assert(peers[1].rssi == -74);
  bluetooth_discovery_event(rssi_legacy, sizeof(rssi_legacy));
  assert(bluetooth_discovery_hid(peer_b) == 0xc0);
  bluetooth_discovery_event(extended, sizeof(extended));
  assert(bluetooth_discovery_hid(peer_a) == 0);
  inquiry_complete(0);
  assert(usb_bluetooth_state() == BT_IDLE);
  assert(usb_bluetooth_peers(BT_SCAN_CLASSIC, peers, 3) == 2);
  assert(peers[0].rssi == -49 && strcmp(peers[0].name, "Headsets") == 0);
  assert(peers[1].rssi == -69 && !peers[1].name[0]);
  uint8_t repetition;
  uint16_t offset;
  assert(bluetooth_discovery_page(peer_a, &repetition, &offset));
  assert(repetition == 1 && offset == 0xa133);
  assert(bluetooth_discovery_page(peer_b, &repetition, &offset));
  assert(repetition == 1 && offset == 0x93b0);
  ticks += 6000;
  assert(!bluetooth_discovery_page(peer_a, &repetition, &offset));
}
static void classic_cancel_and_timeout(void) {
  start_classic(true);
  assert(bluetooth_discovery_request(BT_SCAN_OFF));
  EXPECT(2, 4, 0);
  assert(usb_bluetooth_state() == BT_STOPPING);
  inquiry_complete(0);
  assert(usb_bluetooth_state() == BT_STOPPING);
  command_reply(false, 0x0c);
  assert(usb_bluetooth_state() == BT_IDLE);

  start_classic(false);
  assert(bluetooth_discovery_request(BT_SCAN_OFF));
  inquiry_complete(0);
  no_command();
  assert(usb_bluetooth_state() == BT_IDLE);

  start_classic(false);
  ticks += 1300;
  EXPECT(2, 4, 0);
  command_reply(false, 0);
  assert(usb_bluetooth_state() == BT_FAILED);

  assert(bluetooth_discovery_request(BT_SCAN_CLASSIC));
  EXPECT(3, 0x0c, 0);
  ticks += 200;
  no_command();
  assert(usb_bluetooth_state() == BT_FAILED);

  assert(bluetooth_discovery_request(BT_SCAN_CLASSIC));
  send_ok = false;
  EXPECT(3, 0x0c, 0);
  assert(usb_bluetooth_state() == BT_FAILED);
  send_ok = true;
}
static void le_scan(void) {
  const uint8_t advertisement[] = {
      0x3e, 19, 2, 1, 0, 1, 1, 2, 3, 4, 5, 6, 7, 6, 9, 'L', 'i', 'g', 'h', 't', -60
  };
  assert(bluetooth_discovery_request(BT_SCAN_LE));
  EXPECT(3, 0x0c, 0);
  command_reply(false, 0);
  EXPECT(1, 0x0c, 8, 0, 0x60, 0, 0, 0, 0, 0, 0x20);
  command_reply(false, 0);
  EXPECT(0x0b, 0x20, 7, 0, 0x60, 0, 0x30, 0, 0, 0);
  command_reply(false, 0);
  EXPECT(0x0c, 0x20, 2, 1, 0);
  command_reply(false, 0);
  assert(usb_bluetooth_state() == BT_SCANNING);
  bluetooth_discovery_event(advertisement, sizeof(advertisement));
  struct bluetooth_peer peer;
  assert(usb_bluetooth_peers(BT_SCAN_LE, &peer, 1) == 1);
  assert(peer.address_type == 1 && peer.rssi == -60 && strcmp(peer.name, "Light") == 0);
  assert(usb_bluetooth_peers(BT_SCAN_CLASSIC, &peer, 1) == 0);
  assert(bluetooth_discovery_request(BT_SCAN_OFF));
  EXPECT(0x0c, 0x20, 2, 0, 0);
  command_reply(false, 0);
  assert(usb_bluetooth_state() == BT_IDLE);
  bluetooth_discovery_reset(false);
  assert(usb_bluetooth_state() == BT_MISSING);
  assert(!bluetooth_discovery_request(BT_SCAN_LE));
  assert(usb_bluetooth_peers(BT_SCAN_LE, &peer, 1) == 0);
}
int main(void) {
  bluetooth_discovery_reset(true);
  classic_reports();
  classic_cancel_and_timeout();
  le_scan();
  puts("PASS Bluetooth Classic inquiry, discovery-based paging, cancel and timeout, and LE scanning");
}
