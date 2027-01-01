// SPDX-License-Identifier: ISC
/* MediaTek MT79xx USB patch protocol. See vendor/mtk_bt/NOTICE. */
#include "mtk_bluetooth.h"
#include "usb.h"

bool mtk_bluetooth_match(unsigned vendor, unsigned product) {
  /* Called only for USB HCI interfaces. The actual silicon and stepping
   * come from the controller, since OEMs reuse the same USB ID. */
  if (vendor == 0x0e8d)
    return product == 0x0608 || product == 0x0616 || product == 0x0717 ||
           product == 0x8c38 || product == 0x7902 || product == 0x7920 ||
           product == 0x7921 || product == 0x7922 || product == 0x7925 || product == 0x7961;
  static const uint16_t oem[][2] = {
    {0x0489, 0xe0c8}, {0x0489, 0xe0cd}, {0x0489, 0xe0d8}, {0x0489, 0xe0d9},
    {0x0489, 0xe0e0}, {0x0489, 0xe0e2}, {0x0489, 0xe0e4}, {0x0489, 0xe0f1},
    {0x0489, 0xe0f2}, {0x0489, 0xe0f5}, {0x0489, 0xe0f6}, {0x0489, 0xe102},
    {0x0489, 0xe113}, {0x0489, 0xe118}, {0x0489, 0xe11e}, {0x04ca, 0x3802},
    {0x04ca, 0x3804}, {0x04ca, 0x38e4}, {0x13d3, 0x3563}, {0x13d3, 0x3564},
    {0x13d3, 0x3567}, {0x13d3, 0x3568}, {0x13d3, 0x3578}, {0x13d3, 0x3583},
    {0x13d3, 0x3585}, {0x13d3, 0x3602}, {0x13d3, 0x3603}, {0x13d3, 0x3604},
    {0x13d3, 0x3605}, {0x13d3, 0x3606}, {0x13d3, 0x3607}, {0x13d3, 0x3608},
    {0x13d3, 0x3614}, {0x13d3, 0x3615}, {0x35f5, 0x7922},
  };
  for (unsigned i = 0; i < sizeof(oem) / sizeof(oem[0]); i++)
    if (oem[i][0] == vendor && oem[i][1] == product) return true;
  return false;
}

#define PATCH(name) extern const uint8_t BT_RAM_CODE_MT##name##_hdr_start[], \
                                         BT_RAM_CODE_MT##name##_hdr_end[]
PATCH(7902_1_1);
PATCH(7922_1_1);
PATCH(7925_1_1);
PATCH(7961_1_2);
PATCH(7961_1a_2);

static unsigned le32(const uint8_t *p) {
  return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
}

static bool read_reg(unsigned slot, unsigned reg, unsigned *value) {
  uint8_t bytes[4];
  if (xhci_control_transfer(slot, 0xc0, 0x63, reg >> 16, reg, bytes, 4) != 4)
    return false;
  *value = le32(bytes);
  return true;
}

enum { WMT_PATCH = 1, WMT_ENABLE = 6, BLOCK = 250 };
/* The 0xfc6f vendor command replies on EP0, outside the HCI interrupt
 * stream. A zero-byte response means the controller needs more time. */
static int wmt(unsigned slot, unsigned op, unsigned flag,
               const uint8_t *data, unsigned size) {
  uint8_t packet[8 + BLOCK] = {0x6f, 0xfc, size + 5, 1, op, size + 1, 0, flag};
  if (size > BLOCK) return -1;
  memcpy(packet + 8, data, size);
  if (xhci_control_transfer(slot, 0x20, 0, 0, 0, packet, 8 + size) != (int)size + 8)
    return -1;
  uint8_t event[64];
  for (unsigned attempt = 0; attempt < 120; attempt++) {
    int n = xhci_control_transfer(slot, 0xc0, 1, 48, 0, event, sizeof(event));
    if (!n) {
      if (attempt >= 4) sleep_ticks(1);
      continue;
    }
    if (n < 7 || event[0] != 0xe4 || event[1] != n - 2 || event[2] != 2 ||
        event[3] != op || event[4] != n - 6 || event[5]) return -1;
    if (op == WMT_ENABLE && n == 9)
      return event[7] == 4 && event[8] == 4 ? 0 : -1;
    return n == 7 && event[6] <= 2 ? event[6] : -1;
  }
  return -1;
}

static bool upload(unsigned slot, const uint8_t *map, const uint8_t *bytes,
                   unsigned length) {
  uint8_t info[53] = {0};
  memcpy(info + 1, map + 12, sizeof(info) - 1);
  for (unsigned attempt = 0;; attempt++) {
    int state = wmt(slot, WMT_PATCH, 0, info, sizeof(info));
    if (state == 2) return true; /* Already patched by a previous boot. */
    if (!state) break;
    if (state != 1 || attempt == 19) return false;
    sleep_ticks(10);
  }
  for (unsigned pos = 0; pos < length;) {
    unsigned size = length - pos > BLOCK ? BLOCK : length - pos;
    unsigned flag = !pos ? 1 : pos + size == length ? 3 : 2;
    int state = wmt(slot, WMT_PATCH, flag, bytes + pos, size);
    if (state < 0 || state == 1) return false;
    pos += size;
  }
  return true;
}

static bool patch(unsigned slot, const uint8_t *image, const uint8_t *end) {
  unsigned size = (uintptr_t)end - (uintptr_t)image;
  if (size < 96) return false;
  unsigned sections = le32(image + 44);
  if (!sections || sections > (size - 96) / 64) return false;
  /* Check the entire map before sending any firmware bytes. */
  unsigned valid = 0;
  for (unsigned i = 0; i < sections; i++) {
    const uint8_t *map = image + 96 + 64 * i;
    unsigned offset = le32(map + 4), length = le32(map + 16);
    if (!length) continue;
    if (offset < 96 + 64 * sections || offset > size || length > size - offset)
      return false;
    valid++;
  }
  if (!valid) return false;
  for (unsigned i = 0; i < sections; i++) {
    const uint8_t *map = image + 96 + 64 * i;
    unsigned length = le32(map + 16);
    if (length && !upload(slot, map, image + le32(map + 4), length)) return false;
  }
  sleep_ticks(10);
  uint8_t reset_options[4] = {1, 0, 1, 0}, on = 1;
  return xhci_control_transfer(slot, 0x5e, 2, 0x7401, 0x1890, reset_options, 4) == 4 &&
         wmt(slot, WMT_ENABLE, 0, &on, 1) == 0;
}

#define LOAD(name) patch(slot, BT_RAM_CODE_MT##name##_hdr_start, BT_RAM_CODE_MT##name##_hdr_end)
bool mtk_bluetooth_start(unsigned slot) {
  unsigned chip, revision, flavor;
  if (!read_reg(slot, 0x70010200, &chip) ||
      !read_reg(slot, 0x80021004, &revision)) return false;
  revision &= 255;
  if (chip == 0x7961 && revision == 1) {
    if (!read_reg(slot, 0x70010020, &flavor)) return false;
    return flavor & 0x80 ? LOAD(7961_1a_2) : LOAD(7961_1_2);
  }
  if (revision) return false;
  if (chip == 0x7902) return LOAD(7902_1_1);
  if (chip == 0x7922) return LOAD(7922_1_1);
  if (chip == 0x7925) return LOAD(7925_1_1);
  return false;
}
