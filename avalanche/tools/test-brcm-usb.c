#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "brcm_usb.h"
#include "brcm_wifi.h"
#include "usb.h"

extern const uint8_t brcm43236b_firmware[], brcm43236b_firmware_end[];
extern const uint8_t brcm43143_firmware[], brcm43143_firmware_end[];
extern const uint8_t brcm43242a_firmware[], brcm43242a_firmware_end[];
extern const uint8_t brcm43569_firmware[], brcm43569_firmware_end[];
extern const uint8_t brcm4373_firmware[], brcm4373_firmware_end[];
static const uint8_t *image = brcm43236b_firmware, *end = brcm43236b_firmware_end;
static uint32_t chip = 43236;
static bool reset_stalls, reconnect;
static struct brcm_usb_config config;
static unsigned downloaded, uploads, control_reads, received, events, detached;
static uint32_t command, flags;
static unsigned tx_packets, zero_packets, incoming_length, chip_revision = 3;
static bool firmware_running, started_download, confirmed, linked, stall;
static uint8_t incoming[1600];
static const uint8_t mac[] = {0x02, 0x45, 0x67, 0x89, 0xab, 0xcd};

static uint32_t get32(const uint8_t *p) {
  return p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}
static void put32(uint8_t *p, uint32_t n) {
  for (unsigned i = 0; i < 4; i++) p[i] = n >> (i * 8);
}

uint32_t crc32(const void *data, size_t size) {
  const uint8_t *bytes = data;
  uint32_t crc = UINT32_MAX;
  for (size_t i = 0; i < size; i++) {
    crc ^= bytes[i];
    for (unsigned bit = 0; bit < 8; bit++)
      crc = (crc >> 1) ^ ((crc & 1) ? 0xedb88320u : 0);
  }
  return ~crc;
}
void sleep_ticks(uint32_t ticks) { assert(ticks == 1 || ticks == 10); }
void xhci_service_ports(void) {
  if (reconnect && firmware_running) {
    brcm_usb_detach(4);
    brcm_usb_attach(4, 0x04b4, 0x0bdc, &config);
    reconnect = false;
  }
}
bool brcm_wifi_connected(void) { return linked; }
void brcm_wifi_detached(void) { detached++; linked = false; }
void brcm_wifi_event(const uint8_t *frame, unsigned size) {
  assert(size == 14 && frame[12] == 0x88 && frame[13] == 0x6c);
  events++;
}
static void receive(const uint8_t *frame, uint32_t size) {
  assert(size == 60 && frame[12] == 8 && !frame[13]);
  received++;
}

