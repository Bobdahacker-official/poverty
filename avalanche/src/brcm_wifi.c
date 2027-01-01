/* SPDX-License-Identifier: ISC
 * Broadcom FullMAC station protocol adapted from brcmfmac.
 * Copyright (c) 2010, 2012 Broadcom Corporation
 * See vendor/brcmfmac/LICENSE and vendor/brcmfmac/UPSTREAM.md.
 */
#include "brcm_wifi.h"
#include "brcm_usb.h"
#include "wpa2.h"

enum {
  WLC_UP = 2, WLC_DOWN = 3, WLC_SET_INFRA = 20, WLC_SET_AUTH = 22,
  WLC_SET_SSID = 26, WLC_SCAN = 50, WLC_DISASSOC = 52, WLC_SET_PM = 86,
  WLC_SET_SCAN_CHANNEL_TIME = 185, WLC_SET_SCAN_UNASSOC_TIME = 187,
  WLC_SET_SCAN_PASSIVE_TIME = 258,
  WLC_GET_VAR = 262,
  WLC_SET_VAR = 263, WLC_SET_WSEC_PMK = 268,
  WLC_EVENT_SET_SSID = 0, WLC_EVENT_DEAUTH = 5, WLC_EVENT_DEAUTH_IND = 6,
  WLC_EVENT_DISASSOC = 11, WLC_EVENT_DISASSOC_IND = 12,
  WLC_EVENT_LINK = 16, WLC_EVENT_ROAM = 19,
  WLC_EVENT_PSK_SUP = 46, WLC_EVENT_ESCAN = 69,
  EVENT_SUCCESS = 0, EVENT_NO_NETWORKS = 3, EVENT_PARTIAL = 8,
  SUP_COMPLETED = 6, SUP_TIMEOUT = 7,
  EVENT_BYTES = 72, ESCAN_HEADER = 12, BSS_INFO_SIZE = 128,
  LEGACY_EVENT_MASK = 16, WCC_EVENT_MASK = 27,
  SCAN_V1_BYTES = 64, SCAN_V2_BYTES = 72,
  SCAN_TICKS = 2000, JOIN_TICKS = 3000,
  RETRY_MIN = 100, RETRY_MAX = 6000, KEY_PATH_BYTES = 256,
  MAX_APS = 64, SSID_BYTES = 32, PSK_BYTES = 64, PMK_BYTES = 32,
  BCME_BADARG = -2, BCME_BUFTOOSHORT = -14, BCME_BUFTOOLONG = -15,
  BCME_UNSUPPORTED = -23, BCME_VERSION = -37,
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
  bool scan_v2, legacy_pmk, scan_success, peer_directed;
  uint8_t scan_ssid[SSID_BYTES], scan_length;
  char key_path[KEY_PATH_BYTES];
  int key_disk;
  bool associated, authorized, clear_key, disassociate;
  const char *scan_status, *link_status;
} station;

/* Stable disk layout. Never serialize the working station or key material. */
static const char profile_path[] = "/wifi-profile";
struct profile {
  uint8_t magic[4], ssid[SSID_BYTES], bssid[6];
  uint8_t length, security, directed, reserved[3];
  char key_path[KEY_PATH_BYTES];
  uint8_t checksum[4];
};
_Static_assert(sizeof(struct profile) == 308, "Wi-Fi profile layout");

/* Firmware startup can detach the USB device and recursively run net_poll.
 * Keep the saved policy and the service guard independent of the adapter. */
static bool busy;
static struct {
  struct profile saved;
  int disk, error;
  bool enabled, selecting, waiting;
  uint32_t delay, retry_at;
} autojoin;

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

