/* USB RNDIS WLAN station. Wire formats: MS-RNDIS, NDIS 5 802.11 OIDs.
 * BCM4320 IDs, scan delays and radio wake behavior follow the interoperability
 * notes in Linux drivers/net/wireless/legacy/rndis_wlan.c. The firmware
 * supplies 802.11 association and CCMP. Host EAPOL runs in wpa2.c. */
#include "rndis_wlan.h"
#include "usb.h"
#include "wpa2.h"

struct model {
  uint16_t vendor, product;
  const char *name;
  bool revision_a;
};
static const struct model models[] = {
  {0x0411,0x00bc,"Buffalo WLI-U2-KG125S",false},
  {0x0baf,0x011b,"USR5421",false},
  {0x050d,0x011b,"Belkin F5D7051",false},
  {0x1799,0x011b,"Belkin F5D7051",false},
  {0x13b1,0x0014,"Linksys WUSB54GS v2",false},
  {0x13b1,0x0026,"Linksys WUSB54GSC",false},
  {0x0b05,0x1717,"ASUS WL169gE",false},
  {0x0a5c,0xd11b,"Eminent EM4045",false},
  {0x1690,0x0715,"BT Voyager 1055",false},
  {0x13b1,0x000e,"Linksys WUSB54GS v1",true},
  {0x0baf,0x0111,"USR5420",true},
  {0x0411,0x004b,"Buffalo WLI-USB-G54",true}
};
static const struct model *identify(unsigned vendor, unsigned product) {
  for (unsigned i = 0; i < sizeof(models)/sizeof(models[0]); i++)
    if (models[i].vendor == vendor && models[i].product == product)
      return models + i;
  return NULL;
}
bool rndis_wlan_match(unsigned vendor, unsigned product) {
  return identify(vendor, product) != NULL;
}
static unsigned le16(const uint8_t *p) {
  return p[0] | ((unsigned)p[1] << 8);
}
static uint32_t le32(const uint8_t *p) {
  return le16(p) | (le16(p + 2) << 16);
}
static void put32(uint8_t *p, uint32_t v) {
  p[0] = v;
  p[1] = v >> 8;
  p[2] = v >> 16;
  p[3] = v >> 24;
}
static void erase(void *memory, unsigned length) {
  volatile uint8_t *p = memory;
  while (length--) *p++ = 0;
}
static bool same_mac(const uint8_t *a, const uint8_t *b) {
  return le32(a) == le32(b) && le16(a + 4) == le16(b + 4);
}
static bool unicast(const uint8_t *a) {
  return !(a[0] & 1) && (le32(a) || le16(a + 4));
}

/* Do not bind a phone or a generic RNDIS Ethernet interface. Check the
 * VID/PID before parsing, then check OID_GEN_PHYSICAL_MEDIUM at startup. */
