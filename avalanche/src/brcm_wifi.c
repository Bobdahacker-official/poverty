/* SPDX-License-Identifier: ISC
 * Broadcom FullMAC station protocol adapted from brcmfmac.
 * Copyright (c) 2010, 2012 Broadcom Corporation
 * See vendor/brcmfmac/LICENSE and vendor/brcmfmac/UPSTREAM.md.
 */
#include "brcm_wifi.h"
#include "brcm_usb.h"

enum {
  WLC_UP = 2, WLC_DOWN = 3, WLC_SET_INFRA = 20, WLC_SET_AUTH = 22,
  WLC_SET_SSID = 26, WLC_SCAN = 50, WLC_DISASSOC = 52, WLC_SET_PM = 86,
  WLC_SET_SCAN_CHANNEL_TIME = 185, WLC_SET_SCAN_UNASSOC_TIME = 187,
  WLC_GET_VAR = 262,
  WLC_SET_VAR = 263, WLC_SET_WSEC_PMK = 268,
  WLC_EVENT_SET_SSID = 0, WLC_EVENT_DEAUTH = 5, WLC_EVENT_DEAUTH_IND = 6,
  WLC_EVENT_DISASSOC_IND = 12, WLC_EVENT_LINK = 16, WLC_EVENT_ROAM = 19,
  WLC_EVENT_PSK_SUP = 46, WLC_EVENT_ESCAN = 69,
  EVENT_SUCCESS = 0, EVENT_NO_NETWORKS = 3, EVENT_PARTIAL = 8,
  SUP_COMPLETED = 6, SUP_TIMEOUT = 7,
  EVENT_BYTES = 72, ESCAN_HEADER = 12, BSS_INFO_SIZE = 128,
  EVENT_MASK_BYTES = 16, SCAN_TICKS = 2000, JOIN_TICKS = 3000,
  MAX_APS = 64, SSID_BYTES = 32, PSK_BYTES = 64, BCME_UNSUPPORTED = -23,
  CAP_ESS = 0x0001, CAP_IBSS = 0x0002, CAP_PRIVACY = 0x0010,
};

enum security { OPEN, WPA2_PSK, OTHER_SECURITY };
enum link_state { IDLE, JOINING, CONNECTED };

struct access_point {
  uint8_t bssid[6], ssid[SSID_BYTES], ssid_length, channel;
  int16_t rssi;
  enum security security;
};

static struct {
  struct access_point aps[MAX_APS], peer;
  unsigned count;
  enum link_state link;
  uint16_t scan_id;
  uint32_t scan_deadline, join_deadline;
  bool ready, scanning, scan_abort, scan_power_restore;
  bool associated, authorized, clear_key, disassociate;
  const char *scan_status, *link_status;
} station;

static uint16_t le16(const uint8_t *p) {
  return (uint16_t)p[0] | (uint16_t)p[1] << 8;
}
static uint32_t le32(const uint8_t *p) {
  return le16(p) | (uint32_t)le16(p + 2) << 16;
}
static uint16_t be16(const uint8_t *p) {
  return (uint16_t)p[0] << 8 | p[1];
}
static uint32_t be32(const uint8_t *p) {
  return (uint32_t)be16(p) << 16 | be16(p + 2);
}
static void put16(uint8_t *p, uint16_t value) {
  p[0] = value;
  p[1] = value >> 8;
}
static void put32(uint8_t *p, uint32_t value) {
  put16(p, value);
  put16(p + 2, value >> 16);
}
static void erase(void *buffer, unsigned size) {
  volatile uint8_t *p = buffer;
  while (size--) *p++ = 0;
}
static bool same_address(const uint8_t *a, const uint8_t *b) {
  for (unsigned i = 0; i < 6; i++)
    if (a[i] != b[i]) return false;
  return true;
}
static bool zero_address(const uint8_t *address) {
  static const uint8_t zero[6];
  return same_address(address, zero);
}
static bool station_address(const uint8_t *address) {
  return !(address[0] & 1) && !zero_address(address);
}
static bool due(uint32_t now, uint32_t deadline) {
  return (int32_t)(now - deadline) >= 0;
}

static int set_word(uint32_t command, uint32_t value) {
  uint8_t data[4];
  put32(data, value);
  return brcm_usb_dcmd(command, true, data, sizeof(data));
}