static bool matches_ssid(const struct access_point *ap, const uint8_t *ssid,
                         unsigned length) {
  if (ap->ssid_length != length) return false;
  for (unsigned i = 0; i < length; i++)
    if (ap->ssid[i] != ssid[i]) return false;
  return true;
}
static uint32_t profile_crc(const struct profile *p) {
  return crc32(p, sizeof(*p) - sizeof(p->checksum));
}
static bool valid_profile(const struct profile *p) {
  if (le32(p->magic) != 0x01494657 || le32(p->checksum) != profile_crc(p) ||
      !p->length || p->length > SSID_BYTES || !station_address(p->bssid) ||
      p->directed > 1 || p->security > WPA2_PSK ||
      p->key_path[KEY_PATH_BYTES - 1]) return false;
  return (p->security == WPA2_PSK) == (p->key_path[0] != 0);
}
static void set_autojoin(bool enable) {
  autojoin.enabled = enable;
  autojoin.waiting = autojoin.selecting = false;
  autojoin.error = 0;
  autojoin.delay = RETRY_MIN;
}
static void retry_join(int error) {
  autojoin.error = error;
  autojoin.waiting = true;
  autojoin.selecting = false;
  autojoin.retry_at = clock_ticks() + autojoin.delay;
  autojoin.delay *= 2;
  if (autojoin.delay > RETRY_MAX) autojoin.delay = RETRY_MAX;
}
void brcm_wifi_profiles_init(void) {
  if (busy) return;
  busy = true;
  memset(&autojoin, 0, sizeof(autojoin));
  autojoin.disk = fs_mounted_disk();
  struct profile p;
  if (autojoin.disk >= 0 && fs_read(profile_path, &p, sizeof(p)) == sizeof(p) &&
      valid_profile(&p)) {
    autojoin.saved = p;
    set_autojoin(true);
  }
  busy = false;
}
static int save_profile(void) {
  if (station.link != CONNECTED) return -107;
  int disk = fs_mounted_disk();
  if (disk < 0 || (station.peer.security == WPA2_PSK && disk != station.key_disk))
    return -19;
  struct profile p = {0};
  put32(p.magic, 0x01494657); /* WFI, version 1. */
  p.length = station.peer.ssid_length;
  memcpy(p.ssid, station.peer.ssid, p.length);
  memcpy(p.bssid, station.peer.bssid, sizeof(p.bssid));
  p.security = station.peer.security;
  p.directed = station.peer_directed;
  memcpy(p.key_path, station.key_path, strlen(station.key_path) + 1);
  put32(p.checksum, profile_crc(&p));

  /* A file already at this path may be unrelated, including a key file. */
  int size = fs_size(profile_path);
  if (size != -1 && size != -2) {
    if (size < 0) return size;
    struct profile old;
    if (size != sizeof(old) || fs_read(profile_path, &old, sizeof(old)) != size ||
        !valid_profile(&old)) return -17;
  }
  int result = fs_write(profile_path, &p, sizeof(p));
  if (result < 0) return result;
  if (!disk_flush(disk)) return -5;
  autojoin.saved = p;
  autojoin.disk = disk;
  set_autojoin(true);
  return 0;
}
static int forget_profile(void) {
  if (!autojoin.saved.length) return -2;
  set_autojoin(false);
  if (fs_mounted_disk() != autojoin.disk) return -19;
  struct profile current;
  if (fs_read(profile_path, &current, sizeof(current)) != sizeof(current) ||
      !valid_profile(&current) ||
      le32(current.checksum) != le32(autojoin.saved.checksum)) return -5;
  int result = fs_remove(profile_path);
  if (result < 0) return result;
  memset(&autojoin, 0, sizeof(autojoin));
  return disk_flush(fs_mounted_disk()) ? 0 : -5;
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
static bool format_error(int result) {
  return result == BCME_BADARG || result == BCME_UNSUPPORTED ||
         result == BCME_BUFTOOSHORT || result == BCME_BUFTOOLONG ||
         result == BCME_VERSION;
}
static int enable_events(bool legacy) {
  uint8_t mask[sizeof("event_msgs") + WCC_EVENT_MASK] = "event_msgs";
  unsigned length = legacy ? LEGACY_EVENT_MASK : WCC_EVENT_MASK;
  int result = brcm_usb_dcmd(WLC_GET_VAR, false, mask,
                            sizeof("event_msgs") + length);
  if (result < 0 && length != LEGACY_EVENT_MASK && format_error(result)) {
    length = LEGACY_EVENT_MASK;
    memset(mask, 0, sizeof(mask));
    memcpy(mask, "event_msgs", sizeof("event_msgs"));
    result = brcm_usb_dcmd(WLC_GET_VAR, false, mask,
                           sizeof("event_msgs") + length);
  }
  if (result < 0) return result;
  if (result < LEGACY_EVENT_MASK) return -5;
  if ((unsigned)result < length) length = result;
  static const uint8_t events[] = {
    WLC_EVENT_SET_SSID, WLC_EVENT_DEAUTH, WLC_EVENT_DEAUTH_IND,
    WLC_EVENT_DISASSOC, WLC_EVENT_DISASSOC_IND, WLC_EVENT_LINK, WLC_EVENT_ROAM,
    WLC_EVENT_PSK_SUP, WLC_EVENT_ESCAN,
  };
  for (unsigned i = 0; i < sizeof(events); i++)
    mask[events[i] / 8] |= 1u << (events[i] % 8);
  result = iovar_set("event_msgs", mask, length);
  if (result < 0 && length != LEGACY_EVENT_MASK && format_error(result))
    result = iovar_set("event_msgs", mask, LEGACY_EVENT_MASK);
  return result;
}
static int start_station(void) {
  if (station.ready) return 0;
  int result = brcm_usb_start();
  if (result < 0) return result;
  uint32_t chip = brcm_usb_chip();
  bool legacy = chip == 43235 || chip == 43236 || chip == 43238;
  station.legacy_pmk = legacy;
  uint8_t scan_version[sizeof("scan_ver") + 4] = "scan_ver";
  result = brcm_usb_dcmd(WLC_GET_VAR, false, scan_version, sizeof(scan_version));
  station.scan_v2 = result >= 4 && le32(scan_version) >= 2;
  result = enable_events(legacy);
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
  (void)set_word(WLC_SET_SCAN_PASSIVE_TIME, 120);
  station.ready = true;
  return 0;
}

/* WLC_SCAN uses a single -1 channel as the firmware abort request. */
static unsigned scan_parameters(uint8_t *params, bool v2, bool abort) {
  unsigned size = v2 ? SCAN_V2_BYTES : SCAN_V1_BYTES;
  unsigned ssid = v2 ? 4 : 0;
  memset(params, 0, size + (abort ? 4 : 0));
  if (v2) {
    put16(params, 2);
    put16(params + 2, size + (abort ? 2 : 0));
  }
  memset(params + ssid + 36, 0xff, 6); /* Wildcard BSSID. */
  params[ssid + 42] = 2; /* Any BSS type. */
  memset(params + size - 20, 0xff, 16); /* Default probe and dwell times. */
  if (abort) {
    put32(params + size - 4, 1);
    put16(params + size, UINT16_MAX);
  }
  return size + (abort ? 4 : 0);
}
static int request_scan(const uint8_t *ssid, unsigned length) {
  uint8_t request[8 + SCAN_V2_BYTES];
  put32(request, station.scan_v2 ? 2 : 1);
  put16(request + 4, 1); /* Start. */
  put16(request + 6, station.scan_id);
  unsigned size = scan_parameters(request + 8, station.scan_v2, false);
  /* A zero SSID count in channel_num selects the fixed SSID field. */
  if (length) {
    uint8_t *field = request + (station.scan_v2 ? 12 : 8);
    put32(field, length);
    memcpy(field + 4, ssid, length);
  }
  return iovar_set("escan", request, 8 + size);
}
static int start_scan(const uint8_t *ssid, unsigned length) {
  if (length > SSID_BYTES) return -22;
  int result = start_station();
  if (result < 0) return result;
  if (station.scanning || station.link == JOINING) return -16;
  if (!++station.scan_id) ++station.scan_id;
  bool power_changed = iovar_word("mpc", 0) == 0;
  result = request_scan(ssid, length);
  if (station.scan_v2 && format_error(result)) {
    station.scan_v2 = false;
    result = request_scan(ssid, length);
  }
  if (result < 0) {
    if (power_changed) (void)iovar_word("mpc", 1);
    return result;
  }
  station.count = 0;
  station.scan_success = false;
  station.scan_length = length;
  if (length) memcpy(station.scan_ssid, ssid, length);
  station.scanning = true;
  station.scan_power_restore = power_changed;
  station.scan_deadline = clock_ticks() + SCAN_TICKS;
  station.scan_status = NULL;
  return 0;
}
static int abort_scan(void) {
  uint8_t request[SCAN_V2_BYTES + 4];
  unsigned size = scan_parameters(request, station.scan_v2, true);
  return brcm_usb_dcmd(WLC_SCAN, true, request, size);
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
    station.scan_success = status == EVENT_SUCCESS;
    finish_scan(status == EVENT_SUCCESS ? "complete" : "firmware ended the scan");
    return;
  }
  if (length < ESCAN_HEADER + BSS_INFO_SIZE) return;
  unsigned size = le32(data);
  if (size < ESCAN_HEADER + BSS_INFO_SIZE || size > length ||
      le16(data + 10) != 1) return;
  struct access_point candidate = {0};
  if (read_bss(data + ESCAN_HEADER, size - ESCAN_HEADER, &candidate) &&
      (!station.scan_length ||
       matches_ssid(&candidate, station.scan_ssid, station.scan_length)))
    record_bss(&candidate);
}