bool rndis_wlan_parse(const uint8_t *d, unsigned size, struct rndis_wlan_config *out) {
  if (!d || !out || size < 9 || d[0] != 9 || d[1] != 2 || !d[5] ||
      le16(d + 2) != size) return false;
  unsigned master = 256, slave = 256;
  bool control = false;
  for (unsigned i = 9; i < size; i += d[i]) {
    const uint8_t *p = d + i;
    if (size - i < 2 || p[0] < 2 || p[0] > size - i) return false;
    if (p[1] == 4) {
      if (p[0] < 9) return false;
      control = !p[3] && ((p[5] == 2 && p[6] == 2 && p[7] == 255) ||
                           (p[5] == 239 && p[6] == 1 && p[7] == 1) ||
                           (p[5] == 224 && p[6] == 1 && p[7] == 3));
      if (control) {
        if (master != 256) return false;
        master = p[2];
      }
    } else if (control && p[1] == 36 && p[0] >= 3 && p[2] == 6) {
      if (p[0] < 5 || p[3] != master || p[4] == master) return false;
      slave = p[4];
    } else if (p[1] == 5 && p[0] < 7) return false;
  }
  if (master == 256) return false;
  struct rndis_wlan_config cfg = {.configuration = d[5], .control = master};
  bool data = false;
  for (unsigned i = 9; i < size; i += d[i]) {
    const uint8_t *p = d + i;
    if (p[1] == 4) {
      data = p[5] == 10 && !p[6] && !p[7] && p[2] != master &&
             (slave == 256 || p[2] == slave);
      if (data) {
        cfg.data = p[2];
        cfg.alternate = p[3];
        cfg.input = cfg.output = 0;
      }
    } else if (data && p[1] == 5 && (p[3] & 3) == 2) {
      unsigned packet = le16(p + 4), ep = p[2] & 15;
      if (!ep || p[2] & 0x70 || (packet != 8 && packet != 16 && packet != 32 &&
          packet != 64 && packet != 512 && packet != 1024)) return false;
      if (p[2] & 128) {
        cfg.input = ep;
        cfg.input_packet = packet;
      } else {
        cfg.output = ep;
        cfg.output_packet = packet;
      }
      if (cfg.input && cfg.output) {
        *out = cfg;
        return true;
      }
    }
  }
  return false;
}

enum {
  INIT = 2, HALT = 3, QUERY = 4, SET = 5, INDICATE = 7, KEEPALIVE = 8,
  OID_MEDIUM = 0x10202, OID_MAC = 0x1010101, OID_FILTER = 0x1010e,
  OID_BSSID = 0x0d010101, OID_SSID = 0x0d010102, OID_INFRA = 0x0d010108,
  OID_DISASSOCIATE = 0x0d010115, OID_AUTH = 0x0d010118, OID_PRIVACY = 0x0d010119,
  OID_SCAN = 0x0d01011a, OID_ENCRYPTION = 0x0d01011b, OID_ADD_KEY = 0x0d01011d,
  OID_ASSOC = 0x0d01011f, OID_LIST = 0x0d010217,
  MAX_APS = 64, ETH_MAX = 1514, HEADER = 44
};
struct ap {
  uint8_t bssid[6], ssid[32], rsn[257];
  unsigned length, channel, rsn_length;
  int rssi;
  enum { OPEN, PSK, UNSUPPORTED } security;
};
static struct {
  const struct model *model;
  struct rndis_wlan_config cfg;
  unsigned slot, count, misses;
  uint8_t mac[6];
  uint32_t id, scan_start, link_start, last_check;
  bool ready, radio, scanning, scan_retry, busy, associated, lost;
  enum { IDLE, JOINING, ONLINE } link;
  const char *status, *scan_status;
  struct ap aps[MAX_APS], peer;
  struct wpa2_session session;
} wlan;
static uint8_t control[16384], rx[4096] __attribute__((aligned(4096)));
static uint8_t tx[HEADER + ETH_MAX + 1];

void rndis_wlan_attach(unsigned slot, unsigned vendor, unsigned product,
                       const struct rndis_wlan_config *cfg) {
  const struct model *model = identify(vendor, product);
  if (!slot || wlan.slot || !model || !cfg || !cfg->output_packet) return;
  wlan.slot = slot;
  wlan.cfg = *cfg;
  wlan.model = model;
}
void rndis_wlan_detach(unsigned slot) {
  if (slot && slot == wlan.slot) {
    wpa2_clear(&wlan.session);
    memset(&wlan, 0, sizeof(wlan));
  }
}
bool rndis_wlan_attached(void) { return wlan.slot != 0; }
bool rndis_wlan_connected(void) { return wlan.link == ONLINE && !wlan.lost; }
const char *rndis_wlan_model(void) { return wlan.model ? wlan.model->name : NULL; }
bool rndis_wlan_mac(uint8_t address[6]) {
  if (!rndis_wlan_connected()) return false;
  memcpy(address, wlan.mac, 6);
  return true;
}