static int iovar_set(const char *name, const void *data, unsigned length) {
  uint8_t buffer[96];
  unsigned prefix = strlen(name) + 1;
  if (prefix > sizeof(buffer) || length > sizeof(buffer) - prefix) return -22;
  memcpy(buffer, name, prefix);
  if (length) memcpy(buffer + prefix, data, length);
  return brcm_usb_dcmd(WLC_SET_VAR, true, buffer, prefix + length);
}
static int iovar_word(const char *name, uint32_t value) {
  uint8_t data[4];
  put32(data, value);
  return iovar_set(name, data, sizeof(data));
}
static int enable_events(void) {
  uint8_t mask[sizeof("event_msgs") + EVENT_MASK_BYTES] = "event_msgs";
  int result = brcm_usb_dcmd(WLC_GET_VAR, false, mask, sizeof(mask));
  if (result < 0) return result;
  if (result < EVENT_MASK_BYTES) return -5;
  static const uint8_t events[] = {
    WLC_EVENT_SET_SSID, WLC_EVENT_DEAUTH, WLC_EVENT_DEAUTH_IND,
    WLC_EVENT_DISASSOC_IND, WLC_EVENT_LINK, WLC_EVENT_ROAM,
    WLC_EVENT_PSK_SUP, WLC_EVENT_ESCAN,
  };
  for (unsigned i = 0; i < sizeof(events); i++)
    mask[events[i] / 8] |= 1u << (events[i] % 8);
  return iovar_set("event_msgs", mask, EVENT_MASK_BYTES);
}
static int start_station(void) {
  if (station.ready) return 0;
  int result = brcm_usb_start();
  if (result < 0) return result;
  result = enable_events();
  if (result < 0) return result;
  result = set_word(WLC_UP, 0);
  if (result < 0) return result;
  result = set_word(WLC_SET_INFRA, 1);
  if (result >= 0) result = set_word(WLC_SET_PM, 0);
  if (result >= 0) result = set_word(WLC_SET_SCAN_CHANNEL_TIME, 40);
  if (result >= 0) result = set_word(WLC_SET_SCAN_UNASSOC_TIME, 40);
  if (result < 0) {
    (void)set_word(WLC_DOWN, 0);
    return result;
  }
  station.ready = true;
  return 0;
}

/* WLC_SCAN uses a single -1 channel as the firmware abort request. */
static void scan_parameters(uint8_t *params) {
  memset(params, 0, 64);
  memset(params + 36, 0xff, 6); /* Wildcard BSSID. */
  params[42] = 2; /* Any BSS type. */
  memset(params + 44, 0xff, 16); /* Default probe count and dwell times. */
}
static int start_scan(void) {
  int result = start_station();
  if (result < 0) return result;
  if (station.scanning || station.link == JOINING) return -16;
  uint8_t request[8 + 64];
  put32(request, 1); /* Escan ABI version. */
  put16(request + 4, 1); /* Start. */
  if (!++station.scan_id) ++station.scan_id;
  put16(request + 6, station.scan_id);
  scan_parameters(request + 8);
  bool power_changed = iovar_word("mpc", 0) == 0;
  result = iovar_set("escan", request, sizeof(request));
  if (result < 0) {
    if (power_changed) (void)iovar_word("mpc", 1);
    return result;
  }
  station.count = 0;
  station.scanning = true;
  station.scan_power_restore = power_changed;
  station.scan_deadline = clock_ticks() + SCAN_TICKS;
  station.scan_status = NULL;
  return 0;
}
static int abort_scan(void) {
  uint8_t request[68];
  scan_parameters(request);
  put32(request + 60, 1); /* One scan-abort channel. */
  put16(request + 64, UINT16_MAX);
  put16(request + 66, 0);
  return brcm_usb_dcmd(WLC_SCAN, true, request, sizeof(request));
}
static void finish_scan(const char *message) {
  station.scanning = false;
  station.scan_status = message;
}
static void service_scan(void) {
  if (station.scan_abort) {
    station.scan_abort = false;
    (void)abort_scan();
  }
  if (!station.scanning && station.scan_power_restore) {
    station.scan_power_restore = false;
    (void)iovar_word("mpc", 1);
  }
}

