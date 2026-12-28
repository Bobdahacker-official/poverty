#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "brcm_usb.h"
#include "brcm_wifi.h"

static const uint8_t open_bssid[] = {0x02, 0x34, 0x56, 0x78, 0x9a, 0xb0};
static const uint8_t wpa_bssid[] = {0x02, 0x34, 0x56, 0x78, 0x9a, 0xb1};
static const uint8_t rsn_ie[] = {
  48, 20, 1, 0, 0, 0x0f, 0xac, 4, 1, 0, 0, 0x0f, 0xac, 4,
  1, 0, 0, 0x0f, 0xac, 2, 0, 0
};
static const char passphrase[] = "synthetic passphrase";
static bool attached = true, radio_up, supplicant, fail_join, legacy_join;
static unsigned starts, aborts, disassociations, pmk_sets, pmk_clears, joins;
static uint16_t sync_id;
static uint32_t ticks;
static char console[8192];
static unsigned used;
static const char *key_file_content = passphrase;

static uint16_t get16(const uint8_t *p) {
  return p[0] | (uint16_t)p[1] << 8;
}
static uint32_t get32(const uint8_t *p) {
  return get16(p) | (uint32_t)get16(p + 2) << 16;
}
static void put16(uint8_t *p, uint16_t value) {
  p[0] = value;
  p[1] = value >> 8;
}
static void put32(uint8_t *p, uint32_t value) {
  put16(p, value);
  put16(p + 2, value >> 16);
}
static void putbe32(uint8_t *p, uint32_t value) {
  for (unsigned i = 0; i < 4; i++) p[i] = value >> (24 - i * 8);
}

void console_putc(char c) {
  assert(used + 1 < sizeof(console));
  console[used++] = c;
  console[used] = 0;
}
void console_write(const char *s) { while (*s) console_putc(*s++); }
void print_uint(uint32_t number) {
  char buffer[16];
  snprintf(buffer, sizeof(buffer), "%u", number);
  console_write(buffer);
}
uint32_t clock_ticks(void) { return ticks; }
int fs_read(const char *path, void *buffer, uint32_t capacity) {
  if (strcmp(path, "my key")) return -2;
  unsigned length = strlen(key_file_content);
  if (length > capacity) return -27;
  memcpy(buffer, key_file_content, length);
  return length;
}
bool brcm_usb_attached(void) { return attached; }
int brcm_usb_start(void) {
  if (!attached) return -19;
  starts++;
  return 0;
}
int brcm_usb_dcmd(uint32_t command, bool set, void *payload, unsigned size) {
  uint8_t *data = payload;
  assert(attached);
  if (!set) {
    assert(command == 262 && size == 27 && !strcmp(payload, "event_msgs"));
    memset(data, 0, size);
    data[15] = 0x10;
    return 16;
  }
  switch (command) {
  case 2:
    assert(size == 4 && !get32(data) && !radio_up);
    radio_up = true;
    break;
  case 3:
    assert(size == 4 && !get32(data) && radio_up);
    radio_up = false;
    break;
  case 20:
    assert(radio_up && size == 4 && get32(data) == 1);
    break;
  case 22:
    assert(radio_up && size == 4 && !get32(data));
    if (legacy_join) return -23;
    break;
  case 26:
    assert(legacy_join && size == 48 && get32(data) == 4);
    assert(!memcmp(data + 4, "Cafe", 4) && !memcmp(data + 36, open_bssid, 6));
    joins++;
    break;
  case 50:
    assert(radio_up && size == 68 && get32(data + 60) == 1);
    assert(get16(data + 64) == 0xffff);
    aborts++;
    break;
  case 52:
    assert(radio_up && size == 12 && get32(data) == 3);
    disassociations++;
    break;
  case 86:
    assert(radio_up && size == 4 && !get32(data));
    break;
  case 185:
  case 187:
    assert(radio_up && size == 4 && get32(data) == 40);
    break;
  case 263: {
    unsigned name = strlen(payload) + 1;
    size -= name;
    if (!strcmp(payload, "event_msgs")) {
      assert(size == 16 && data[name] == 0x61 && data[name + 1] == 0x10);
      assert(data[name + 2] == 9 && data[name + 5] == 0x40);
      assert(data[name + 8] == 0x20 && data[name + 15] == 0x10);
    } else if (!strcmp(payload, "mpc"))
      assert(size == 4 && get32(data + name) <= 1);
    else if (!strcmp(payload, "escan")) {
      const uint8_t *params = data + name;
      assert(radio_up && size == 72 && get32(params) == 1);
      assert(get16(params + 4) == 1);
      assert(params[44] == 0xff && params[49] == 0xff && params[50] == 2);
      assert(get32(params + 52) == UINT32_MAX && get32(params + 64) == UINT32_MAX);
      assert(!get32(params + 68));
      sync_id = get16(params + 6);
      assert(sync_id);
    } else if (!strcmp(payload, "wpaie")) {
      if (size) assert(size == sizeof(rsn_ie) && !memcmp(data + name, rsn_ie, size));
    } else if (!strcmp(payload, "sup_wpa")) {
      assert(size == 4 && get32(data + name) <= 1);
      supplicant = get32(data + name) != 0;
    } else if (!strcmp(payload, "wpa_auth"))
      assert(size == 4 && (get32(data + name) == 0 || get32(data + name) == 0x80));
    else if (!strcmp(payload, "wsec"))
      assert(size == 4 && (get32(data + name) == 0 || get32(data + name) == 4));
    else if (!strcmp(payload, "auth"))
      assert(size == 4 && !get32(data + name));
    else if (!strcmp(payload, "join")) {
      const uint8_t *params = data + name;
      const char *ssid = supplicant ? "Home" : "Cafe";
      const uint8_t *bssid = supplicant ? wpa_bssid : open_bssid;
      assert(radio_up && size == 68 && get32(params) == 4);
      assert(!memcmp(params + 4, ssid, 4) && params[36] == 0xff);
      assert(get32(params + 40) == UINT32_MAX && get32(params + 52) == UINT32_MAX);
      assert(!memcmp(params + 56, bssid, 6) && !get32(params + 64));
      if (fail_join) return -2;
      if (legacy_join) return -23;
      joins++;
    } else assert(false);
    break;
  }
  case 268: {
    assert(size == 70 && get16(data + 2) == 1);
    unsigned length = get16(data);
    if (length) {
      assert(supplicant && length == strlen(passphrase));
      assert(!memcmp(data + 4, passphrase, length));
      pmk_sets++;
    } else pmk_clears++;
    for (unsigned i = 4 + length; i < size; i++) assert(!data[i]);
    break;
  }
  default: assert(false);
  }
  return 0;
}