static int set_legacy_psk(const uint8_t *key, unsigned length) {
  /* Older Broadcom firmware accepts an ASCII passphrase or 64 hex digits. */
  uint8_t request[4 + PSK_BYTES + 2] = {0}; /* NUL plus native ABI alignment. */
  put16(request, length);
  put16(request + 2, 1); /* WSEC_PASSPHRASE */
  if (length) memcpy(request + 4, key, length);
  int result = brcm_usb_dcmd(WLC_SET_WSEC_PMK, true, request, sizeof(request));
  erase(request, sizeof(request));
  return result;
}

static int set_psk(const struct access_point *ap, const uint8_t *key,
                   unsigned length) {
  if (station.legacy_pmk) return set_legacy_psk(key, length);
  uint8_t request[4 + 128] = {0};
  if (length) {
    put16(request, PMK_BYTES);
    wpa2_derive_pmk(ap->ssid, ap->ssid_length, key, length, request + 4);
  }
  int result = brcm_usb_dcmd(WLC_SET_WSEC_PMK, true, request, sizeof(request));
  erase(request, sizeof(request));
  if (format_error(result)) {
    result = set_legacy_psk(key, length);
    if (result >= 0) station.legacy_pmk = true;
  }
  return result;
}

static int configure_authentication(const struct access_point *ap, const uint8_t *key,
                                    unsigned key_length) {
  static const uint8_t rsn[] = {
    48, 20, 1, 0,               /* RSN version 1. */
    0, 0x0f, 0xac, 4,           /* Group CCMP-128. */
    1, 0, 0, 0x0f, 0xac, 4,     /* Pairwise CCMP-128. */
    1, 0, 0, 0x0f, 0xac, 2,     /* PSK. */
    0, 0,
  };
  bool protected = ap->security == WPA2_PSK;
  int result = iovar_set("wpaie", rsn, protected ? sizeof(rsn) : 0);
  if (result == BCME_UNSUPPORTED) result = 0;
  if (result >= 0) result = iovar_word("wpa_auth", protected ? 0x80 : 0);
  if (result >= 0) {
    /* Open System for 802.11 authentication precedes WPA2 key exchange. */
    result = set_word(WLC_SET_AUTH, 0);
    if (result == BCME_UNSUPPORTED) result = iovar_word("auth", 0);
  }
  if (result >= 0) result = iovar_word("wsec", protected ? 4 : 0);
  if (result < 0) return result;
  result = iovar_word("sup_wpa", protected);
  if (result == BCME_UNSUPPORTED && !protected) return 0;
  if (result < 0 || !protected) return result;
  return set_psk(ap, key, key_length);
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
  if (autojoin.enabled && station.link != IDLE) retry_join(0);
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
    (void)set_psk(NULL, NULL, 0);
    (void)iovar_word("sup_wpa", 0);
  }
  return result;
}
static int start_join(const struct access_point *ap, const char *key_path) {
  if (!station.ready || station.scanning || station.link != IDLE) return -16;
  if (!ap->ssid_length || ap->security == OTHER_SECURITY) return -95;
  if ((ap->security == WPA2_PSK) != (key_path && *key_path)) return -22;
  if (key_path && strlen(key_path) >= KEY_PATH_BYTES) return -36;
  int disk = fs_mounted_disk();
  uint8_t key[PSK_BYTES + 2] = {0};
  int key_length = key_path ? wpa2_read_key(key_path, key) : 0;
  if (!station.ready) key_length = -19;
  int result = key_length;
  if (key_length >= 0)
    result = configure_authentication(ap, key, key_length);
  erase(key, sizeof(key));
  if (key_length < 0) return result;
  station.peer = *ap;
  if (result >= 0) result = request_join(ap);
  if (result < 0) {
    finish_link("join request failed", false);
    (void)service_link();
    return result;
  }
  station.peer_directed = station.scan_length != 0;
  station.key_disk = disk;
  station.key_path[0] = 0;
  if (key_path) memcpy(station.key_path, key_path, strlen(key_path) + 1);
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
    if (autojoin.enabled && station.peer.security == OPEN &&
        !same_address(bssid, autojoin.saved.bssid))
      finish_link("unexpected open network roam", true);
    return;
  }
  if (!same_address(bssid, station.peer.bssid) && !zero_address(bssid))
    return;
  if (type == WLC_EVENT_LINK && status == EVENT_NO_NETWORKS)
    finish_link("network unavailable", false);
  else if (type == WLC_EVENT_DEAUTH || type == WLC_EVENT_DEAUTH_IND ||
           type == WLC_EVENT_DISASSOC || type == WLC_EVENT_DISASSOC_IND ||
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
      (station.peer.security == OPEN || station.authorized)) {
    station.link = CONNECTED;
    if (autojoin.enabled) set_autojoin(true);
  }
}