static bool rsn_suite(const uint8_t *p, unsigned suite) {
  return p[0] == 0 && p[1] == 0x0f && p[2] == 0xac && p[3] == suite;
}
static bool rsn_list(const uint8_t **data, unsigned *remaining,
                     unsigned suite) {
  const uint8_t *p = *data;
  if (*remaining < 2) return false;
  unsigned count = le16(p);
  unsigned bytes = 2 + count * 4;
  if (!count || bytes > *remaining) return false;
  bool supported = false;
  for (unsigned i = 0; i < count; i++)
    if (rsn_suite(p + 2 + i * 4, suite)) supported = true;
  *data = p + bytes;
  *remaining -= bytes;
  return supported;
}
static bool wpa2_ccmp_psk(const uint8_t *data, unsigned length) {
  if (length < 6 || le16(data) != 1 || !rsn_suite(data + 2, 4)) return false;
  data += 6;
  length -= 6;
  if (!rsn_list(&data, &length, 4) || !rsn_list(&data, &length, 2))
    return false;
  /* This firmware path uses WPA2 PSK with CCMP and no required PMF. */
  return !length || (length >= 2 && !(le16(data) & (1u << 6)));
}

static bool read_bss(const uint8_t *data, unsigned size, struct access_point *ap) {
  if (size < BSS_INFO_SIZE || le32(data) != 109 || le32(data + 4) != size)
    return false;
  uint16_t capability = le16(data + 16);
  if (!(capability & CAP_ESS) || (capability & CAP_IBSS) ||
      !station_address(data + 8) || data[18] > SSID_BYTES)
    return false;
  unsigned ie_offset = le16(data + 116);
  unsigned ie_length = le32(data + 120);
  if (ie_length && (ie_offset < BSS_INFO_SIZE || ie_offset > size ||
                    ie_length > size - ie_offset))
    return false;

  memcpy(ap->bssid, data + 8, 6);
  ap->ssid_length = data[18];
  memcpy(ap->ssid, data + 19, ap->ssid_length);
  ap->rssi = (int16_t)le16(data + 78);
  ap->channel = data[88]; /* Control channel for a BSS wider than 20 MHz. */
  ap->security = capability & CAP_PRIVACY ? OTHER_SECURITY : OPEN;
  const uint8_t *ies = data + (ie_length ? ie_offset : 0);
  while (ie_length >= 2) {
    unsigned length = ies[1];
    if (length > ie_length - 2) return false;
    if (ies[0] == 48) {
      ap->security = (capability & CAP_PRIVACY) && wpa2_ccmp_psk(ies + 2, length)
                    ? WPA2_PSK : OTHER_SECURITY;
    } else if (!ap->channel && ((ies[0] == 3 && length == 1) ||
                                (ies[0] == 61 && length >= 1))) {
      ap->channel = ies[2];
    }
    ies += 2 + length;
    ie_length -= 2 + length;
  }
  if (!ap->channel) ap->channel = data[72];
  return ie_length == 0 && ap->channel > 0 && ap->channel <= 196;
}

static void record_bss(const struct access_point *candidate) {
  unsigned weakest = 0;
  for (unsigned i = 0; i < station.count; i++) {
    struct access_point *ap = &station.aps[i];
    if (same_address(candidate->bssid, ap->bssid)) {
      if (candidate->ssid_length || !ap->ssid_length) *ap = *candidate;
      else ap->rssi = candidate->rssi;
      return;
    }
    if (ap->rssi < station.aps[weakest].rssi) weakest = i;
  }
  if (station.count < MAX_APS)
    station.aps[station.count++] = *candidate;
  else if (candidate->rssi > station.aps[weakest].rssi)
    station.aps[weakest] = *candidate;
}

static void scan_event(uint32_t status, const uint8_t *data, unsigned length) {
  if (!station.scanning) return;
  if (length >= ESCAN_HEADER && le16(data + 8) != station.scan_id) return;
  if (status != EVENT_PARTIAL) {
    finish_scan(status == EVENT_SUCCESS ? "complete" : "firmware ended the scan");
    return;
  }
  if (length < ESCAN_HEADER + BSS_INFO_SIZE) return;
  unsigned size = le32(data);
  if (size < ESCAN_HEADER + BSS_INFO_SIZE || size > length ||
      le16(data + 10) != 1) return;
  struct access_point candidate = {0};
  if (read_bss(data + ESCAN_HEADER, size - ESCAN_HEADER, &candidate))
    record_bss(&candidate);
}

static int set_psk(const uint8_t *key, unsigned length) {
  /* Older Broadcom firmware accepts an ASCII passphrase or 64 hex digits. */
  uint8_t request[4 + PSK_BYTES + 2] = {0}; /* NUL plus native ABI alignment. */
  put16(request, length);
  put16(request + 2, 1); /* WSEC_PASSPHRASE */
  if (length) memcpy(request + 4, key, length);
  int result = brcm_usb_dcmd(WLC_SET_WSEC_PMK, true, request, sizeof(request));
  erase(request, sizeof(request));
  return result;
}