static void event_header(uint8_t *frame, unsigned type, unsigned status,
                         unsigned flags, unsigned length) {
  memset(frame, 0, 72);
  frame[12] = 0x88;
  frame[13] = 0x6c;
  frame[14] = 0x80;
  frame[15] = 1;
  frame[20] = 0x10;
  frame[21] = 0x18;
  frame[23] = 1;
  frame[25] = 2;
  frame[27] = flags;
  putbe32(frame + 28, type);
  putbe32(frame + 32, status);
  putbe32(frame + 44, length);
}

static void link_event(unsigned type, unsigned status, unsigned flags,
                       const uint8_t *bssid) {
  uint8_t frame[72];
  event_header(frame, type, status, flags, 0);
  memcpy(frame + 48, bssid, 6);
  brcm_wifi_event(frame, sizeof(frame));
}
static void scan_result(const uint8_t *bssid, const char *ssid, bool wpa,
                        uint16_t scan, int16_t rssi, bool bad_ie) {
  uint8_t frame[72 + 12 + 128 + sizeof(rsn_ie)] = {0};
  unsigned bss_size = 128 + (wpa ? sizeof(rsn_ie) : 0);
  event_header(frame, 69, 8, 0, 12 + bss_size);
  uint8_t *data = frame + 72;
  put32(data, 12 + bss_size);
  put32(data + 4, 109);
  put16(data + 8, scan);
  put16(data + 10, 1);

  uint8_t *bss = data + 12;
  put32(bss, 109);
  put32(bss + 4, bss_size);
  memcpy(bss + 8, bssid, 6);
  put16(bss + 16, 1 | (wpa ? 0x10 : 0));
  bss[18] = strlen(ssid);
  memcpy(bss + 19, ssid, bss[18]);
  put16(bss + 72, 0x1806);
  put16(bss + 78, (uint16_t)rssi);
  put16(bss + 116, 128);
  if (wpa) {
    put32(bss + 120, sizeof(rsn_ie) + (bad_ie ? 1 : 0));
    memcpy(bss + 128, rsn_ie, sizeof(rsn_ie));
  }
  brcm_wifi_event(frame, 72 + 12 + bss_size);
}
static void scan_complete(unsigned status, uint16_t scan) {
  uint8_t frame[72 + 12] = {0};
  event_header(frame, 69, status, 0, 12);
  put32(frame + 72, 12);
  put16(frame + 80, scan);
  brcm_wifi_event(frame, sizeof(frame));
}
static void command(const char *input, const char *expected) {
  used = 0;
  console[0] = 0;
  brcm_wifi_command(input);
  assert(strstr(console, expected));
  assert(!strstr(console, passphrase));
}