int xhci_control_transfer(unsigned slot, uint8_t type, uint8_t request,
                          uint16_t value, uint16_t index, void *buffer,
                          unsigned size) {
  assert(slot == 4 && value == 0);
  uint8_t *data = buffer;
  unsigned firmware_size = (uintptr_t)end - (uintptr_t)image;
  if (type == 0xc1) {
    assert(!index);
    switch (request) {
    case 5: /* GETVER */
      assert(size == 24);
      put32(data, firmware_running ? 0xa123 : chip);
      put32(data + 4, chip_revision);
      return reset_stalls ? 8 : size;
    case 3: /* START */
      assert(size == 8 && !firmware_running);
      downloaded = 0;
      started_download = true;
      break;
    case 0: /* GETSTATE */
      assert(size == 8 && started_download);
      put32(data, downloaded == firmware_size ? 4 : 1);
      put32(data + 4, downloaded);
      break;
    case 2: /* GO */
      assert(size == 8 && downloaded == firmware_size);
      firmware_running = true;
      break;
    case 8: /* RESETCFG */
      assert(size == 24 && firmware_running);
      confirmed = true;
      if (reset_stalls) return -1;
      break;
    default: assert(false);
    }
    return size;
  }
  assert(confirmed && index == 2 && size >= 16);
  if (type == 0x21) {
    assert(!request && get32(data + 4) == size - 16);
    command = get32(data);
    flags = get32(data + 8);
    control_reads = 0;
    if (command == 262) assert(!strcmp((char *)data + 16, "cur_etheraddr"));
    return size;
  }
  assert(type == 0xa1 && request == 1);
  memset(data, 0, size);
  put32(data, command);
  if (!control_reads++) {
    put32(data + 8, flags - (1u << 16));
    return 16;
  }
  put32(data + 8, flags);
  if (command == 98) {
    assert(size >= 64);
    put32(data + 16 + 12, chip_revision);
    put32(data + 16 + 44, chip);
    return 64;
  }
  if (command == 262) {
    memcpy(data + 16, mac, sizeof(mac));
    return 16 + sizeof(mac);
  }
  assert(command == 2 && (flags & 2));
  return 16;
}
bool xhci_control(unsigned slot, uint8_t type, uint8_t request, uint16_t value,
                  uint16_t index, void *buffer, unsigned size) {
  assert(slot == 4 && type == 2 && request == 1 && !value && index == 0x81 &&
         !buffer && !size && stall);
  return true;
}
int xhci_bulk(unsigned slot, unsigned endpoint, void *data, unsigned size, bool input) {
  assert(slot == 4 && endpoint == 2 && !input && started_download);
  if (!firmware_running) {
    assert(size > 0 && size <= 1500 && size % 64 && size % 512);
    assert(downloaded + size <= (uintptr_t)end - (uintptr_t)image);
    assert(!memcmp(data, image + downloaded, size));
    downloaded += size;
    uploads++;
  } else if (size) {
    const uint8_t *packet = data;
    assert(size == 512 && packet[0] == 0x20 && !packet[1] && !packet[2] && !packet[3]);
    tx_packets++;
  } else zero_packets++;
  return size;
}
int xhci_bulk_in_poll(unsigned slot, unsigned endpoint, void *dma, unsigned size) {
  assert(slot == 4 && endpoint == 1 && ((uintptr_t)dma & 4095) == 0 && size == 1600);
  if (stall) return -1;
  unsigned result = incoming_length;
  memcpy(dma, incoming, result);
  incoming_length = 0;
  return result;
}