static int read_psk(const char *path, uint8_t key[PSK_BYTES + 2]) {
  int length = fs_read(path, key, PSK_BYTES + 2);
  if (length < 0) return length;
  if (length && key[length - 1] == '\n') length--;
  if (length && key[length - 1] == '\r') length--;
  if (length < 8 || length > PSK_BYTES) return -22;
  for (int i = 0; i < length; i++) {
    unsigned c = key[i];
    if (c < 32 || c > 126 || (length == PSK_BYTES &&
        !(c >= '0' && c <= '9') && !((c | 32) >= 'a' && (c | 32) <= 'f')))
      return -22;
  }
  return length;
}

static int configure_authentication(enum security security, const uint8_t *key,
                                    unsigned key_length) {
  static const uint8_t rsn[] = {
    48, 20, 1, 0,               /* RSN version 1. */
    0, 0x0f, 0xac, 4,           /* Group CCMP-128. */
    1, 0, 0, 0x0f, 0xac, 4,     /* Pairwise CCMP-128. */
    1, 0, 0, 0x0f, 0xac, 2,     /* PSK. */
    0, 0,
  };
  bool protected = security == WPA2_PSK;
  int result = iovar_set("wpaie", rsn, protected ? sizeof(rsn) : 0);
  if (result == BCME_UNSUPPORTED && !protected) result = 0;
  if (result >= 0) result = iovar_word("wpa_auth", protected ? 0x80 : 0);
  if (result >= 0) {
    result = set_word(WLC_SET_AUTH, 0); /* Open-system 802.11 auth. */
    if (result == BCME_UNSUPPORTED) result = iovar_word("auth", 0);
  }
  if (result >= 0) result = iovar_word("wsec", protected ? 4 : 0);
  if (result < 0) return result;
  result = iovar_word("sup_wpa", protected);
  if (result == BCME_UNSUPPORTED && !protected) return 0;
  if (result < 0 || !protected) return result;
  return set_psk(key, key_length);
}

static int request_join(const struct access_point *ap) {
  /* Extended join: 36-byte SSID, 20-byte scan policy, 12-byte association. */
  uint8_t request[68] = {0};
  put32(request, ap->ssid_length);
  memcpy(request + 4, ap->ssid, ap->ssid_length);
  request[36] = 0xff;
  memset(request + 40, 0xff, 16);
  memcpy(request + 56, ap->bssid, 6);
  int result = iovar_set("join", request, sizeof(request));
  if (result != BCME_UNSUPPORTED) return result;
  /* Legacy SET_SSID also supports the association tail, without scan policy. */
  memmove(request + 36, request + 56, 12);
  return brcm_usb_dcmd(WLC_SET_SSID, true, request, 48);
}
static int disassociate(void) {
  uint8_t request[12] = {0};
  put32(request, 3); /* IEEE 802.11 deauthentication: leaving the BSS. */
  memcpy(request + 4, station.peer.bssid, 6);
  return brcm_usb_dcmd(WLC_DISASSOC, true, request, sizeof(request));
}
static void finish_link(const char *message, bool request_disconnect) {
  station.link = IDLE;
  station.link_status = message;
  station.associated = station.authorized = false;
  station.disassociate = request_disconnect;
  station.clear_key = station.peer.security == WPA2_PSK;
}
static int service_link(void) {
  int result = 0;
  if (station.disassociate) {
    station.disassociate = false;
    result = disassociate();
  }
  if (station.clear_key) {
    station.clear_key = false;
    (void)set_psk(NULL, 0);
    (void)iovar_word("sup_wpa", 0);
  }
  return result;
}
static int start_join(const struct access_point *ap, const char *key_path) {
  if (!station.ready || station.scanning || station.link != IDLE) return -16;
  if (!ap->ssid_length || ap->security == OTHER_SECURITY) return -95;
  if ((ap->security == WPA2_PSK) != (key_path && *key_path)) return -22;
  uint8_t key[PSK_BYTES + 2] = {0};
  int key_length = key_path ? read_psk(key_path, key) : 0;
  int result = key_length;
  if (key_length >= 0)
    result = configure_authentication(ap->security, key, key_length);
  erase(key, sizeof(key));
  if (key_length < 0) return result;
  station.peer = *ap;
  if (result >= 0) result = request_join(ap);
  if (result < 0) {
    finish_link("join request failed", false);
    (void)service_link();
    return result;
  }
  station.link = JOINING;
  station.associated = station.authorized = false;
  station.link_status = NULL;
  station.join_deadline = clock_ticks() + JOIN_TICKS;
  return 0;
}

