#include "bluetooth_discovery.h"

enum setup_phase { RESET, EVENT_MASK, PARAMETERS, ENABLE };
enum hci_opcode {
  HCI_INQUIRY = 0x0401, HCI_INQUIRY_CANCEL = 0x0402,
  HCI_EVENT_MASK = 0x0c01, HCI_RESET = 0x0c03, HCI_INQUIRY_MODE = 0x0c45,
  HCI_LE_SCAN_PARAMETERS = 0x200b, HCI_LE_SCAN_ENABLE = 0x200c
};
enum hci_event {
  HCI_INQUIRY_COMPLETE = 0x01, HCI_INQUIRY_RESULT = 0x02,
  HCI_COMMAND_COMPLETE = 0x0e, HCI_COMMAND_STATUS = 0x0f,
  HCI_INQUIRY_RSSI = 0x22, HCI_EXTENDED_INQUIRY = 0x2f, HCI_LE_META = 0x3e
};
enum { PEER_LIMIT = 24, INQUIRY_LENGTH = 8, COMMAND_TIMEOUT = 200 };
struct result {
  struct bluetooth_peer peer;
  uint8_t repetition, hid;
  uint16_t offset;
};
struct results {
  struct result entries[PEER_LIMIT];
  unsigned count;
};
static struct {
  struct results le, classic;
  enum bluetooth_scan_state state;
  enum bluetooth_scan_mode mode;
  enum setup_phase phase;
  unsigned inquiry_mode, pending;
  uint32_t deadline;
  bool requested, failed;
} discovery;

