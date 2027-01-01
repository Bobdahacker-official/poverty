/* Deterministic USB host and authenticator for the real station code.
 * Known answers generated independently with Python hashlib.pbkdf2_hmac,
 * hmac.digest and cryptography.hazmat.primitives.keywrap.aes_key_wrap.
 * SSID IEEE, PSK password, SNonce 01..20, ANonce 21..40. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "rndis_wlan.h"
#include "usb.h"

static const uint8_t ap[] = {2,17,34,51,68,85}, mac[] = {2,170,187,204,221,238};
static const uint8_t rsn[] = {
  48,20,1,0, 0,15,172,4, 1,0,0,15,172,4, 1,0,0,15,172,2, 0,0
};
static uint8_t config[] = {
  9,2,62,0,2,1,0,128,100,
  9,4,3,0,1,2,2,255,0, 5,36,6,3,4, 7,5,129,3,8,0,4,
  9,4,4,0,0,10,0,0,0,
  9,4,4,1,2,10,0,0,0, 7,5,130,2,64,0,0, 7,5,3,2,64,0,0
};
static uint32_t ticks = 0xffffff00u, medium, oid, request, id;
static unsigned used, notifications, keepalives, list_reads, key_count, seen, sent;
static unsigned filter, auth, privacy, encryption;
static bool joined, stale, rng, empty, invalid_offset, reject_key;
static char console[4096];
static uint8_t receive_data[4096], sent_data[2048];
static unsigned receive_size, sent_size;
static uint32_t get(const uint8_t *p) {
  return p[0] | (unsigned)p[1] << 8 | (unsigned)p[2] << 16 | (unsigned)p[3] << 24;
}
static void put(uint8_t *p, unsigned n) {
  for (unsigned i = 0; i < 4; i++) p[i] = n >> (8 * i);
}
static unsigned hex(uint8_t *p, const char *s) {
  unsigned i = 0;
  for (; *s; i++, s += 2) assert(sscanf(s, "%2hhx", p + i) == 1);
  return i;
}
static void check_hex(const uint8_t *p, const char *s) {
  uint8_t bytes[64];
  unsigned n = hex(bytes, s);
  assert(!memcmp(p, bytes, n));
}
void console_putc(char c) {
  assert(used + 1 < sizeof(console));
  console[used++] = c;
  console[used] = 0;
}
void console_write(const char *s) { while (*s) console_putc(*s++); }
void print_uint(uint32_t n) {
  char text[16];
  snprintf(text, sizeof(text), "%u", n);
  console_write(text);
}
static void command(const char *op, const char *expected) {
  used = 0;
  console[0] = 0;
  rndis_wlan_poll(NULL);
  rndis_wlan_command(op);
  assert(strstr(console, expected));
}
uint32_t clock_ticks(void) { return ticks; }
void sleep_ticks(uint32_t n) {
  ticks += n;
  rndis_wlan_poll(NULL); /* the kernel may service networking during a wait */
}
bool secure_random(void *data, unsigned size) {
  if (!rng) return false;
  for (unsigned i = 0; i < size; i++) ((uint8_t *)data)[i] = i + 1;
  return true;
}
int fs_read(const char *path, void *data, uint32_t size) {
  assert(!strcmp(path, "/key") && size >= 10);
  memcpy(data, "password\r\n", 10);
  return 10;
}