int main(void) {
  attached = false;
  command("status", "No supported");
  command("scan", "error 19");
  attached = true;
  command("scan", "started");
  command("list", "in progress");
  command("scan", "error 16");
  assert(starts == 1);
  scan_result(open_bssid, "Stale", false, sync_id + 1, -35, false);
  scan_result(open_bssid, "Cafe", false, sync_id, -41, false);
  scan_result(wpa_bssid, "Bad", true, sync_id, -50, true);
  scan_result(wpa_bssid, "Home", true, sync_id, -50, false);
  scan_result(open_bssid, "", false, sync_id, -38, false);
  scan_complete(0, sync_id + 1);
  command("list", "in progress");
  scan_complete(0, sync_id);
  brcm_wifi_poll();
  command("list", "1  \"Cafe\"");
  assert(strstr(console, "2  \"Home\"") && strstr(console, "-38 dBm"));
  assert(!strstr(console, "Stale") && !strstr(console, "Bad"));
  command("join 2", "requires a key file");
  command("join 2 missing", "error 2");
  key_file_content = "invalid";
  command("join 2 my key", "error 22");
  key_file_content = "synthetic passphrase\r\n";
  command("join 2 my key", "started");
  link_event(16, 0, 1, wpa_bssid);
  link_event(0, 0, 0, open_bssid);
  link_event(0, 0, 0, wpa_bssid);
  assert(!brcm_wifi_connected() && pmk_sets == 1);
  link_event(46, 6, 0, wpa_bssid);
  assert(brcm_wifi_connected());
  command("status", "connected to \"Home\"");
  link_event(16, 0, 0, wpa_bssid);
  assert(!brcm_wifi_connected());
  brcm_wifi_poll();
  assert(!supplicant && pmk_clears == 1);

  fail_join = true;
  command("join 2 my key", "error 2");
  assert(!brcm_wifi_connected() && !supplicant && pmk_clears == 2);
  fail_join = false;
  command("join 2 my key", "started");
  link_event(46, 6, 0, wpa_bssid);
  assert(!brcm_wifi_connected());
  link_event(0, 0, 0, wpa_bssid);
  assert(brcm_wifi_connected());
  command("disconnect", "disconnected");
  assert(!brcm_wifi_connected() && !supplicant && disassociations == 1);

  legacy_join = true;
  command("join 1", "started");
  link_event(0, 0, 0, open_bssid);
  assert(brcm_wifi_connected() && joins == 3);
  command("off", "radio off");
  assert(!brcm_wifi_connected() && !radio_up);

  ticks = UINT32_MAX - 100;
  command("scan", "started");
  ticks += 2001;
  brcm_wifi_poll();
  assert(aborts == 1);
  command("status", "scan timed out");
  command("scan", "started");
  scan_result(open_bssid, "Cafe", false, sync_id, -30, false);
  scan_complete(0, sync_id);
  brcm_wifi_poll();
  command("join 1", "started");
  ticks += 3001;
  brcm_wifi_poll();
  command("status", "join timed out");
  assert(!brcm_wifi_connected() && disassociations == 2);
  brcm_wifi_detached();
  attached = radio_up = false;
  command("status", "No supported");

  puts("PASS Broadcom station: firmware scan, open/WPA2 join, deadlines, and recovery");
  return 0;
}