static bool submit(unsigned size) {
  return xhci_control_transfer(wlan.slot, 0x21, 0, 0, wlan.cfg.control,
                               control, size) == (int)size;
}
/* Encapsulated responses may arrive interleaved with asynchronous link
 * notifications, device keepalives and stale command completions. */
static unsigned exchange(unsigned type, unsigned length, unsigned limit) {
  if (!++wlan.id) wlan.id++;
  put32(control, type);
  put32(control + 4, length);
  put32(control + 8, wlan.id);
  if (!submit(length) || type == HALT) return 0;
  for (unsigned i = 0; i < 10 && wlan.slot; i++) {
    int got = xhci_control_transfer(wlan.slot, 0xa1, 1, 0, wlan.cfg.control,
                                    control, limit);
    /* Some USB stacks cap a single encapsulated response at 4 KiB.
     * Retry the same pending response before issuing another OID. */
    if (got < 0 && limit > 4096) {
      limit = 4096;
      continue;
    }
    if (got < 12) {
      sleep_ticks(2);
      continue;
    }
    uint32_t message = le32(control), size = le32(control + 4);
    if (size < 12 || size > (unsigned)got) return 0;
    if (message == (type | 0x80000000u) && le32(control + 8) == wlan.id)
      return size >= 16 && !le32(control + 12) ? size : 0;
    if (message == KEEPALIVE) {
      put32(control, KEEPALIVE | 0x80000000u);
      put32(control + 4, 16);
      put32(control + 12, 0);
      if (!submit(16)) return 0;
    } else if (message == INDICATE && le32(control + 8) == 0x4001000c &&
               wlan.associated) wlan.lost = true;
  }
  return 0;
}
static void prepare(unsigned oid, const uint8_t *value, unsigned length) {
  put32(control + 12, oid);
  put32(control + 16, length);
  put32(control + 20, length ? 20 : 0); /* relative to RequestId */
  put32(control + 24, 0);
  if (value) memcpy(control + 28, value, length);
  else memset(control + 28, 0, length);
}
static unsigned query(unsigned oid, const uint8_t **value) {
  /* Early firmware expects a dummy input buffer for the MAC and medium. */
  unsigned input = oid == OID_MAC ? 48 : oid == OID_MEDIUM ? 4 : 0;
  prepare(oid, NULL, input);
  unsigned size = exchange(QUERY, 28 + input, oid == OID_LIST ? sizeof(control) : 1024);
  if (size < 24) return 0;
  unsigned length = le32(control + 16), offset = le32(control + 20);
  if (offset < 16 || offset > size - 8 || length > size - 8 - offset) return 0;
  *value = control + 8 + offset;
  return length;
}
static bool set(unsigned oid, const uint8_t *value, unsigned length) {
  prepare(oid, value, length);
  return exchange(SET, 28 + length, 1024) != 0;
}
static bool word(unsigned oid, unsigned value) {
  uint8_t data[4];
  put32(data, value);
  return set(oid, data, sizeof(data));
}
static bool configure(bool psk) {
  return word(OID_INFRA, 1) && word(OID_AUTH, psk ? 7 : 0) &&
         word(OID_PRIVACY, psk ? 1 : 0) && word(OID_ENCRYPTION, psk ? 6 : 1);
}
static bool wake(void) {
  if (wlan.radio) return true;
  /* DISASSOCIATE powers down the RF section. A non-network SSID wakes it
   * without enabling wildcard associations. These bytes aren't key material. */
  uint8_t name[36] = {32,0,0,0,1,255};
  if (!secure_random(name + 6, 30))
    for (unsigned i = 6; i < 36; i++)
      name[i] = (uint8_t)(wlan.mac[i % 6] + i + clock_ticks());
  for (unsigned i = 6; i < 36; i++) name[i] = 1 + name[i] % 254;
  wlan.radio = configure(false) && set(OID_SSID, name, sizeof(name));
  return wlan.radio;
}
static bool initialize(void) {
  if (!wlan.slot) return false;
  if (wlan.ready) return wake();
  put32(control + 12, 1);
  put32(control + 16, 0);
  put32(control + 20, sizeof(rx));
  const uint8_t *p;
  if (exchange(INIT, 24, 1024) < 52 || le32(control + 28) ||
      le32(control + 36) < HEADER + ETH_MAX ||
      query(OID_MEDIUM, &p) != 4 || le32(p) != 1 ||
      query(OID_MAC, &p) != 6 || !unicast(p)) goto fail;
  memcpy(wlan.mac, p, 6);
  if (!word(OID_FILTER, 9) || !wake()) goto fail;
  wlan.ready = true;
  wlan.last_check = clock_ticks();
  return true;
fail:
  exchange(HALT, 12, 0);
  return false;
}