static unsigned networks(uint8_t *data) {
  /* Deliberately wrong item count, records extending past 4096, bad SSID
   * length, then a real open and protected record followed by truncation. */
  put(data, 1);
  if (empty) return 4;
  uint8_t *p = data + 4;
  put(p, 4096);
  put(p + 12, 33);
  p += 4096;
  for (unsigned i = 0; i < 2; i++) {
    unsigned length = i ? 152 : 128;
    put(p, length);
    memcpy(p + 4, ap, 6);
    put(p + 12, 4);
    memcpy(p + 16, i ? "IEEE" : "Cafe", 4);
    put(p + 48, i);
    put(p + 52, -48);
    put(p + 72, 2437000);
    put(p + 92, 1);
    put(p + 112, 12 + (i ? sizeof(rsn) : 0));
    p[126] = 1 | (i << 4);
    if (i) memcpy(p + 128, rsn, sizeof(rsn));
    p += length;
  }
  put(p, 0xffffffff);
  return (unsigned)(p - data) + 4;
}
static void set_value(const uint8_t *p, unsigned n) {
  switch (oid) {
    case 0x1010e: filter = get(p); break;
    case 0xd010108: assert(n == 4 && get(p) == 1); break;
    case 0xd010101: assert(n == 6 && !memcmp(p, ap, 6)); break;
    case 0xd010102:
      assert(n == 36);
      if (get(p) == 32) assert(p[4] == 1 && p[5] == 255);
      else {
        assert(get(p) == 4);
        joined = true;
        if (!memcmp(p + 4, "IEEE", 4))
          assert(auth == 7 && privacy == 1 && encryption == 6);
        else assert(!memcmp(p + 4, "Cafe", 4) && !auth && !privacy && encryption == 1);
      }
      break;
    case 0xd010115: assert(!n); joined = false; break;
    case 0xd010118: auth = get(p); break;
    case 0xd010119: privacy = get(p); break;
    case 0xd01011a: assert(get(p) == 1); break;
    case 0xd01011b: encryption = get(p); break;
    case 0xd01011d:
      assert(n == 48 && get(p) == 48 && get(p + 8) == 16 && !memcmp(p + 12, ap, 6));
      if (get(p + 4) == 0xc0000000u) {
        check_hex(p + 32, "cd3cffa437e19bce62ed49d54fe29db2");
        assert(get(p + 24) == 0);
      } else {
        unsigned index = get(p + 4) & 3;
        assert(get(p + 4) == (0x20000000u | index) && (index == 1 || index == 2));
        assert(get(p + 24) == 41 + index);
        for (unsigned i = 32; i < 48; i++) assert(p[i] == 96 + index);
      }
      key_count++;
      break;
    default: assert(0);
  }
}
int xhci_control_transfer(unsigned slot, uint8_t type, uint8_t code,
                          uint16_t value, uint16_t index, void *buffer, unsigned n) {
  assert(slot == 5 && !value && index == 3);
  uint8_t *p = buffer;
  if (type == 0x21) {
    assert(!code && n >= 12 && get(p + 4) == n);
    if (get(p) == 0x80000008) {
      assert(get(p + 8) == 73 && !get(p + 12));
      keepalives++;
      return n;
    }
    request = get(p);
    id = get(p + 8);
    assert(id);
    if (request == 2) {
      assert(n == 24 && get(p + 12) == 1 && get(p + 20) == 4096);
      notifications = 3;
    } else if (request != 3) {
      assert((request == 4 || request == 5) && n >= 28 && get(p + 16) == n - 28);
      oid = get(p + 12);
      if (n > 28) assert(get(p + 20) == 20);
      if (request == 5) set_value(p + 28, n - 28);
    }
    return n;
  }
  assert(type == 0xa1 && code == 1 && n >= 1024);
  memset(p, 0, n);
  if (notifications) {
    notifications--;
    if (notifications == 2) return 0;
    put(p, notifications ? 8 : request | 0x80000000u);
    put(p + 4, 16);
    put(p + 8, notifications ? 73 : id + 1);
    return 16;
  }
  put(p, request | 0x80000000u);
  put(p + 8, id);
  unsigned size = 16;
  if (request == 2) {
    size = 52;
    put(p + 16, 1);
    put(p + 36, 2048);
  } else if (request == 4) {
    uint8_t *out = p + 24;
    unsigned length = 0;
    switch (oid) {
      case 0x10202: length = 4; put(out, medium); break;
      case 0x1010101: length = 6; memcpy(out, mac, 6); break;
      case 0xd010101:
        length = 6;
        if (joined && !stale) memcpy(out, ap, 6);
        break;
      case 0xd010217:
        assert(n == 16384);
        length = networks(out);
        list_reads++;
        break;
      case 0xd01011f:
        length = 40 + sizeof(rsn);
        put(out, length);
        put(out + 16, sizeof(rsn));
        put(out + 20, 40);
        memcpy(out + 40, rsn, sizeof(rsn));
        break;
      default: assert(0);
    }
    size = 24 + length;
    put(p + 16, length);
    put(p + 20, invalid_offset ? 0xfffffff8 : 16);
  } else if (request == 5 && oid == 0xd01011d && reject_key) put(p + 12, 1);
  put(p + 4, size);
  return size;
}
bool xhci_control(unsigned slot, uint8_t type, uint8_t code, uint16_t value,
                  uint16_t index, void *data, unsigned size) {
  return xhci_control_transfer(slot, type, code, value, index, data, size) >= 0;
}
int xhci_bulk(unsigned slot, unsigned ep, void *data, unsigned n, bool input) {
  assert(slot == 5 && ep == 3 && !input && n <= sizeof(sent_data));
  memcpy(sent_data, data, n);
  assert(get(sent_data) == 1 && get(sent_data + 8) == 36);
  sent_size = get(sent_data + 12);
  assert(sent_size + 44 == get(sent_data + 4));
  assert(n == sent_size + 44 + !((sent_size + 44) % 64));
  sent++;
  return n;
}
int xhci_bulk_in_poll(unsigned slot, unsigned ep, void *dma, unsigned size) {
  assert(slot == 5 && ep == 2 && !((uintptr_t)dma & 4095) && size == 4096);
  unsigned n = receive_size;
  memcpy(dma, receive_data, n);
  receive_size = 0;
  return n;
}
static void receive(const uint8_t *p, uint32_t n) {
  assert(n == 60 && p[12] == 8);
  seen++;
}
static uint8_t *packet(unsigned length) {
  uint8_t *p = receive_data + receive_size;
  receive_size += 44 + length;
  assert(receive_size <= sizeof(receive_data));
  memset(p, 0, 44 + length);
  put(p, 1);
  put(p + 4, 44 + length);
  put(p + 8, 36);
  put(p + 12, length);
  memcpy(p + 44, mac, 6);
  memcpy(p + 50, ap, 6);
  p[56] = 8;
  return p + 44;
}
static void eapol(unsigned flags, unsigned replay, const char *mic, const char *data) {
  unsigned length = strlen(data) / 2;
  uint8_t *p = packet(14 + 99 + length) + 14;
  p[-2] = 0x88;
  p[-1] = 0x8e;
  p[0] = 2;
  p[1] = 3;
  p[3] = 95 + length;
  p[4] = 2;
  p[5] = flags >> 8;
  p[6] = flags;
  p[8] = 16;
  p[16] = replay;
  if (flags & 8) for (unsigned i = 0; i < 32; i++) p[17 + i] = 33 + i;
  if (length) p[65] = 40 + replay;
  hex(p + 81, mic);
  p[98] = length;
  hex(p + 99, data);
  rndis_wlan_poll(receive);
}
static void m3(void) {
  eapol(0x13ca, 2, "523715278d5b0faec1b03eff81f6684f",
         "c67e03824d3512e78a7e693b548501ad17b18aa24b04475535ea37fb"
         "a02ac1f5d83255f6ead40a96ca108a0d37847a4978f5c7672e4900d9");
}
static void group(void) {
  eapol(0x1382, 3, "4b39008fd13674a9e8ef8fd6f05b811a",
        "6836ead64d899f298f7e299fb5d5e2705ee8b4ef007d11ecb67b0f117cf084a5");
}
static void test_keys(void) {
  command("join 2", "requires a key");
  command("join 1 /key", "is open");
  command("join 2 /key", "association started");
  eapol(0x8a, 1, "", "");
  assert(!joined && !rndis_wlan_connected() && !key_count); /* no entropy */
  rng = true;
  command("join 2 /key", "association started");
  packet(60);
  eapol(0x8a, 1, "", "");
  const uint8_t *e = sent_data + 44 + 14;
  assert(sent_size == 14 + 99 + sizeof(rsn) && !seen && !rndis_wlan_connected());
  assert(!memcmp(sent_data + 44, ap, 6) && !memcmp(sent_data + 50, mac, 6));
  check_hex(e + 81, "d8e629e83748e351c3d5af4847dbc7a5");
  assert(!memcmp(e + 99, rsn, sizeof(rsn)));
  unsigned previous = sent;
  eapol(0x13ca, 2, "", "000000000000000000000000000000000000000000000000");
  eapol(0x13ca, 2, "08e1afbbc5552216cf1339755cf18e0f",
        "bcb2fc9a71d73f5236cf0eae69bd9a1e90302bb9fad990654d7c9bdb"
        "ae175bf6f920f45f1d6bae0ca2a249e9d5deede66e487914d2dd144c");
  assert(sent == previous && !key_count && !rndis_wlan_connected());
  m3();
  assert(key_count == 2 && rndis_wlan_connected());
  check_hex(e + 81, "deb7c4ee7544926fd3643756ed2bfd7c");
  m3();
  assert(key_count == 2 && sent == previous + 2);
  group();
  assert(key_count == 3 && sent == previous + 3);
  check_hex(e + 81, "0a1de34bfcf6fc7e4e01e68105b2ec8a");
  group();
  m3();
  assert(key_count == 3 && sent == previous + 4);
  command("disconnect", "disconnected");
  command("join 2 /key", "association started");
  eapol(0x8a, 1, "", "");
  reject_key = true;
  m3();
  assert(!rndis_wlan_connected() && !joined);
}
int main(void) {
  struct rndis_wlan_config cfg;
  assert(!rndis_wlan_match(0x18d1, 0x4ee3));
  assert(rndis_wlan_match(0x13b1, 0x26) && rndis_wlan_match(0x0411, 0x004b));
  config[22] = 7;
  assert(!rndis_wlan_parse(config, sizeof(config), &cfg));
  config[22] = 4;
  assert(!rndis_wlan_parse(config, sizeof(config) - 1, &cfg));
  assert(rndis_wlan_parse(config, sizeof(config), &cfg));
  assert(cfg.data == 4 && cfg.control == 3 && cfg.alternate == 1 &&
         cfg.input == 2 && cfg.output == 3 && cfg.output_packet == 64);
  rndis_wlan_attach(5, 0x13b1, 0x26, &cfg);
  assert(rndis_wlan_attached());
  command("init", "failed"); /* generic Ethernet */
  medium = 1;
  invalid_offset = true;
  command("init", "failed");
  invalid_offset = false;
  command("init", "ready");
  assert(filter == 9 && keepalives == 3);
  command("scan", "scan started");
  empty = true;
  ticks += 300;
  command("list", "in progress");
  assert(list_reads == 1);
  empty = false;
  ticks += 300;
  command("list", "WPA2-PSK/CCMP");
  assert(list_reads == 2 && strstr(console, "channel 6  -48 dBm  open"));
  test_keys();
  command("join 1", "association started");
  command("status", "connected to \"Cafe\"");
  uint8_t address[6], data[84] = {0};
  assert(rndis_wlan_mac(address) && !memcmp(address, mac, 6));
  assert(rndis_wlan_send(data, sizeof(data)) && sent_size == sizeof(data));
  packet(60);
  packet(60);
  rndis_wlan_poll(receive);
  assert(seen == 2);
  packet(60);
  put(receive_data + 8, 0xffffffff);
  rndis_wlan_poll(receive);
  assert(seen == 2);
  stale = true;
  ticks += 150;
  command("status", "link lost");
  assert(!rndis_wlan_send(data, sizeof(data)));
  command("off", "radio off");
  assert(!filter);
  rndis_wlan_detach(5);
  assert(!rndis_wlan_attached());
  puts("PASS RNDIS WLAN descriptors, OIDs, scans, WPA2 EAPOL, rekey, Ethernet and loss");
}
