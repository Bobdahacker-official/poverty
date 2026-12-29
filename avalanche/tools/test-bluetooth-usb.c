#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "bluetooth_usb.h"

static const struct fixture {
  uint16_t subversion;
  uint8_t revision, version, rom;
  bool v2;
  unsigned size;
  uint32_t checksum;
} fixtures[] = {
  {0x1200, 0x0b, 6, 0, false, 24548, 0x5a0bd26f},
  {0x8723, 0x0b, 6, 0, false, 22368, 0x01f4a8f6},
  {0x8723, 0x0d, 8, 2, false, 37142, 0xf5bee632},
  {0x8761, 0x0a, 6, 3, false, 22646, 0x0d68a1a2},
  {0x8761, 0x0b, 10, 0, false, 14054, 0x728b817c},
  {0x8821, 0x0a, 6, 0, false, 19850, 0x33c1bbb8},
  {0x8821, 0x0c, 8, 1, false, 34926, 0x48532199},
  {0x8822, 0x0b, 7, 0, false, 16186, 0xf9270ec3},
  {0x8822, 0x0c, 10, 3, true, 37274, 0x5084e074},
  {0x8851, 0x0b, 12, 0, true, 49707, 0xf99833d5},
  {0x8852, 0x0a, 11, 1, true, 63299, 0x33fd43bb},
  {0x8852, 0x0b, 11, 3, true, 66190, 0xf43ffb2f},
  {0x8852, 0x0c, 12, 1, true, 71983, 0x34ff9f95},
  {0x8852, 0x87, 12, 0, true, 128087, 0x8349f55f},
  {0x8922, 0x0a, 12, 1, true, 71307, 0x42b83e7e},
};
static const struct fixture *controller;
static unsigned bytes, versions, rom_queries, section_queries, fragments, fragment_index;
static uint32_t checksum;
static bool finished, corrupt_ack, bad_rom, unchanged;

