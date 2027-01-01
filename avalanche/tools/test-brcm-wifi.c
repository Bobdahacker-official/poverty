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
static const char hex_psk[] = "7321cf67cf2122fe0ea7b033faf972b0e0e87587388981739664680f0b5c4bc8";
static const uint8_t expected_pmk[] = {
  0x73, 0x21, 0xcf, 0x67, 0xcf, 0x21, 0x22, 0xfe,
  0x0e, 0xa7, 0xb0, 0x33, 0xfa, 0xf9, 0x72, 0xb0,
  0xe0, 0xe8, 0x75, 0x87, 0x38, 0x89, 0x81, 0x73,
  0x96, 0x64, 0x68, 0x0f, 0x0b, 0x5c, 0x4b, 0xc8,
};
static bool attached = true, radio_up, supplicant, fail_join, legacy_join;
static bool reject_v2, reject_modern_pmk, use_legacy_mask;
static unsigned starts, aborts, disassociations, pmk_sets, pmk_clears, joins;
static unsigned v2_scans, v2_aborts, raw_pmks, raw_attempts, legacy_masks;
static uint16_t sync_id;
static uint32_t ticks, chip = 43236;
static char console[8192];
static unsigned used;
static const char *key_file_content = passphrase;
static uint8_t profile[512];
static int profile_size = -2, mounted = 0;
static char probe_ssid[33];
static unsigned scans, flushes, key_reads;
static bool reenumerate;
static const uint8_t *expected_wpa_bssid = wpa_bssid;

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
uint32_t crc32(const void *p, size_t n) {
  const uint8_t *b = p;
  uint32_t c = ~0u;
  while (n--) {
    c ^= *b++;
    for (unsigned j = 0; j < 8; j++)
      c = (c >> 1) ^ (0xedb88320u & -(c & 1));
  }
  return ~c;
}
int fs_mounted_disk(void) { return mounted; }
bool disk_flush(unsigned disk) {
  assert((int)disk == mounted);
  flushes++;
  return true;
}
int fs_size(const char *path) {
  assert(!strcmp(path, "/wifi-profile"));
  return profile_size;
}
int fs_write(const char *path, const void *buffer, uint32_t size) {
  assert(!strcmp(path, "/wifi-profile") && size <= sizeof(profile));
  memcpy(profile, buffer, size);
  profile_size = size;
  return size;
}
int fs_remove(const char *path) {
  assert(!strcmp(path, "/wifi-profile") && profile_size > 0);
  profile_size = -2;
  return 0;
}
int fs_read(const char *path, void *buffer, uint32_t capacity) {
  brcm_wifi_poll(); /* Disk I/O can pump the network poll loop. */
  if (!strcmp(path, "/wifi-profile")) {
    if (profile_size < 0) return profile_size;
    if ((unsigned)profile_size > capacity) return -27;
    memcpy(buffer, profile, profile_size);
    return profile_size;
  }
  if (strcmp(path, "my key")) return -2;
  key_reads++;
  if (!key_file_content) return -2;
  unsigned length = strlen(key_file_content);
  if (length > capacity) return -27;
  memcpy(buffer, key_file_content, length);
  return length;
}
bool brcm_usb_attached(void) { return attached; }
uint32_t brcm_usb_chip(void) { return chip; }
const char *brcm_usb_model(void) {
  return chip == 43236 ? "Broadcom BCM43236B" : "Cypress CYW4373";
}
int brcm_usb_start(void) {
  if (!attached) return -19;
  starts++;
  if (reenumerate) {
    reenumerate = false;
    brcm_wifi_detached();
    brcm_wifi_poll();
  }
  return 0;
}
int brcm_usb_dcmd(uint32_t command, bool set, void *payload, unsigned size) {
  uint8_t *data = payload;
  assert(attached);
  if (!set) {
    assert(command == 262);
    if (!strcmp(payload, "scan_ver")) {
      assert(size == 13);
      if (chip == 43236) return -23;
      put32(data, 2);
      return 4;
    }
    assert(size == (chip == 43236 ? 27u : 38u));
    assert(!strcmp(payload, "event_msgs"));
    memset(data, 0, size);
    data[15] = 0x10;
    data[24] = 0x80;
    return chip == 43236 ? 16 : 25;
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
    assert(radio_up);
    if (size == 76) {
      assert(get16(data) == 2 && get16(data + 2) == 74);
      assert(get32(data + 68) == 1 && get16(data + 72) == 0xffff);
      assert(!get16(data + 74));
      v2_aborts++;
    } else {
      assert(size == 68 && get32(data + 60) == 1);
      assert(get16(data + 64) == 0xffff);
    }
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
  case 258:
    assert(radio_up && size == 4 && get32(data) == 120);
    break;
  case 263: {
    unsigned name = strlen(payload) + 1;
    size -= name;
    if (!strcmp(payload, "event_msgs")) {
      assert((size == 16 || (size == 25 && chip != 43236)) &&
             data[name] == 0x61 && data[name + 1] == 0x18);
      assert(data[name + 2] == 9 && data[name + 5] == 0x40);
      assert(data[name + 8] == 0x20 && data[name + 15] == 0x10);
      if (size == 25) {
        assert(data[name + 24] == 0x80);
        if (use_legacy_mask) return -15;
      } else if (chip != 43236) legacy_masks++;
    } else if (!strcmp(payload, "mpc"))
      assert(size == 4 && get32(data + name) <= 1);
    else if (!strcmp(payload, "escan")) {
      const uint8_t *params = data + name;
      assert(radio_up);
      assert(get16(params + 4) == 1);
      if (get32(params) == 2) {
        assert(size == 80 && get16(params + 8) == 2 && get16(params + 10) == 72);
        assert(params[48] == 0xff && params[53] == 0xff && params[54] == 2);
        assert(!get32(params + 56) && get32(params + 60) == UINT32_MAX);
        assert(get32(params + 72) == UINT32_MAX && !get32(params + 76));
        v2_scans++;
        if (reject_v2) return -37;
      } else {
        assert(size == 72 && get32(params) == 1);
        assert(params[44] == 0xff && params[49] == 0xff && params[50] == 2);
        assert(get32(params + 52) == UINT32_MAX && get32(params + 64) == UINT32_MAX);
        assert(!get32(params + 68));
      }
      const uint8_t *field = params + (get32(params) == 2 ? 12 : 8);
      unsigned n = get32(field);
      assert(n <= 32);
      memcpy(probe_ssid, field + 4, n);
      probe_ssid[n] = 0;
      for (unsigned i = n; i < 32; i++) assert(!field[4 + i]);
      scans++;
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
      const uint8_t *bssid = supplicant ? expected_wpa_bssid : open_bssid;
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
    unsigned length = get16(data);
    if (size == 132) {
      assert(chip != 43236 && !get16(data + 2));
      raw_attempts++;
      if (reject_modern_pmk) return -15;
      if (length) {
        assert(supplicant && length == sizeof(expected_pmk));
        assert(!memcmp(data + 4, expected_pmk, sizeof(expected_pmk)));
        raw_pmks++;
      } else pmk_clears++;
      for (unsigned i = 4 + length; i < size; i++) assert(!data[i]);
      break;
    }
    assert(size == 70 && get16(data + 2) == 1);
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
  assert(!strstr(console, passphrase) && !strstr(console, hex_psk));
}

static bool stored(const void *bytes, int n) {
  for (int i = 0; i + n <= profile_size; i++)
    if (!memcmp(profile + i, bytes, n)) return true;
  return false;
}
static void retry_after(unsigned delay) {
  unsigned previous = scans;
  ticks += delay - 1;
  brcm_wifi_poll();
  assert(scans == previous);
  ticks++;
  brcm_wifi_poll();
  assert(scans == previous + 1);
}
static void profile_tests(void) {
  static const uint8_t second[] = {2, 3, 4, 5, 6, 7};
  reject_v2 = reject_modern_pmk = use_legacy_mask = false;
  unsigned initial = scans;
  brcm_wifi_profiles_init();
  brcm_wifi_poll();
  assert(scans == initial && !radio_up);
  command("reconnect", "No saved");
  command("scan 123456789012345678901234567890123", "error 22");
  assert(scans == initial && !radio_up);
  chip = 43236;
  command("scan My hidden network", "started");
  assert(!strcmp(probe_ssid, "My hidden network"));
  scan_result(open_bssid, "My hidden", false, sync_id, -25, false);
  scan_result(wpa_bssid, "", true, sync_id, -27, false);
  scan_result(second, "My hidden network", true, sync_id, -60, false);
  scan_complete(0, sync_id);
  command("list", "1  \"My hidden network\"");
  assert(!strstr(console, "2  \""));
  command("off", "radio off");
  chip = 0x4373;
  command("scan Home", "started");
  assert(!strcmp(probe_ssid, "Home"));
  scan_result(wpa_bssid, "Home", true, sync_id, -41, false);
  scan_complete(0, sync_id);
  command("join 1 my key", "started");
  link_event(0, 0, 0, wpa_bssid);
  command("save", "error 107");
  assert(profile_size < 0);
  link_event(46, 6, 0, wpa_bssid);
  command("scan", "started");
  scan_complete(0, sync_id);
  mounted = -1;
  command("save", "error 19");
  mounted = 0;
  profile_size = 7;
  command("save", "error 17");
  assert(profile_size == 7);
  profile_size = -2;
  command("save", "profile saved");
  assert(flushes == 1 && stored("my key", 6) && stored("Home", 4));
  assert(!stored(passphrase, strlen(passphrase)) && !stored(hex_psk, strlen(hex_psk)));
  assert(!stored(expected_pmk, sizeof(expected_pmk)));
  command("status", "Autojoin enabled");
  assert(!strstr(console, "my key"));

  /* Simulate boot without the adapter, then firmware re-enumeration. */
  brcm_wifi_detached();
  radio_up = attached = false;
  unsigned before = starts, attempts = joins, reads = key_reads;
  brcm_wifi_profiles_init();
  brcm_wifi_poll();
  assert(starts == before);
  attached = reenumerate = true;
  brcm_wifi_poll();
  assert(starts == before + 1 && !strcmp(probe_ssid, "Home"));
  ticks = UINT32_MAX - 10;
  scan_result(wpa_bssid, "Home", false, sync_id, -18, false);
  scan_complete(0, sync_id);
  brcm_wifi_poll();
  assert(joins == attempts && key_reads == reads);
  retry_after(100);
  scan_result(wpa_bssid, "Home", true, sync_id, -30, false);
  scan_complete(3, sync_id);
  brcm_wifi_poll();
  assert(joins == attempts && key_reads == reads);
  retry_after(200);
  key_file_content = NULL;
  scan_result(wpa_bssid, "Home", true, sync_id, -30, false);
  scan_complete(0, sync_id);
  brcm_wifi_poll();
  assert(joins == attempts && key_reads == reads + 1);
  key_file_content = hex_psk;
  retry_after(400);
  scan_result(open_bssid, "Home", false, sync_id, -10, false);
  scan_result(wpa_bssid, "Home", true, sync_id, -50, false);
  scan_result(second, "Home", true, sync_id, -26, false);
  expected_wpa_bssid = second;
  scan_complete(0, sync_id);
  brcm_wifi_poll();
  assert(joins == attempts + 1 && key_reads == reads + 2);
  link_event(0, 0, 0, second);
  assert(!brcm_wifi_connected());
  link_event(46, 6, 0, second);
  assert(brcm_wifi_connected());
  link_event(12, 0, 0, second);
  assert(!brcm_wifi_connected());
  retry_after(100);
  static const unsigned backoff[] = {200, 400, 800, 1600, 3200, 6000, 6000};
  for (unsigned i = 0; i < sizeof(backoff) / sizeof(backoff[0]); i++) {
    scan_complete(0, sync_id);
    brcm_wifi_poll();
    retry_after(backoff[i]);
  }
  command("disconnect", "disconnected");
  scan_result(second, "Home", true, sync_id, -30, false);
  scan_complete(0, sync_id);
  initial = scans;
  ticks += 6001;
  brcm_wifi_poll();
  assert(scans == initial && joins == attempts + 1);
  command("reconnect", "scanning");
  command("off", "radio off");
  ticks += 6001;
  brcm_wifi_poll();
  assert(!radio_up);
  profile[7] ^= 1;
  brcm_wifi_profiles_init();
  brcm_wifi_poll();
  assert(!radio_up);
  profile[7] ^= 1;
  brcm_wifi_profiles_init();
  mounted = 1;
  brcm_wifi_poll();
  assert(!radio_up);
  command("forget", "error 19");
  mounted = 0;
  command("forget", "removed");
  assert(profile_size < 0 && flushes == 2);

  /* Visible open profiles use wildcard probes and pin the selected BSSID. */
  command("scan", "started");
  scan_result(open_bssid, "Cafe", false, sync_id, -41, false);
  scan_complete(0, sync_id);
  command("join 1", "started");
  link_event(0, 0, 0, open_bssid);
  command("save", "profile saved");
  assert(!stored("my key", 6));
  attached = false;
  brcm_wifi_detached();
  radio_up = false;
  attached = true;
  brcm_wifi_poll();
  assert(radio_up && !probe_ssid[0]);
  attempts = joins;
  scan_result(second, "Cafe", false, sync_id, -30, false);
  scan_complete(0, sync_id);
  brcm_wifi_poll();
  assert(joins == attempts);
  retry_after(100);
  scan_result(open_bssid, "Cafe", false, sync_id, -50, false);
  scan_complete(0, sync_id);
  brcm_wifi_poll();
  link_event(0, 0, 0, open_bssid);
  assert(joins == attempts + 1 && brcm_wifi_connected());
  link_event(11, 0, 0, open_bssid);
  assert(!brcm_wifi_connected());
  retry_after(100);
  scan_result(open_bssid, "Cafe", false, sync_id, -50, false);
  scan_complete(0, sync_id);
  brcm_wifi_poll();
  link_event(0, 0, 0, open_bssid);
  assert(brcm_wifi_connected());
  link_event(19, 0, 0, second);
  assert(!brcm_wifi_connected());
  brcm_wifi_detached();
  radio_up = attached = false;
  command("disconnect", "disconnected");
  attached = true;
  ticks += 6001;
  brcm_wifi_poll();
  assert(!radio_up);
  command("forget", "removed");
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

  /* A newer FullMAC image reports scan ABI v2 and a longer event mask. */
  attached = true;
  chip = 0x4373;
  legacy_join = false;
  command("scan", "started");
  ticks += 2001;
  brcm_wifi_poll();
  assert(aborts == 2 && v2_scans == 1 && v2_aborts == 1);
  command("scan", "started");
  scan_result(wpa_bssid, "Home", true, sync_id, -42, false);
  scan_complete(0, sync_id);
  command("list", "WPA2-PSK/CCMP");
  key_file_content = passphrase;
  command("join 1 my key", "started");
  link_event(0, 0, 0, wpa_bssid);
  link_event(46, 6, 0, wpa_bssid);
  assert(brcm_wifi_connected() && raw_pmks == 1);
  command("status", "Cypress CYW4373; connected");
  command("disconnect", "disconnected");

  key_file_content = hex_psk;
  command("join 1 my key", "started");
  assert(raw_pmks == 2);
  command("off", "radio off");
  assert(!brcm_wifi_connected() && !radio_up);

  /* Firmware errors on newer wire layouts fall back once to the legacy ABI. */
  reject_v2 = reject_modern_pmk = use_legacy_mask = true;
  command("scan", "started");
  assert(v2_scans == 3 && legacy_masks == 1);
  scan_result(wpa_bssid, "Home", true, sync_id, -41, false);
  scan_complete(0, sync_id);
  key_file_content = passphrase;
  unsigned previous_attempts = raw_attempts;
  unsigned previous_legacy_sets = pmk_sets;
  command("join 1 my key", "started");
  assert(raw_attempts == previous_attempts + 1 && pmk_sets == previous_legacy_sets + 1);
  command("disconnect", "disconnected");
  assert(raw_attempts == previous_attempts + 1 && !supplicant);
  command("scan", "started");
  assert(v2_scans == 3);
  command("off", "radio off");

  profile_tests();
  puts("PASS Broadcom station: directed scan v1/v2, open/WPA2, legacy/raw PMK, profiles, hotplug and retry");
  return 0;
}