static struct results *results_for(enum bluetooth_scan_mode mode) {
  if (mode == BT_SCAN_LE) return &discovery.le;
  if (mode == BT_SCAN_CLASSIC) return &discovery.classic;
  return NULL;
}
enum bluetooth_scan_state usb_bluetooth_state(void) { return discovery.state; }
void bluetooth_discovery_reset(bool attached) {
  memset(&discovery, 0, sizeof(discovery));
  discovery.state = attached ? BT_IDLE : BT_MISSING;
}
bool bluetooth_discovery_request(enum bluetooth_scan_mode mode) {
  if (mode == BT_SCAN_OFF) {
    discovery.requested = false;
    return discovery.state != BT_MISSING;
  }
  struct results *results = results_for(mode);
  if (!results || (discovery.state != BT_IDLE && discovery.state != BT_FAILED))
    return false;
  results->count = 0;
  discovery.mode = mode;
  discovery.phase = RESET;
  discovery.inquiry_mode = 2;
  discovery.requested = true;
  discovery.failed = false;
  discovery.state = BT_STARTING;
  return true;
}
unsigned usb_bluetooth_peers(enum bluetooth_scan_mode mode,
                             struct bluetooth_peer *out, unsigned capacity) {
  struct results *results = results_for(mode);
  if (!results) return 0;
  unsigned count = results->count < capacity ? results->count : capacity;
  for (unsigned n = 0; n < count; n++) out[n] = results->entries[n].peer;
  return count;
}
static bool address_matches(const struct bluetooth_peer *peer,
                            unsigned type, const uint8_t address[6]) {
  return peer->address_type == type &&
         !__builtin_memcmp(peer->address, address, sizeof(peer->address));
}
unsigned bluetooth_discovery_hid(const uint8_t address[6]) {
  for (unsigned n = 0; n < discovery.classic.count; n++) {
    const struct result *result = &discovery.classic.entries[n];
    if (address_matches(&result->peer, 0, address))
      return result->hid;
  }
  return 0;
}
bool bluetooth_discovery_page(const uint8_t address[6], uint8_t *repetition,
                              uint16_t *offset) {
  for (unsigned n = 0; n < discovery.classic.count; n++) {
    const struct result *result = &discovery.classic.entries[n];
    if (address_matches(&result->peer, 0, address) && result->repetition <= 2 &&
        (uint32_t)(clock_ticks() - result->peer.last_seen) < 6000) {
      *repetition = result->repetition;
      *offset = result->offset | 0x8000;
      return true;
    }
  }
  return false;
}
static struct result *record_peer(struct results *results, unsigned type,
                                  const uint8_t address[6], int8_t rssi) {
  uint32_t now = clock_ticks();
  unsigned index = 0;
  while (index < results->count &&
         !address_matches(&results->entries[index].peer, type, address))
    index++;
  if (index == results->count) {
    if (results->count < PEER_LIMIT) results->count++;
    else {
      index = 0;
      for (unsigned n = 1; n < results->count; n++)
        if ((uint32_t)(now - results->entries[n].peer.last_seen) >
            (uint32_t)(now - results->entries[index].peer.last_seen))
          index = n;
    }
    memset(&results->entries[index], 0, sizeof(results->entries[index]));
    results->entries[index].peer.rssi = 127;
  }
  struct result *result = &results->entries[index];
  struct bluetooth_peer *peer = &result->peer;
  peer->address_type = type;
  memcpy(peer->address, address, sizeof(peer->address));
  if (rssi != 127) peer->rssi = rssi;
  peer->last_seen = now;
  return result;
}
static void report_name(struct bluetooth_peer *peer, const uint8_t *data,
                        unsigned size) {
  while (size) {
    unsigned field = data[0];
    if (!field || field >= size) return;
    if (field > 1 && (data[1] == 9 || (data[1] == 8 && !peer->name[0]))) {
      unsigned length = field - 1;
      if (length >= sizeof(peer->name)) length = sizeof(peer->name) - 1;
      for (unsigned n = 0; n < length; n++) {
        uint8_t c = data[2 + n];
        peer->name[n] = c >= 32 && c < 127 ? c : '?';
      }
      peer->name[length] = 0;
    }
    data += field + 1;
    size -= field + 1;
  }
}
static void le_report(const uint8_t *data, unsigned size) {
  if (size < 2 || data[0] != 2) return;
  unsigned count = data[1];
  data += 2;
  size -= 2;
  while (count-- && size >= 10) {
    unsigned bytes = data[8];
    if (bytes > size - 10) return;
    struct result *result = record_peer(&discovery.le, data[1], data + 2,
                                        (int8_t)data[9 + bytes]);
    report_name(&result->peer, data + 9, bytes);
    data += bytes + 10;
    size -= bytes + 10;
  }
}
static uint8_t peripheral_class(const uint8_t *cod) {
  return (cod[1] & 0x1f) == 5 && !(cod[0] & 3) ? cod[0] & 0xc0 : 0;
}
static void classic_report(unsigned code, const uint8_t *data, unsigned size) {
  if (!size || !data[0]) return;
  unsigned count = *data++;
  size--;
  if (code == HCI_EXTENDED_INQUIRY) {
    if (count != 1 || size != 254) return;
    struct result *result = record_peer(&discovery.classic, 0, data, (int8_t)data[13]);
    result->repetition = data[6];
    result->hid = peripheral_class(data + 8);
    result->offset = data[11] | (data[12] << 8);
    report_name(&result->peer, data + 14, 240);
    return;
  }
  unsigned stride = 14;
  /* Older controllers include Page Scan Mode in RSSI results. */
  if (code == HCI_INQUIRY_RSSI && size == count * 15) stride = 15;
  if (size != count * stride) return;
  for (unsigned n = 0; n < count; n++, data += stride) {
    int8_t rssi = code == HCI_INQUIRY_RSSI ? (int8_t)data[stride - 1] : 127;
    unsigned offset = stride - (code == HCI_INQUIRY_RSSI ? 3 : 2);
    struct result *result = record_peer(&discovery.classic, 0, data, rssi);
    result->repetition = data[6];
    result->hid = peripheral_class(data + offset - 3);
    result->offset = data[offset] | (data[offset + 1] << 8);
  }
}
static void finish(bool failed) {
  discovery.state = failed ? BT_FAILED : BT_IDLE;
  discovery.pending = 0;
  discovery.requested = false;
}
static void command_result(unsigned code, unsigned opcode, unsigned status) {
  if (opcode != discovery.pending ||
      (opcode == HCI_INQUIRY ? code != HCI_COMMAND_STATUS
                             : code != HCI_COMMAND_COMPLETE))
    return;
  discovery.pending = 0;
  if (discovery.state == BT_STOPPING) {
    /* Inquiry Complete may race a cancel that was already sent to USB. */
    finish(discovery.failed || (status && !(opcode == HCI_INQUIRY_CANCEL &&
                                           status == 0x0c)));
  } else if (opcode == HCI_INQUIRY_MODE &&
             (status == 0x01 || status == 0x11 || status == 0x12)) {
    if (!--discovery.inquiry_mode) discovery.phase = ENABLE;
  } else if (status) {
    finish(true);
  } else if (discovery.phase == ENABLE) {
    discovery.state = BT_SCANNING;
    discovery.deadline = clock_ticks() + INQUIRY_LENGTH * 128 + COMMAND_TIMEOUT;
  } else {
    discovery.phase++;
  }
}
void bluetooth_discovery_event(const uint8_t *event, unsigned size) {
  if (size < 2 || event[1] != size - 2) return;
  unsigned code = event[0];
  if (discovery.pending && size >= 6) {
    if (code == HCI_COMMAND_COMPLETE)
      command_result(code, event[3] | (event[4] << 8), event[5]);
    else if (code == HCI_COMMAND_STATUS)
      command_result(code, event[4] | (event[5] << 8), event[2]);
  }
  if (discovery.mode == BT_SCAN_CLASSIC && code == HCI_INQUIRY_COMPLETE &&
      size == 3 && (discovery.state == BT_SCANNING || discovery.state == BT_STOPPING)) {
    discovery.failed |= event[2] != 0;
    if (!discovery.pending) finish(discovery.failed);
    return;
  }
  if (discovery.state != BT_SCANNING) return;
  if (discovery.mode == BT_SCAN_LE && code == HCI_LE_META)
    le_report(event + 2, size - 2);
  else if (discovery.mode == BT_SCAN_CLASSIC &&
           (code == HCI_INQUIRY_RESULT || code == HCI_INQUIRY_RSSI ||
            code == HCI_EXTENDED_INQUIRY))
    classic_report(code, event + 2, size - 2);
}
void bluetooth_discovery_poll(bool (*send)(uint8_t *command, unsigned size)) {
  uint32_t now = clock_ticks();
  if (discovery.pending) {
    if ((int32_t)(now - discovery.deadline) >= 0) finish(true);
    return;
  }
  bool classic = discovery.mode == BT_SCAN_CLASSIC;
  if (discovery.state == BT_SCANNING) {
    if (classic && (int32_t)(now - discovery.deadline) >= 0) discovery.failed = true;
    if (discovery.requested && !discovery.failed) return;
    discovery.state = BT_STOPPING;
  }
  unsigned opcode, length = 0;
  uint8_t command[11] = {0};
  if (discovery.state == BT_STOPPING) {
    opcode = classic ? HCI_INQUIRY_CANCEL : HCI_LE_SCAN_ENABLE;
    if (!classic) length = 2;
  } else if (discovery.state != BT_STARTING) {
    return;
  } else if (!discovery.requested) {
    finish(false);
    return;
  } else if (discovery.phase == RESET) {
    opcode = HCI_RESET;
  } else if (discovery.phase == EVENT_MASK) {
    opcode = HCI_EVENT_MASK;
    length = 8;
    if (classic) {
      command[3] = 0x03; /* Inquiry Complete and Inquiry Result */
      command[7] = 0x02; /* Inquiry Result with RSSI */
      command[8] = 0x40; /* Extended Inquiry Result */
    } else {
      command[4] = 0x60;
      command[10] = 0x20; /* LE Meta Event */
    }
  } else if (discovery.phase == PARAMETERS && classic) {
    opcode = HCI_INQUIRY_MODE;
    length = 1;
    command[3] = discovery.inquiry_mode;
  } else if (discovery.phase == PARAMETERS) {
    opcode = HCI_LE_SCAN_PARAMETERS;
    length = 7;
    command[4] = 0x60;
    command[6] = 0x30;
  } else if (classic) {
    opcode = HCI_INQUIRY;
    length = 5;
    command[3] = 0x33;
    command[4] = 0x8b;
    command[5] = 0x9e;
    command[6] = INQUIRY_LENGTH;
  } else {
    opcode = HCI_LE_SCAN_ENABLE;
    length = 2;
    command[3] = 1;
  }
  command[0] = opcode;
  command[1] = opcode >> 8;
  command[2] = length;
  discovery.pending = opcode;
  discovery.deadline = now + COMMAND_TIMEOUT;
  if (!send(command, length + 3) && discovery.pending == opcode) finish(true);
}