static void reset_fixture(const struct fixture *fixture) {
  controller = fixture;
  bytes = versions = rom_queries = section_queries = fragments = fragment_index = 0;
  checksum = 2166136261u;
  finished = corrupt_ack = bad_rom = unchanged = false;
}
static bool exchange(uint16_t opcode, const uint8_t *data, unsigned size,
                     uint8_t *reply, unsigned reply_size) {
  memset(reply, 0, reply_size);
  switch (opcode) {
  case 0x1001: {
    assert(size == 0 && !data && reply_size == 9 && versions < 2);
    unsigned pass = versions++;
    if (!controller) {
      assert(!pass);
      reply[5] = 10;
      return true;
    }
    if (pass) {
      assert(finished && bytes == controller->size && checksum == controller->checksum);
      assert((fragments - 1) * 252 <= bytes && bytes < fragments * 252);
    }
    reply[1] = controller->version;
    reply[2] = controller->revision;
    reply[4] = controller->version;
    reply[5] = 0x5d;
    reply[7] = pass && !unchanged ? 0xff : (uint8_t)controller->subversion;
    reply[8] = controller->subversion >> 8;
    return true;
  }
  case 0xfc6d:
    assert(controller && controller->subversion != 0x1200 && versions == 1);
    assert(!size && reply_size == 2 && !rom_queries++ && !fragments);
    reply[1] = bad_rom ? 29 : controller->rom;
    return true;
  case 0xfc61: {
    const uint8_t address[] = {0x10, 0xa4, 0x0d, 0, 0xb0};
    assert(controller && controller->v2 && !section_queries++ && rom_queries == 1);
    assert(size == sizeof(address) && !memcmp(address, data, size) && reply_size == 3);
    return true;
  }
  case 0xfc20:
    assert(controller && versions == 1 && !finished && size >= 1 && size <= 253);
    assert(rom_queries == (controller->subversion != 0x1200));
    assert(section_queries == (unsigned)controller->v2);
    assert(reply_size == 2 && (data[0] & 0x7f) == fragment_index);
    finished = data[0] & 0x80;
    assert(finished ? size < 253 : size == 253);
    for (unsigned i = 1; i < size; i++) checksum = (checksum ^ data[i]) * 16777619u;
    bytes += size - 1;
    fragments++;
    reply[1] = corrupt_ack ? data[0] ^ 1 : data[0];
    fragment_index = fragment_index == 127 ? 1 : fragment_index + 1;
    return true;
  default:
    assert(0 && "unexpected HCI command");
    return false;
  }
}
static void test_firmware(void) {
  for (unsigned i = 0; i < sizeof(fixtures) / sizeof(fixtures[0]); i++) {
    reset_fixture(&fixtures[i]);
    assert(bluetooth_usb_initialize(exchange));
    assert(versions == 2 && finished);
  }
  reset_fixture(NULL);
  assert(bluetooth_usb_initialize(exchange) && versions == 1 && !fragments);
  reset_fixture(&fixtures[4]);
  corrupt_ack = true;
  assert(!bluetooth_usb_initialize(exchange) && fragments == 1 && versions == 1);
  reset_fixture(&fixtures[4]);
  bad_rom = true;
  assert(!bluetooth_usb_initialize(exchange) && !fragments);
  reset_fixture(&fixtures[4]);
  unchanged = true;
  assert(!bluetooth_usb_initialize(exchange) && finished && versions == 2);
}
static void test_descriptors(void) {
  uint8_t composite[] = {
      9, 2, 64, 0, 3, 4, 0, 0xa0, 50,
      9, 4, 0, 0, 1, 3, 1, 1, 0,
      7, 5, 0x81, 3, 8, 0, 4,
      9, 4, 2, 0, 3, 0xe0, 1, 1, 0,
      7, 5, 0x05, 2, 0, 2, 0,
      7, 5, 0x83, 3, 16, 0, 4,
      7, 5, 0x85, 2, 0, 2, 0,
      9, 4, 3, 0, 0, 0xe0, 1, 1, 0,
  };
  struct bluetooth_usb_config config;
  assert(sizeof(composite) == 64);
  assert(bluetooth_usb_parse(composite, sizeof(composite), 0, 0, 0, 0x0bda, 0x8771, &config));
  assert(config.configuration == 4 && config.interface == 2 && config.request_type == 0x21);
  assert(config.interrupt == 3 && config.interrupt_packet == 16 && config.interrupt_transfer == 257);
  assert(config.interval == 4 && config.input == 5 && config.output == 5);
  assert(config.input_packet == 512 && config.output_packet == 512);
  assert(bluetooth_usb_parse(composite, sizeof(composite), 0, 0, 0, 0x0a12, 1, &config));
  assert(config.interrupt_transfer == 16);
  composite[25 + 5] = 0xff;
  assert(!bluetooth_usb_parse(composite, sizeof(composite), 0, 0, 0, 0x1bad, 7, &config));
  assert(bluetooth_usb_parse(composite, sizeof(composite), 0, 0, 0, 0x05ac, 7, &config));
  assert(config.interface == 2 && config.request_type == 0x21);
  composite[25 + 2] = 0;
  assert(bluetooth_usb_parse(composite, sizeof(composite), 0xe0, 1, 1, 0x1bad, 7, &config));
  assert(config.interface == 0 && config.request_type == 0x20);
  composite[25 + 3] = 1;
  assert(!bluetooth_usb_parse(composite, sizeof(composite), 0xe0, 1, 1, 0x1bad, 7, &config));
  composite[25 + 3] = 0;
  composite[25 + 9 + 14 + 2] = 0x83;
  assert(!bluetooth_usb_parse(composite, sizeof(composite), 0xe0, 1, 1, 0x1bad, 7, &config));
  assert(!bluetooth_usb_parse(composite, sizeof(composite) - 1, 0xe0, 1, 1, 0x1bad, 7, &config));
}
int main(void) {
  test_descriptors();
  test_firmware();
  puts("PASS Bluetooth USB descriptors, CSR transfer size, and 15 Realtek firmware profiles");
}