/* NDIS_WLAN_BSSID_EX uses byte offsets independent of the kernel's ABI.
 * IELength counts the timestamp, beacon interval and capability word. */
static bool decode_ap(struct ap *ap, const uint8_t *p, unsigned length) {
  if (length < 128 || !unicast(p + 4) || le32(p + 12) > 32 ||
      le32(p + 92) != 1 || (le16(p + 126) & 3) != 1) return false;
  unsigned ies = le32(p + 112), khz = le32(p + 72);
  if (ies < 12 || ies > length - 116) return false;
  if (khz == 2484000) ap->channel = 14;
  else if (khz >= 2412000 && khz <= 2472000 && !((khz - 2412000) % 5000))
    ap->channel = 1 + (khz - 2412000) / 5000;
  else return false;
  ap->rssi = (int32_t)le32(p + 52);
  if (ap->rssi < -128 || ap->rssi > 0) return false;
  memcpy(ap->bssid, p + 4, 6);
  ap->length = le32(p + 12);
  memcpy(ap->ssid, p + 16, ap->length);
  bool privacy = le32(p + 48) || (le16(p + 126) & 16);
  ap->rsn_length = 0;
  ap->security = privacy ? UNSUPPORTED : OPEN;
  for (unsigned off = 128; off < 116 + ies;) {
    const uint8_t *ie = p + off;
    unsigned remaining = 116 + ies - off;
    if (remaining < 2 || remaining < 2u + ie[1]) return false;
    if (ie[0] == 48) {
      if (ap->rsn_length) return false;
      ap->rsn_length = 2u + ie[1];
      memcpy(ap->rsn, ie, ap->rsn_length);
      ap->security = privacy && wpa2_ccmp_psk(ie + 2, ie[1]) ? PSK : UNSUPPORTED;
    } else if (ie[0] == 221 && ie[1] >= 4 && le32(ie + 2) == 0x01f25000 &&
               ap->security == OPEN) ap->security = UNSUPPORTED;
    off += 2u + ie[1];
  }
  return true;
}
static void scan_results(void) {
  uint32_t elapsed = clock_ticks() - wlan.scan_start;
  if (elapsed < (wlan.model->revision_a ? 100u : 300u)) return;
  const uint8_t *p;
  unsigned length = query(OID_LIST, &p);
  wlan.count = 0;
  if (length >= 4) {
    /* BCM4320 doesn't reliably report NumberOfItems. Use record boundaries. */
    for (unsigned at = 4; length - at >= 4 && wlan.count < MAX_APS;) {
      unsigned bytes = le32(p + at);
      if (bytes < 4 || bytes > length - at) break;
      if (decode_ap(&wlan.aps[wlan.count], p + at, bytes)) wlan.count++;
      at += bytes;
    }
  }
  if (!wlan.count && !wlan.model->revision_a && !wlan.scan_retry && elapsed < 600) {
    /* Firmware may need all six seconds. Avoid polling EP0 each tick. */
    wlan.scan_start += 300;
    wlan.scan_retry = true;
  } else {
    wlan.scanning = false;
    wlan.scan_status = length >= 4 ? "complete" : "failed";
  }
}
static bool disconnect(const char *why) {
  wlan.link = IDLE;
  wlan.lost = wlan.associated = false;
  wlan.misses = 0;
  wlan.status = why;
  wpa2_clear(&wlan.session);
  if (wlan.radio && !set(OID_DISASSOCIATE, NULL, 0)) return false;
  wlan.radio = false;
  return true;
}
static bool transmit(const void *frame, unsigned length) {
  if (length < 14 || length > ETH_MAX || !wlan.associated || wlan.lost) return false;
  unsigned bytes = HEADER + length;
  memset(tx, 0, HEADER);
  put32(tx, 1);
  put32(tx + 4, bytes);
  put32(tx + 8, HEADER - 8);
  put32(tx + 12, length);
  memcpy(tx + HEADER, frame, length);
  /* Short-packet termination, excluding the pad from MessageLength. */
  if (!(bytes % wlan.cfg.output_packet)) tx[bytes++] = 0;
  return xhci_bulk(wlan.slot, wlan.cfg.output, tx, bytes, false) == (int)bytes;
}
bool rndis_wlan_send(const void *frame, unsigned length) {
  return rndis_wlan_connected() && transmit(frame, length);
}
static bool install(bool pairwise, unsigned index, const uint8_t *key,
                    const uint8_t *rsc) {
  uint8_t data[48] = {0};
  put32(data, sizeof(data));
  put32(data + 4, pairwise ? 0xc0000000u : 0x20000000u | index);
  put32(data + 8, 16);
  memcpy(data + 12, wlan.peer.bssid, 6);
  if (rsc) memcpy(data + 24, rsc, 6);
  memcpy(data + 32, key, 16);
  bool ok = set(OID_ADD_KEY, data, sizeof(data));
  erase(data, sizeof(data));
  erase(control, 28 + sizeof(data));
  return ok && !wlan.lost;
}
static const struct wpa2_io key_io = {secure_random, transmit, install};