static const struct access_point *select_saved_network(void) {
  const struct profile *p = &autojoin.saved;
  const struct access_point *best = NULL;
  for (unsigned i = 0; i < station.count; i++) {
    const struct access_point *ap = &station.aps[i];
    if (ap->security != p->security || !matches_ssid(ap, p->ssid, p->length))
      continue;
    /* Only WPA2 can authenticate another AP advertising the saved name. */
    bool original = same_address(ap->bssid, p->bssid);
    if (p->security == OPEN && !original) continue;
    if (!best || ap->rssi > best->rssi || (original && ap->rssi == best->rssi))
      best = ap;
  }
  return best;
}
static void service_autojoin(void) {
  if (!autojoin.enabled || station.link != IDLE || station.scanning ||
      (autojoin.waiting && !due(clock_ticks(), autojoin.retry_at)) ||
      !brcm_usb_attached()) return;
  if (fs_mounted_disk() != autojoin.disk) {
    retry_join(-19);
    return;
  }
  const struct profile *p = &autojoin.saved;
  autojoin.waiting = false;
  if (!autojoin.selecting) {
    int result = start_scan(p->ssid, p->directed ? p->length : 0);
    if (result < 0) retry_join(result);
    else autojoin.selecting = true;
    return;
  }
  autojoin.selecting = false;
  const struct access_point *ap = station.scan_success ? select_saved_network() : NULL;
  int result = ap ? start_join(ap, p->security == OPEN ? NULL : p->key_path) : -2;
  if (result < 0) retry_join(result);
}
static void service_station(void) {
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
void brcm_wifi_poll(void) {
  if (busy) return;
  busy = true;
  service_station();
  service_autojoin();
  busy = false;
}
bool brcm_wifi_connected(void) { return station.link == CONNECTED; }
void brcm_wifi_detached(void) {
  /* A persistent RX endpoint failure can leave the USB slot present. */
  if (station.ready && autojoin.enabled && brcm_usb_attached()) retry_join(-5);
  memset(&station, 0, sizeof(station));
  autojoin.selecting = false;
}

static void print_mac(const uint8_t *address) {
  static const char hex[] = "0123456789abcdef";
  for (unsigned i = 0; i < 6; i++) {
    if (i) console_putc(':');
    console_putc(hex[address[i] >> 4]);
    console_putc(hex[address[i] & 15]);
  }
}
static void print_ssid(const uint8_t *ssid, unsigned length) {
  static const char hex[] = "0123456789abcdef";
  if (!length) {
    console_write("<hidden>");
    return;
  }
  console_putc('"');
  for (unsigned i = 0; i < length; i++) {
    uint8_t byte = ssid[i];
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
  if (autojoin.saved.length) {
    console_write(autojoin.enabled ? "Autojoin enabled for " : "Autojoin paused for ");
    print_ssid(autojoin.saved.ssid, autojoin.saved.length);
    console_write(autojoin.saved.security == WPA2_PSK ? " (WPA2)" : " (open)");
    if (autojoin.waiting) {
      console_write("; retry pending");
      if (autojoin.error < 0) {
        console_write(" (error ");
        print_uint((uint32_t)-autojoin.error);
        console_putc(')');
      }
    }
    console_putc('\n');
  }
  if (!brcm_usb_attached()) {
    console_write("No supported FullMAC USB Wi-Fi adapter attached.\n");
    return;
  }
  console_write(brcm_usb_model());
  console_write("; ");
  if (!station.ready) console_write("radio off");
  else if (station.link != IDLE) {
    console_write(station.link == CONNECTED ? "connected to " : "joining ");
    print_ssid(station.peer.ssid, station.peer.ssid_length);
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
    print_ssid(ap->ssid, ap->ssid_length);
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
  int result = start_join(ap, *argument ? argument : NULL);
  if (result >= 0) set_autojoin(false);
  command_result(result, "Wi-Fi association started. Check wifi status.\n");
}
static void execute_command(const char *operation) {
  while (*operation == ' ') operation++;
  if (!*operation || str_eq(operation, "status")) print_status();
  else if (str_eq(operation, "init"))
    command_result(start_station(), "Wi-Fi radio ready.\n");
  else if (str_eq(operation, "save"))
    command_result(save_profile(), "Wi-Fi profile saved. Autojoin enabled.\n");
  else if (str_eq(operation, "forget"))
    command_result(forget_profile(), "Wi-Fi profile removed.\n");
  else if (str_eq(operation, "reconnect")) {
    if (!autojoin.saved.length) console_write("No saved Wi-Fi profile.\n");
    else if (station.link != IDLE || station.scanning)
      console_write("Wi-Fi busy. Disconnect first or wait for the scan.\n");
    else {
      set_autojoin(true);
      service_autojoin();
      print_status();
    }
  } else if (str_eq(operation, "off")) {
    set_autojoin(false);
    if (!station.ready) {
      print_status();
      return;
    }
    int result = set_word(WLC_DOWN, 0);
    if (result >= 0) {
      if (station.peer.security == WPA2_PSK) {
        (void)set_psk(NULL, NULL, 0);
        (void)iovar_word("sup_wpa", 0);
      }
      station.scanning = false;
      service_scan();
      uint16_t scan_id = station.scan_id;
      brcm_wifi_detached();
      station.scan_id = scan_id;
    }
    command_result(result, "Wi-Fi radio off.\n");
  } else if (operation[0] == 's' && operation[1] == 'c' &&
             operation[2] == 'a' && operation[3] == 'n' &&
             (!operation[4] || operation[4] == ' ')) {
    const char *ssid = operation + 4;
    while (*ssid == ' ') ssid++;
    int result = start_scan((const uint8_t *)ssid, strlen(ssid));
    if (result >= 0 && station.link == IDLE) set_autojoin(false);
    command_result(result, "Wi-Fi scan started. Check wifi list.\n");
  } else if (str_eq(operation, "list")) list_networks();
  else if (str_eq(operation, "disconnect")) {
    set_autojoin(false);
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
    console_write("wifi status | wifi init | wifi off | wifi scan [SSID] | wifi list\n"
                  "wifi join <number> [key-file] | wifi disconnect\n"
                  "wifi save | wifi reconnect | wifi forget\n");
}
void brcm_wifi_command(const char *operation) {
  if (busy) return;
  busy = true;
  service_station();
  execute_command(operation);
  busy = false;
}
