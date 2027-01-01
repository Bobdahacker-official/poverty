#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../src/mtk_bluetooth.c"

static unsigned chip, rom, flavor, section, sent, requests, packets;
static unsigned op, status, waits;
static bool warm, resetting, enabled;
static const uint8_t *image;
enum fault { OK, STUCK, WRONG_EVENT, SHORT, BAD_DATA, NO_REPLY, BAD_ENABLE };
static enum fault fault;

void sleep_ticks(uint32_t ticks) {
  assert(ticks == 1 || ticks == 10);
  waits++;
}

int xhci_control_transfer(unsigned slot, uint8_t type, uint8_t request,
                          uint16_t value, uint16_t index, void *data,
                          unsigned length) {
  assert(slot == 9);
  uint8_t *p = data;
  if (type == 0xc0 && request == 0x63) {
    unsigned addr = (unsigned)value << 16 | index;
    assert(length == 4 && (addr == 0x70010200 || addr == 0x80021004 || addr == 0x70010020));
    unsigned result = addr == 0x70010200 ? chip : addr == 0x80021004 ? rom : flavor;
    memcpy(p, &result, 4);
    return 4;
  }
  if (type == 0x5e) {
    assert(request == 2 && value == 0x7401 && index == 0x1890 && length == 4);
    assert(le32(p) == 0x10001 && waits && !sent);
    assert(section == (chip == 0x7925 ? 3u : 2u));
    resetting = true;
    return 4;
  }
  if (type == 0x20) {
    assert(!op && !request && !value && !index && length >= 9 && length <= 258);
    assert(p[0] == 0x6f && p[1] == 0xfc && p[2] == length - 3 && p[3] == 1);
    assert(p[5] == length - 7 && !p[6]);
    op = p[4];
    status = 0;
    if (op == 6) {
      assert(resetting && length == 9 && !p[7] && p[8] == 1);
      enabled = true;
      return length;
    }
    assert(op == 1 && !resetting && image);
    const uint8_t *map = image + 96 + 64 * section;
    unsigned size = le32(map + 16);
    if (!p[7]) {
      assert(!sent && length == 61 && !p[8] && !memcmp(p + 9, map + 12, 52));
      if (!requests++ || fault == STUCK) status = 1;
      else if (warm) {
        status = 2;
        section++;
      }
    } else {
      assert(!warm && sent + length - 8 <= size);
      assert(p[7] == (!sent ? 1 : size - sent <= 250 ? 3 : 2));
      assert(!memcmp(p + 8, image + le32(map + 4) + sent, length - 8));
      packets++;
      sent += length - 8;
      if (size == sent) {
        section++;
        sent = 0;
      }
      if (fault == BAD_DATA) status = 1;
    }
    return length;
  }
  assert(type == 0xc0 && request == 1 && value == 48 && !index && length == 64 && op);
  if (fault == NO_REPLY) return 0;
  bool extended = op == 6 && warm;
  uint8_t event[] = {0xe4, extended ? 7 : 5, 2, op, extended ? 3 : 1, 0, status, 4, 4};
  if (fault == WRONG_EVENT) event[3]++;
  if (fault == BAD_ENABLE && op == 6) event[8] = 0x20;
  memcpy(p, event, sizeof(event));
  op = 0;
  return fault == SHORT ? 6 : extended ? 9 : 7;
}

static void run(unsigned id, unsigned version, unsigned variant, const uint8_t *expected,
                bool loaded, enum fault error) {
  chip = id;
  rom = version;
  flavor = variant;
  image = expected;
  warm = loaded;
  fault = error;
  section = sent = requests = packets = op = waits = 0;
  resetting = enabled = false;
  bool wanted = expected && error == OK;
  assert(mtk_bluetooth_start(9) == wanted);
  if (wanted) assert(enabled && (warm ? !packets : packets > 1600));
  else if (error != BAD_ENABLE) assert(!enabled);
  if (error == STUCK) assert(requests == 20);
  if (error == NO_REPLY) assert(waits && waits < 120);
}
int main(void) {
  assert(mtk_bluetooth_match(0x0489, 0xe0f2) && mtk_bluetooth_match(0x0e8d, 0x0608));
  assert(mtk_bluetooth_match(0x0e8d, 0x0717) && mtk_bluetooth_match(0x13d3, 0x3604));
  assert(!mtk_bluetooth_match(0x0e8d, 0x763f) && !mtk_bluetooth_match(0x8087, 0x0608));
  run(0x7902, 0, 0, BT_RAM_CODE_MT7902_1_1_hdr_start, false, OK);
  run(0x7922, 0, 0, BT_RAM_CODE_MT7922_1_1_hdr_start, false, OK);
  run(0x7961, 1, 0, BT_RAM_CODE_MT7961_1_2_hdr_start, false, OK);
  run(0x7961, 1, 0x80, BT_RAM_CODE_MT7961_1a_2_hdr_start, false, OK);
  for (int e = OK; e <= BAD_ENABLE; e++)
    run(0x7925, 0, 0, BT_RAM_CODE_MT7925_1_1_hdr_start, e == BAD_ENABLE, e);
  run(0x7922, 0, 0, BT_RAM_CODE_MT7922_1_1_hdr_start, true, OK);
  run(0x7961, 0, 0, NULL, false, OK);
  run(0x6639, 0, 0, NULL, false, OK);
  uint8_t truncated[320];
  memcpy(truncated, BT_RAM_CODE_MT7922_1_1_hdr_start, sizeof(truncated));
  assert(!patch(9, truncated, truncated + 95));
  assert(!patch(9, truncated, truncated + sizeof(truncated)));
  puts("PASS MT79xx five ROM patches, cold/warm boot, busy, timeout and malformed responses");
}