static void packets(unsigned size, void (*receive)(const uint8_t *, uint32_t)) {
  for (unsigned at = 0; size - at >= HEADER;) {
    const uint8_t *p = rx + at;
    unsigned bytes = le32(p + 4), offset = le32(p + 8), length = le32(p + 12);
    if (le32(p) != 1 || bytes < HEADER || bytes > size - at ||
        offset < HEADER - 8 || offset > bytes - 8 || length > bytes - 8 - offset ||
        length < 14 || length > ETH_MAX) return;
    const uint8_t *frame = p + 8 + offset;
    if (frame[12] == 0x88 && frame[13] == 0x8e) {
      if (wlan.associated && wlan.peer.security == PSK) {
        if (!wpa2_receive(&wlan.session, &key_io, frame, length)) {
          disconnect("WPA2 key exchange failed");
          return;
        }
        if (wlan.session.authorized) wlan.link = ONLINE;
      }
    } else if (receive && rndis_wlan_connected()) receive(frame, length);
    at += bytes;
  }
}
static void check_link(void) {
  uint32_t now = clock_ticks();
  if (wlan.link == JOINING && now - wlan.link_start >= 3000) {
    disconnect("join timed out");
    return;
  }
  if (now - wlan.last_check < (wlan.link == JOINING ? 25u : 150u)) return;
  wlan.last_check = now;
  const uint8_t *p;
  unsigned size = query(OID_BSSID, &p);
  if (wlan.link == IDLE) return; /* periodic control traffic keeps RNDIS awake */
  if (size != 6 || !same_mac(p, wlan.peer.bssid)) {
    if (wlan.associated && (size == 6 || ++wlan.misses >= 2)) wlan.lost = true;
    return;
  }
  wlan.misses = 0;
  if (wlan.associated) return;
  wlan.associated = true;
  if (wlan.peer.security == OPEN) {
    wlan.link = ONLINE;
    return;
  }
  /* Use the exact RSN IE sent by the radio if it exposes association IEs. */
  size = query(OID_ASSOC, &p);
  if (size >= 40) {
    unsigned length = le32(p + 16), offset = le32(p + 20);
    if (length && (offset < 40 || offset > size || length > size - offset ||
        !wpa2_association_ie(&wlan.session, p + offset, length)))
      disconnect("incompatible association RSN");
  }
}
void rndis_wlan_poll(void (*receive)(const uint8_t *, uint32_t)) {
  if (wlan.busy || !wlan.ready) return;
  wlan.busy = true;
  if (wlan.scanning) scan_results();
  check_link();
  if (wlan.lost) disconnect("link lost");
  int size = xhci_bulk_in_poll(wlan.slot, wlan.cfg.input, rx, sizeof(rx));
  if (size > 0) {
    if (wlan.associated) packets((unsigned)size, receive);
    xhci_bulk_in_poll(wlan.slot, wlan.cfg.input, rx, sizeof(rx));
  } else if (size < 0 && !xhci_control(wlan.slot, 2, 1, 0,
                                         128 | wlan.cfg.input, NULL, 0))
    disconnect("USB receive failed");
  wlan.busy = false;
}