int main(void) {
  uint8_t descriptors[] = {
      9, 2, 50, 0, 2, 3, 0, 0x80, 0,
      9, 4, 1, 0, 0, 8, 6, 0x50, 0,
      9, 4, 2, 0, 3, 0xff, 2, 0xff, 0,
      7, 5, 0x81, 2, 0, 2, 0,
      7, 5, 2, 2, 0, 2, 0,
      9, 4, 2, 1, 0, 0xff, 2, 0xff, 0,
  };
  uint8_t address[6];
  assert(brcm_usb_match(0x0a5c, 0xbd17) && brcm_usb_match(0x13b1, 0x0039));
  assert(!brcm_usb_match(0x0a5c, 0xbd19));
  descriptors[38] = 4;
  descriptors[39] = 0;
  assert(!brcm_usb_parse(descriptors, sizeof(descriptors), &config));
  descriptors[38] = 0;
  descriptors[39] = 2;
  assert(brcm_usb_parse(descriptors, sizeof(descriptors), &config));
  assert(config.interface == 2 && config.configuration == 3 && config.input == 1 &&
         config.output == 2 && config.input_packet == 512 && config.output_packet == 512);
  assert(!brcm_usb_parse(descriptors, sizeof(descriptors) - 1, &config));
  assert(brcm_usb_start() == -19 && !brcm_usb_mac(address));
  brcm_usb_attach(4, 0x13b1, 0x0039, &config);
  chip_revision = 2;
  assert(brcm_usb_start() == -95 && !uploads);
  chip_revision = 3;
  assert(brcm_usb_start() == 0 && uploads > 200);
  assert(brcm_usb_mac(address) && !memcmp(address, mac, sizeof(mac)));
  assert(brcm_usb_dcmd(2, true, NULL, 0) == 0);
  puts("PASS USB matching, firmware upload, runtime chip and BCDC control replies");

  uint8_t frame[508] = {0};
  assert(brcm_usb_send(frame, sizeof(frame)) && tx_packets == 1 && zero_packets == 1);
  incoming[0] = 0x20;
  incoming[3] = 1;
  incoming[20] = 0x88;
  incoming[21] = 0x6c;
  incoming_length = 22;
  brcm_usb_poll(NULL);
  assert(events == 1 && !received);
  incoming[20] = 8;
  incoming[21] = 0;
  incoming_length = 68;
  brcm_usb_poll(receive);
  assert(!received);
  linked = true;
  incoming_length = 68;
  brcm_usb_poll(receive);
  assert(events == 1 && received == 1);
  stall = true;
  brcm_usb_poll(receive);
  assert(linked && !detached);
  brcm_usb_poll(receive);
  assert(!linked && detached == 1 && !brcm_usb_mac(address));
  brcm_usb_detach(4);
  assert(!brcm_usb_attached());
  puts("PASS BCDC Ethernet RX/TX, firmware event demultiplexing and USB failure recovery");

  static const struct {
    unsigned vid, pid, chip, rev;
    const uint8_t *first, *end;
    const char *model;
  } boards[] = {
    {0x0a5c, 0xbd1e, 43143, 0, brcm43143_firmware, brcm43143_firmware_end, "43143"},
    {0x0a5c, 0xbd17, 43235, 3, brcm43236b_firmware, brcm43236b_firmware_end, "43236B"},
    {0x13b1, 0x0039, 43238, 3, brcm43236b_firmware, brcm43236b_firmware_end, "43236B"},
    {0x0a5c, 0xbd1f, 43242, 1, brcm43242a_firmware, brcm43242a_firmware_end, "43242A"},
    {0x043e, 0x3101, 43242, 0, brcm43242a_firmware, brcm43242a_firmware_end, "43242A"},
    {0x0a5c, 0xbd27, 43566, 1, brcm43569_firmware, brcm43569_firmware_end, "43566"},
    {0x0a5c, 0xbd27, 43569, 0, brcm43569_firmware, brcm43569_firmware_end, "43569"},
    {0x04b4, 0xbd29, 0x4373, 2, brcm4373_firmware, brcm4373_firmware_end, "4373"},
  };
  stall = false;
  reset_stalls = true;
  for (unsigned i = 0; i < sizeof(boards) / sizeof(boards[0]); i++) {
    chip = boards[i].chip;
    chip_revision = boards[i].rev;
    reconnect = chip == 0x4373;
    image = boards[i].first;
    end = boards[i].end;
    firmware_running = confirmed = started_download = false;
    assert(brcm_usb_match(boards[i].vid, boards[i].pid));
    brcm_usb_attach(4, boards[i].vid, boards[i].pid, &config);
    assert(strstr(brcm_usb_model(), boards[i].model));
    assert(!brcm_usb_chip() && brcm_usb_start() == 0);
    assert(downloaded == (uintptr_t)end - (uintptr_t)image && !reconnect);
    const char *actual = chip == 43235 ? "43235" : chip == 43238 ? "43238" : boards[i].model;
    assert(brcm_usb_chip() == chip && strstr(brcm_usb_model(), actual));
    brcm_usb_detach(4);
    started_download = confirmed = false;
    brcm_usb_attach(4, chip == 0x4373 ? 0x04b4 : 0x0a5c, 0x0bdc, &config);
    assert(brcm_usb_start() == 0 && !started_download && brcm_usb_chip() == chip);
    brcm_usb_detach(4);
  }
  chip = 0xffff;
  brcm_usb_attach(4, 0x04b4, 0x0bdc, &config);
  assert(brcm_usb_start() == -95 && !brcm_usb_chip() && !started_download);
  firmware_running = false;
  assert(brcm_usb_start() == -95 && !started_download);
  puts("PASS eight chip IDs, all five TRX images, warm attach and USB re-enumeration");
}
