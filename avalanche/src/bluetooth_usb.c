#include "bluetooth_usb.h"

static unsigned read16(const uint8_t *p) { return p[0] | (p[1] << 8); }
static unsigned read32(const uint8_t *p) { return read16(p) | (read16(p + 2) << 16); }

/* Interfaces with vendor class codes known to carry legacy USB HCI. */
static bool vendor_interface(unsigned vendor, unsigned product, const uint8_t *d) {
  if (d[5] != 0xff) return false;
  if (vendor == 0x05ac && d[2] == 2 && d[6] == 1 && d[7] == 1) return true;
  if (d[2]) return false;
  static const struct { uint16_t vendor, product; } ids[] = {
      {0x0a5c, 0x21e1}, {0x05ac, 0x8213}, {0x05ac, 0x8215}, {0x05ac, 0x8218},
      {0x05ac, 0x821a}, {0x05ac, 0x821b}, {0x05ac, 0x821f}, {0x05ac, 0x8281},
      {0x04bf, 0x030a}, {0x044e, 0x3001}, {0x044e, 0x3002}, {0x0bdb, 0x1002},
      {0x0c10, 0x0000}, {0x0bda, 0x8771}, {0x2357, 0x0604}, {0x0b05, 0x190e},
      {0x2550, 0x8761}, {0x6655, 0x8771}, {0x7392, 0xc611}, {0x2b89, 0x8761}
  };
  for (unsigned i = 0; i < sizeof(ids) / sizeof(ids[0]); i++)
    if (ids[i].vendor == vendor && ids[i].product == product) return true;
  return false;
}
static bool hci_class(unsigned type, unsigned subclass, unsigned protocol) {
  return type == 0xe0 && subclass == 1 && protocol == 1;
}
bool bluetooth_usb_parse(const uint8_t *descriptor, unsigned size,
                         unsigned device_class, unsigned device_subclass,
                         unsigned device_protocol, unsigned vendor,
                         unsigned product, struct bluetooth_usb_config *config) {
  if (size < 9 || descriptor[0] < 9 || descriptor[1] != 2 || !descriptor[5] ||
      read16(descriptor + 2) != size) return false;
  struct bluetooth_usb_config pending = {0}, best = {0};
  bool standalone = hci_class(device_class, device_subclass, device_protocol);
  bool csr = vendor == 0x0a12 && product == 1;
  unsigned score = 0, best_score = 0, endpoints = 0;
  for (unsigned at = descriptor[0]; at <= size;) {
    bool end = at == size;
    const uint8_t *d = descriptor + at;
    if (!end && (size - at < 2 || d[0] < 2 || d[0] > size - at)) return false;
    if (end || d[1] == 4) {
      if (score > best_score && endpoints == 3 && pending.interrupt &&
          pending.input && pending.output) {
        best = pending;
        best_score = score;
      }
      if (end) break;
      if (d[0] < 9) return false;
      pending = (struct bluetooth_usb_config){.configuration = descriptor[5],
                                               .interface = d[2]};
      score = endpoints = 0;
      if (!d[3] && d[4] == 3) {
        if (hci_class(d[5], d[6], d[7])) score = 3;
        else if (standalone && !d[2] && (d[5] == 0 || d[5] == 0xff)) score = 2;
        else if (vendor_interface(vendor, product, d)) score = 1;
      }
      pending.request_type = !standalone && (score == 3 || d[2]) ? 0x21 : 0x20;
    } else if (d[1] == 5 && score) {
      if (d[0] < 7) return false;
      unsigned type = d[3] & 3, number = d[2] & 15, packet = read16(d + 4) & 0x7ff;
      if (!number || (d[2] & 0x70) || !packet || packet > 1024) return false;
      if (type == 3 && (d[2] & 0x80) && !pending.interrupt && d[6]) {
        pending.interrupt = number;
        pending.interrupt_packet = packet;
        pending.interrupt_transfer = csr && packet < 257 ? packet : 257;
        pending.interval = d[6];
        endpoints++;
      } else if (type == 2 && (d[2] & 0x80) && !pending.input) {
        pending.input = number;
        pending.input_packet = packet;
        endpoints++;
      } else if (type == 2 && !(d[2] & 0x80) && !pending.output) {
        pending.output = number;
        pending.output_packet = packet;
        endpoints++;
      } else {
        score = 0;
      }
      if (pending.interrupt && pending.interrupt == pending.input) score = 0;
    }
    at += d[0];
  }
  if (!best_score) return false;
  best.vendor = vendor;
  best.product = product;
  *config = best;
  return true;
}