static bool join(const struct ap *ap, const char *path) {
  if (!ap->length || ap->security == UNSUPPORTED || wlan.scanning) return false;
  if (wlan.link != IDLE) {
    if (!disconnect("disconnected")) return false;
    sleep_ticks(10);
  }
  bool psk = ap->security == PSK;
  if (psk) {
    uint8_t key[66], pmk[32];
    int n = wpa2_read_key(path, key);
    if (n > 0) wpa2_derive_pmk(ap->ssid, ap->length, key, n, pmk);
    erase(key, sizeof(key));
    bool ok = n > 0 && wpa2_begin(&wlan.session, wlan.mac, ap->bssid, pmk,
                                  ap->rsn, ap->rsn_length);
    erase(pmk, sizeof(pmk));
    if (!ok) return false;
  }
  uint8_t name[36] = {0};
  put32(name, ap->length);
  memcpy(name + 4, ap->ssid, ap->length);
  if (!wake() || !configure(psk) || !set(OID_BSSID, ap->bssid, 6) ||
      !set(OID_SSID, name, sizeof(name))) {
    disconnect("join request failed");
    return false;
  }
  wlan.peer = *ap;
  wlan.link = JOINING;
  wlan.status = NULL;
  wlan.link_start = clock_ticks();
  wlan.last_check = wlan.link_start - 25;
  return true;
}