void brcm_wifi_event(const uint8_t *frame, unsigned length) {
  static const uint8_t brcm_oui[] = {0, 0x10, 0x18};
  if (!station.ready || length < EVENT_BYTES || be16(frame + 12) != 0x886c ||
      be16(frame + 14) != 0x8001 || frame[18] != 0 ||
      frame[19] != brcm_oui[0] || frame[20] != brcm_oui[1] ||
      frame[21] != brcm_oui[2] || be16(frame + 22) != 1 ||
      be16(frame + 24) != 2 || frame[70] != 0 || frame[71] != 0)
    return;
  uint32_t type = be32(frame + 28), status = be32(frame + 32);
  uint32_t data_length = be32(frame + 44);
  if (data_length > length - EVENT_BYTES) return;

  if (type == WLC_EVENT_ESCAN) {
    scan_event(status, frame + EVENT_BYTES, data_length);
    return;
  }
  if (station.link == IDLE) return;
  const uint8_t *bssid = frame + 48;
  if (type == WLC_EVENT_ROAM && status == EVENT_SUCCESS &&
      station.link == CONNECTED && station_address(bssid)) {
    memcpy(station.peer.bssid, bssid, 6);
    return;
  }
  if (!same_address(bssid, station.peer.bssid) && !zero_address(bssid))
    return;
  if (type == WLC_EVENT_LINK && status == EVENT_NO_NETWORKS)
    finish_link("network unavailable", false);
  else if (type == WLC_EVENT_DEAUTH || type == WLC_EVENT_DEAUTH_IND ||
           type == WLC_EVENT_DISASSOC_IND ||
           (type == WLC_EVENT_LINK && !(be16(frame + 26) & 1)))
    finish_link("disconnected", false);
  else if (station.link == JOINING && type == WLC_EVENT_SET_SSID) {
    if (status != EVENT_SUCCESS) finish_link("association failed", false);
    else if (same_address(bssid, station.peer.bssid)) station.associated = true;
  } else if (station.link == JOINING && type == WLC_EVENT_PSK_SUP &&
             station.peer.security == WPA2_PSK) {
    if (status == SUP_COMPLETED) station.authorized = true;
    else if (status == SUP_TIMEOUT || be32(frame + 36))
      finish_link("WPA2 authentication failed", true);
  }
  if (station.link == JOINING && station.associated &&
      (station.peer.security == OPEN || station.authorized))
    station.link = CONNECTED;
}

void brcm_wifi_poll(void) {
  if (!station.ready) return;
  uint32_t now = clock_ticks();
  if (station.scanning && due(now, station.scan_deadline)) {
    finish_scan("timed out");
    station.scan_abort = true;
  }
  service_scan();
  if (station.link == JOINING && due(now, station.join_deadline))
    finish_link("join timed out", true);
  (void)service_link();
}
bool brcm_wifi_connected(void) { return station.link == CONNECTED; }
void brcm_wifi_detached(void) { memset(&station, 0, sizeof(station)); }