struct part { const uint8_t *start, *end; };
static unsigned part_size(struct part part) {
  return (uintptr_t)part.end - (uintptr_t)part.start;
}
#define DECLARE(name) extern const uint8_t name##_start[], name##_end[]
DECLARE(rtl8723a_fw); DECLARE(rtl8723b_fw); DECLARE(rtl8723d_fw);
DECLARE(rtl8761a_fw); DECLARE(rtl8761bu_fw);
DECLARE(rtl8821a_fw); DECLARE(rtl8821c_fw);
DECLARE(rtl8822b_fw); DECLARE(rtl8822cu_fw);
DECLARE(rtl8851bu_fw); DECLARE(rtl8852au_fw); DECLARE(rtl8852bu_fw);
DECLARE(rtl8852cu_fw_v2); DECLARE(rtl8852btu_fw); DECLARE(rtl8922au_fw);
DECLARE(rtl8761bu_config); DECLARE(rtl8821c_config);
DECLARE(rtl8822b_config); DECLARE(rtl8922au_config);
#define PART(name) {name##_start, name##_end}

static const struct profile {
  uint16_t subversion;
  uint8_t revision, version, project;
  struct part firmware, config;
} profiles[] = {
    {0x1200, 0x0b, 6, 0, PART(rtl8723a_fw), {0}},
    {0x8723, 0x0b, 6, 1, PART(rtl8723b_fw), {0}},
    {0x8723, 0x0d, 8, 9, PART(rtl8723d_fw), PART(rtl8821c_config)},
    {0x8761, 0x0a, 6, 3, PART(rtl8761a_fw), PART(rtl8761bu_config)},
    {0x8761, 0x0b, 10, 14, PART(rtl8761bu_fw), PART(rtl8761bu_config)},
    {0x8821, 0x0a, 6, 2, PART(rtl8821a_fw), PART(rtl8821c_config)},
    {0x8821, 0x0c, 8, 10, PART(rtl8821c_fw), PART(rtl8821c_config)},
    {0x8822, 0x0b, 7, 8, PART(rtl8822b_fw), PART(rtl8822b_config)},
    {0x8822, 0x0c, 10, 13, PART(rtl8822cu_fw), PART(rtl8761bu_config)},
    {0x8851, 0x0b, 12, 36, PART(rtl8851bu_fw), PART(rtl8761bu_config)},
    {0x8852, 0x0a, 11, 18, PART(rtl8852au_fw), PART(rtl8761bu_config)},
    {0x8852, 0x0b, 11, 20, PART(rtl8852bu_fw), PART(rtl8761bu_config)},
    {0x8852, 0x0c, 12, 25, PART(rtl8852cu_fw_v2), PART(rtl8761bu_config)},
    {0x8852, 0x87, 12, 47, PART(rtl8852btu_fw), PART(rtl8761bu_config)},
    {0x8922, 0x0a, 12, 44, PART(rtl8922au_fw), PART(rtl8922au_config)},
};
enum { RTL_FRAGMENT = 252, RTL_PARTS = 32 };
struct image {
  struct { const uint8_t *data; unsigned size, priority; } parts[RTL_PARTS];
  unsigned count;
};
static bool add_part(struct image *image, const uint8_t *data, unsigned size,
                     unsigned priority) {
  if (!size) return true;
  if (image->count == RTL_PARTS) return false;
  unsigned at = image->count++;
  while (at && image->parts[at - 1].priority >= priority) {
    image->parts[at] = image->parts[at - 1];
    at--;
  }
  image->parts[at].data = data;
  image->parts[at].size = size;
  image->parts[at].priority = priority;
  return true;
}
/* epatch extension records are stored as payload, length, then opcode. */
static unsigned patch_end(const uint8_t *data, unsigned size, unsigned header,
                          unsigned wanted_project) {
  if (size < header + 8 || __builtin_memcmp(data + size - 4, "\x51\x04\xfd\x77", 4))
    return 0;
  unsigned end = size - 4;
  bool found = false;
  while (end > header) {
    unsigned code = data[--end];
    if (code == 255) return found ? end : 0;
    if (end == header) return 0;
    unsigned length = data[--end];
    if (!length || length > end - header) return 0;
    end -= length;
    if (!code && length == 1) {
      if (data[end] != wanted_project) return 0;
      found = true;
    }
  }
  return 0;
}
static bool patch_v1(struct image *image, const struct profile *profile, unsigned rom) {
  const uint8_t *data = profile->firmware.start;
  unsigned end = patch_end(data, part_size(profile->firmware), 14, profile->project);
  if (end < 14) return false;
  unsigned count = read16(data + 12);
  if (count > (end - 14) / 8) return false;
  for (unsigned i = 0; i < count; i++) {
    if (read16(data + 14 + i * 2) != rom + 1) continue;
    unsigned length = read16(data + 14 + (count + i) * 2);
    unsigned start = read32(data + 14 + count * 4 + i * 4);
    if (length < 4 || start < 14 + count * 8 || start > end || length > end - start)
      return false;
    return add_part(image, data + start, length - 4, 0) &&
           add_part(image, data + 8, 4, 1);
  }
  return false;
}
static bool patch_sections(struct image *image, const uint8_t *data, unsigned size,
                           unsigned rom, unsigned opcode, unsigned selector) {
  if (size < 4) return false;
  unsigned count = read16(data);
  data += 4;
  size -= 4;
  for (unsigned i = 0; i < count; i++) {
    if (size < 8) return false;
    unsigned length = read32(data + 4);
    if (length > size - 8) return false;
    if (data[0] == rom + 1 && (opcode != 3 || data[2] == selector) &&
        !add_part(image, data + 8, length, data[1])) return false;
    data += 8 + length;
    size -= 8 + length;
  }
  return true;
}
static bool patch_v2(struct image *image, const struct profile *profile, unsigned rom,
                     bluetooth_hci_exchange exchange) {
  const uint8_t *data = profile->firmware.start;
  unsigned end = patch_end(data, part_size(profile->firmware), 20, profile->project);
  const uint8_t address[] = {0x10, 0xa4, 0x0d, 0, 0xb0};
  uint8_t reply[3];
  if (end < 20 || !exchange(0xfc61, address, sizeof(address), reply, sizeof(reply)))
    return false;
  unsigned sections = read32(data + 16), at = 20;
  for (unsigned i = 0; i < sections; i++) {
    if (end - at < 8) return false;
    unsigned opcode = read32(data + at), size = read32(data + at + 4);
    at += 8;
    if (size > end - at) return false;
    if ((opcode == 1 || opcode == 2 || (opcode == 3 && reply[1])) &&
        !patch_sections(image, data + at, size, rom, opcode, reply[1])) return false;
    at += size;
  }
  return image->count != 0;
}
static bool download(const struct image *image, bluetooth_hci_exchange exchange) {
  uint8_t fragment[RTL_FRAGMENT + 1], reply[2];
  unsigned part = 0, offset = 0, index = 0;
  for (;;) {
    unsigned used = 0;
    while (part < image->count && used < RTL_FRAGMENT) {
      unsigned count = image->parts[part].size - offset;
      if (count > RTL_FRAGMENT - used) count = RTL_FRAGMENT - used;
      memcpy(fragment + 1 + used, image->parts[part].data + offset, count);
      used += count;
      offset += count;
      if (offset == image->parts[part].size) {
        part++;
        offset = 0;
      }
    }
    /* Even an exact multiple ends with a final fragment carrying an empty payload. */
    bool last = used < RTL_FRAGMENT;
    fragment[0] = index | (last ? 0x80 : 0);
    if (!exchange(0xfc20, fragment, used + 1, reply, sizeof(reply)) ||
        (reply[1] & 0x7f) != index) return false;
    if (last) return true;
    index = index == 0x7f ? 1 : index + 1;
  }
}
static const struct profile *find_profile(const uint8_t version[9]) {
  if (read16(version + 5) != 0x005d) return NULL;
  for (unsigned n = 0; n < sizeof(profiles) / sizeof(profiles[0]); n++) {
    const struct profile *profile = &profiles[n];
    if (profile->version == version[1] && profile->revision == read16(version + 2) &&
        profile->subversion == read16(version + 7)) return profile;
  }
  return NULL;
}
bool bluetooth_usb_initialize(bluetooth_hci_exchange exchange) {
  uint8_t version[9];
  if (!exchange(0x1001, NULL, 0, version, sizeof(version))) return false;
  const struct profile *profile = find_profile(version);
  if (!profile) return true;
  struct image image = {0};
  const uint8_t *fw = profile->firmware.start;
  unsigned size = part_size(profile->firmware);
  if (!profile->project) {
    if (!size || !add_part(&image, fw, size, 0)) return false;
  } else {
    uint8_t rom[2];
    if (size < 8 || !exchange(0xfc6d, NULL, 0, rom, sizeof(rom))) return false;
    if (!__builtin_memcmp(fw, "Realtech", 8)) {
      if (!patch_v1(&image, profile, rom[1])) return false;
    } else if (!__builtin_memcmp(fw, "RTBTCore", 8)) {
      if (!patch_v2(&image, profile, rom[1], exchange)) return false;
    } else {
      return false;
    }
  }
  if (profile->config.start && !add_part(&image, profile->config.start,
                                        part_size(profile->config), 256))
    return false;
  return download(&image, exchange) &&
         exchange(0x1001, NULL, 0, version, sizeof(version)) && !find_profile(version);
}