static void print_ap(const struct ap *ap) {
  static const char hex[] = "0123456789abcdef";
  if (!ap->length) console_write("<hidden>");
  else {
    console_putc('"');
    for (unsigned i = 0; i < ap->length; i++) {
      unsigned c = ap->ssid[i];
      if (c < 32 || c > 126) {
        console_write("\\x");
        console_putc(hex[c >> 4]);
        console_putc(hex[c & 15]);
      } else {
        if (c == '"' || c == '\\') console_putc('\\');
        console_putc(c);
      }
    }
    console_putc('"');
  }
  console_write(" at ");
  for (unsigned i = 0; i < 6; i++) {
    if (i) console_putc(':');
    console_putc(hex[ap->bssid[i] >> 4]);
    console_putc(hex[ap->bssid[i] & 15]);
  }
}
static void status(void) {
  console_write(wlan.model->name);
  console_write("; ");
  if (!wlan.ready) console_write("radio off");
  else if (wlan.link != IDLE) {
    console_write(wlan.link == ONLINE ? "connected to " : "joining ");
    print_ap(&wlan.peer);
  } else {
    console_write(wlan.radio ? "radio ready" : "radio idle");
    if (wlan.status) {
      console_write("; ");
      console_write(wlan.status);
    }
  }
  if (wlan.scanning) console_write("; scanning");
  else if (wlan.scan_status) {
    console_write("; scan ");
    console_write(wlan.scan_status);
  }
  console_putc('\n');
}
static void list(void) {
  if (wlan.scanning) {
    console_write("Wi-Fi scan in progress.\n");
    return;
  }
  if (!wlan.count) console_write("No Wi-Fi scan results. Run wifi scan.\n");
  for (unsigned i = 0; i < wlan.count; i++) {
    const struct ap *ap = &wlan.aps[i];
    print_uint(i + 1);
    console_write("  ");
    print_ap(ap);
    console_write("  channel ");
    print_uint(ap->channel);
    console_write("  ");
    if (ap->rssi < 0) console_putc('-');
    print_uint(-ap->rssi);
    console_write(" dBm  ");
    console_write(ap->security == OPEN ? "open\n" : ap->security == PSK
                  ? "WPA2-PSK/CCMP\n" : "unsupported security\n");
  }
}
static void join_command(const char *args) {
  while (*args == ' ') args++;
  unsigned n = 0;
  while (*args >= '0' && *args <= '9' && n <= MAX_APS)
    n = 10 * n + (*args++ - '0');
  if (!n || n > wlan.count || (*args && *args != ' ')) {
    console_write("Use wifi join <number> [key-file] with an entry from wifi list.\n");
    return;
  }
  while (*args == ' ') args++;
  const struct ap *ap = wlan.aps + n - 1;
  if (ap->security == OPEN && *args)
    console_write("This network is open. Use wifi join <number>.\n");
  else if (ap->security == PSK && !*args)
    console_write("This network requires a key file. Use wifi join <number> <key-file>.\n");
  else if (ap->security == UNSUPPORTED || !ap->length)
    console_write("Select a visible open or WPA2-PSK/CCMP network.\n");
  else console_write(join(ap, args) ? "Wi-Fi association started. Check wifi status.\n"
                                    : "Wi-Fi join failed. Check key file and radio status.\n");
}
void rndis_wlan_command(const char *op) {
  if (!wlan.slot) {
    console_write("No supported RNDIS Wi-Fi adapter attached.\n");
    return;
  }
  if (wlan.busy) return;
  wlan.busy = true;
  while (*op == ' ') op++;
  if (!*op || str_eq(op, "status")) status();
  else if (str_eq(op, "init"))
    console_write(initialize() ? "Wi-Fi radio ready.\n" : "Wi-Fi initialization failed.\n");
  else if (str_eq(op, "list")) list();
  else if (str_eq(op, "scan")) {
    if (wlan.scanning || wlan.link == JOINING) console_write("Wi-Fi is busy.\n");
    else if (!initialize() || !word(OID_SCAN, 1)) console_write("Wi-Fi scan failed.\n");
    else {
      wlan.count = 0;
      wlan.scanning = true;
      wlan.scan_retry = false;
      wlan.scan_start = clock_ticks();
      console_write("Wi-Fi scan started. Check wifi list.\n");
    }
  } else if (str_eq(op, "off")) {
    if (wlan.ready) {
      disconnect(NULL);
      word(OID_FILTER, 0);
      exchange(HALT, 12, 0);
    }
    wlan.ready = wlan.radio = wlan.scanning = false;
    wlan.count = 0;
    wlan.scan_status = NULL;
    console_write("Wi-Fi radio off.\n");
  } else if (str_eq(op, "disconnect")) {
    if (wlan.link == IDLE) console_write("Wi-Fi is disconnected.\n");
    else console_write(disconnect("disconnected") ? "Wi-Fi disconnected.\n"
                                                 : "Wi-Fi disassociation failed.\n");
  } else if (op[0] == 'j' && op[1] == 'o' && op[2] == 'i' && op[3] == 'n' &&
             (!op[4] || op[4] == ' ')) join_command(op + 4);
  else console_write("wifi status | wifi init | wifi off | wifi scan | wifi list\n"
                     "wifi join <number> [key-file] | wifi disconnect\n");
  wlan.busy = false;
}