static void print_mac(const uint8_t *address) {
  static const char hex[] = "0123456789abcdef";
  for (unsigned i = 0; i < 6; i++) {
    if (i) console_putc(':');
    console_putc(hex[address[i] >> 4]);
    console_putc(hex[address[i] & 15]);
  }
}
static void print_ssid(const struct access_point *ap) {
  static const char hex[] = "0123456789abcdef";
  if (!ap->ssid_length) {
    console_write("<hidden>");
    return;
  }
  console_putc('"');
  for (unsigned i = 0; i < ap->ssid_length; i++) {
    uint8_t byte = ap->ssid[i];
    if (byte == '\\' || byte == '"') {
      console_putc('\\');
      console_putc(byte);
    } else if (byte >= 32 && byte <= 126) console_putc(byte);
    else {
      console_write("\\x");
      console_putc(hex[byte >> 4]);
      console_putc(hex[byte & 15]);
    }
  }
  console_putc('"');
}
static void print_status(void) {
  if (!brcm_usb_attached()) {
    console_write("No supported Broadcom USB Wi-Fi adapter attached.\n");
    return;
  }
  console_write("Broadcom BCM43236B; ");
  if (!station.ready) console_write("radio off");
  else if (station.link != IDLE) {
    console_write(station.link == CONNECTED ? "connected to " : "joining ");
    print_ssid(&station.peer);
    console_write(" at ");
    print_mac(station.peer.bssid);
  } else {
    console_write("radio ready");
    if (station.link_status) {
      console_write("; ");
      console_write(station.link_status);
    }
  }
  if (station.scanning) console_write("; scanning");
  else if (station.scan_status) {
    console_write("; scan ");
    console_write(station.scan_status);
  }
  console_putc('\n');
}
static void list_networks(void) {
  if (station.scanning) {
    console_write("Wi-Fi scan in progress.\n");
    return;
  }
  if (!station.count) {
    console_write("No Wi-Fi scan results. Run wifi scan.\n");
    return;
  }
  for (unsigned i = 0; i < station.count; i++) {
    const struct access_point *ap = &station.aps[i];
    print_uint(i + 1);
    console_write("  ");
    print_ssid(ap);
    console_write("  ");
    print_mac(ap->bssid);
    console_write("  channel ");
    print_uint(ap->channel);
    console_write("  ");
    if (ap->rssi < 0) console_putc('-');
    print_uint(ap->rssi < 0 ? -(int)ap->rssi : ap->rssi);
    console_write(" dBm  ");
    console_write(ap->security == OPEN ? "open\n" :
                  ap->security == WPA2_PSK ? "WPA2-PSK/CCMP\n" :
                                            "unsupported security\n");
  }
}
static void command_result(int result, const char *success) {
  if (result >= 0) console_write(success);
  else {
    console_write("Wi-Fi operation failed (error ");
    print_uint((uint32_t)-result);
    console_write(").\n");
  }
}
static void join_command(const char *argument) {
  while (*argument == ' ') argument++;
  unsigned index = 0;
  while (*argument >= '0' && *argument <= '9' && index <= MAX_APS)
    index = index * 10 + (unsigned)(*argument++ - '0');
  if (!index || index > station.count || (*argument && *argument != ' ')) {
    console_write("Use wifi join <number> [key-file] with an entry from wifi list.\n");
    return;
  }
  while (*argument == ' ') argument++;
  const struct access_point *ap = &station.aps[index - 1];
  if (ap->security == WPA2_PSK && !*argument) {
    console_write("This network requires a key file. Use wifi join <number> <key-file>.\n");
    return;
  }
  if (ap->security == OPEN && *argument) {
    console_write("This network is open. Use wifi join <number>.\n");
    return;
  }
  command_result(start_join(ap, *argument ? argument : NULL),
                 "Wi-Fi association started. Check wifi status.\n");
}
void brcm_wifi_command(const char *operation) {
  brcm_wifi_poll();
  while (*operation == ' ') operation++;
  if (!*operation || str_eq(operation, "status")) print_status();
  else if (str_eq(operation, "init"))
    command_result(start_station(), "Broadcom Wi-Fi radio ready.\n");
  else if (str_eq(operation, "off")) {
    if (!station.ready) {
      print_status();
      return;
    }
    int result = set_word(WLC_DOWN, 0);
    if (result >= 0) {
      if (station.peer.security == WPA2_PSK) {
        (void)set_psk(NULL, 0);
        (void)iovar_word("sup_wpa", 0);
      }
      station.scanning = false;
      service_scan();
      uint16_t scan_id = station.scan_id;
      brcm_wifi_detached();
      station.scan_id = scan_id;
    }
    command_result(result, "Broadcom Wi-Fi radio off.\n");
  } else if (str_eq(operation, "scan"))
    command_result(start_scan(), "Wi-Fi scan started. Check wifi list.\n");
  else if (str_eq(operation, "list")) list_networks();
  else if (str_eq(operation, "disconnect")) {
    if (station.link == IDLE) {
      console_write("Wi-Fi is disconnected.\n");
      return;
    }
    finish_link("disconnected", true);
    command_result(service_link(), "Wi-Fi disconnected.\n");
  } else if (operation[0] == 'j' && operation[1] == 'o' &&
             operation[2] == 'i' && operation[3] == 'n' &&
             (!operation[4] || operation[4] == ' '))
    join_command(operation + 4);
  else
    console_write("wifi status | wifi init | wifi off | wifi scan | wifi list\n"
                  "wifi join <number> [key-file] | wifi disconnect\n");
}
