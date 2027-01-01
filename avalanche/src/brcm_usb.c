/* SPDX-License-Identifier: ISC
 * USB boot and BCDC protocol adapted from brcmfmac.
 * Copyright (c) 2010, 2011 Broadcom Corporation
 * See vendor/brcmfmac/LICENSE and vendor/brcmfmac/UPSTREAM.md.
 */
#include "brcm_usb.h"
#include "brcm_wifi.h"
#include "usb.h"

enum {
  DL_GETSTATE = 0, DL_GO = 2, DL_START = 3, DL_GETVER = 5, DL_RESETCFG = 8,
  DL_WAITING = 0, DL_READY = 1, DL_RUNNABLE = 4, POSTBOOT_ID = 0xa123,
  BCDC_HEADER = 16, DATA_HEADER = 4, WLC_GET_REVINFO = 98, WLC_GET_VAR = 262
};

extern const uint8_t brcm43143_firmware[], brcm43143_firmware_end[];
extern const uint8_t brcm43236b_firmware[], brcm43236b_firmware_end[];
extern const uint8_t brcm43242a_firmware[], brcm43242a_firmware_end[];
extern const uint8_t brcm43569_firmware[], brcm43569_firmware_end[];
extern const uint8_t brcm4373_firmware[], brcm4373_firmware_end[];

enum firmware_family { UNKNOWN, BCM43143, BCM43236B, BCM43242A, BCM43569, CYW4373 };
static const struct firmware_image {
  const char *model;
  const uint8_t *first, *end;
} images[] = {
    [UNKNOWN] = {"Broadcom USB Wi-Fi", NULL, NULL},
    [BCM43143] = {"Broadcom BCM43143", brcm43143_firmware, brcm43143_firmware_end},
    [BCM43236B] = {"Broadcom BCM43236B", brcm43236b_firmware, brcm43236b_firmware_end},
    [BCM43242A] = {"Broadcom BCM43242A", brcm43242a_firmware, brcm43242a_firmware_end},
    [BCM43569] = {"Broadcom BCM43566/43569", brcm43569_firmware, brcm43569_firmware_end},
    [CYW4373] = {"Cypress CYW4373", brcm4373_firmware, brcm4373_firmware_end},
};
static const struct brcm_usb_id {
  uint16_t vendor, product;
  enum firmware_family family;
} usb_ids[] = {
    {0x0a5c, 0xbd1e, BCM43143}, {0x0a5c, 0xbd17, BCM43236B},
    {0x0a5c, 0xbd1f, BCM43242A}, {0x0a5c, 0xbd27, BCM43569},
    {0x13b1, 0x0039, BCM43236B}, {0x043e, 0x3101, BCM43242A},
    {0x04b4, 0xbd29, CYW4373},
    {0x0a5c, 0x0bdc, UNKNOWN}, {0x04b4, 0x0bdc, UNKNOWN},
};
static struct {
  struct brcm_usb_config config;
  unsigned slot;
  uint32_t chip;
  enum firmware_family family;
  uint16_t request_id;
  bool ready, started, polling, rx_recovered;
  uint8_t mac[6];
} adapter;
static uint8_t control[2048] __attribute__((aligned(4096)));
static uint8_t rx[1600] __attribute__((aligned(4096)));
static uint8_t tx[DATA_HEADER + 1514];

static uint32_t le32(const uint8_t *p) {
  return p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}
static void put32(uint8_t *p, uint32_t value) {
  for (unsigned n = 0; n < 4; n++) p[n] = value >> (8 * n);
}
static void wipe(uint8_t *data, unsigned size) {
  volatile uint8_t *bytes = data;
  while (size--) *bytes++ = 0;
}

static const struct brcm_usb_id *find_usb_id(unsigned vendor, unsigned product) {
  for (unsigned n = 0; n < sizeof(usb_ids) / sizeof(usb_ids[0]); n++)
    if (usb_ids[n].vendor == vendor && usb_ids[n].product == product)
      return &usb_ids[n];
  return NULL;
}
bool brcm_usb_match(unsigned vendor, unsigned product) {
  return find_usb_id(vendor, product) != NULL;
}
bool brcm_usb_parse(const uint8_t *data, unsigned size,
                    struct brcm_usb_config *out) {
  if (size < 9 || data[0] != 9 || data[1] != 2 || !data[5] ||
      (data[2] | ((unsigned)data[3] << 8)) != size)
    return false;
  struct brcm_usb_config candidate = {.configuration = data[5]};
  struct brcm_usb_config found = {0};
  bool wlan = false;
  for (unsigned at = 9; at < size;) {
    const uint8_t *d = data + at;
    if (size - at < 2 || d[0] < 2 || d[0] > size - at) return false;
    if (d[1] == 4) {
      if (d[0] < 9) return false;
      if (candidate.input && candidate.output && !found.input) found = candidate;
      candidate = (struct brcm_usb_config){.configuration = data[5],
                                          .interface = d[2]};
      wlan = !d[3] && d[5] == 0xff && d[6] == 2 && d[7] == 0xff;
    } else if (d[1] == 5 && wlan) {
      if (d[0] < 7) return false;
      if ((d[3] & 3) == 2) {
        unsigned endpoint = d[2] & 15;
        unsigned packet = d[4] | ((unsigned)d[5] << 8);
        if (!endpoint || (d[2] & 0x70) ||
            (packet != 8 && packet != 16 && packet != 32 && packet != 64 &&
             packet != 512 && packet != 1024)) return false;
        if ((d[2] & 0x80) && !candidate.input) {
          candidate.input = endpoint;
          candidate.input_packet = packet;
        } else if (!(d[2] & 0x80) && !candidate.output) {
          candidate.output = endpoint;
          candidate.output_packet = packet;
        }
      }
    }
    at += d[0];
  }
  if (!found.input) found = candidate;
  if (!found.input || !found.output) return false;
  *out = found;
  return true;
}

bool brcm_usb_attached(void) { return adapter.slot != 0; }
uint32_t brcm_usb_chip(void) { return adapter.ready ? adapter.chip : 0; }
const char *brcm_usb_model(void) {
  switch (brcm_usb_chip()) {
  case 43235: return "Broadcom BCM43235";
  case 43238: return "Broadcom BCM43238";
  case 43566: return "Broadcom BCM43566";
  case 43569: return "Broadcom BCM43569";
  default: return images[adapter.family].model;
  }
}
void brcm_usb_attach(unsigned slot, unsigned vendor, unsigned product,
                     const struct brcm_usb_config *config) {
  const struct brcm_usb_id *id = find_usb_id(vendor, product);
  if (adapter.slot || !slot || !id) return;
  adapter.slot = slot;
  adapter.family = id->family;
  adapter.config = *config;
}
void brcm_usb_detach(unsigned slot) {
  if (!slot || adapter.slot != slot) return;
  memset(&adapter, 0, sizeof(adapter));
  brcm_wifi_detached();
}

static int boot_command(uint8_t request, unsigned length) {
  memset(control, 0, length);
  return xhci_control_transfer(adapter.slot, 0xc1, request, 0, 0, control, length);
}
static enum firmware_family identify_chip(uint32_t chip, uint32_t revision) {
  switch (chip) {
  case 43143: return BCM43143;
  case 43235:
  case 43236:
  case 43238: return revision == 3 ? BCM43236B : UNKNOWN;
  case 43242: return BCM43242A;
  case 43566:
  case 43569: return BCM43569;
  case 0x4373: return CYW4373;
  default: return UNKNOWN;
  }
}
static bool download_firmware(const struct firmware_image *firmware) {
  const uint8_t *image = firmware->first;
  unsigned length = (uintptr_t)firmware->end - (uintptr_t)image;
  if (length < 28 || le32(image) != 0x30524448 || le32(image + 4) != length ||
      !(le32(image + 12) & 0x20) || le32(image + 16) > length - 28)
    return false;
  unsigned version = le32(image + 12) >> 16;
  /* TRX v1 uses the plain whole-file CRC. The ROM validates the v2 image,
   * including headers for which that v1 CRC does not apply. */
  if ((version != 1 && version != 2) ||
      (version == 1 && le32(image + 8) != ~crc32(image + 12, length - 12)))
    return false;
  if (boot_command(DL_START, 8) != 8 || le32(control) != DL_WAITING ||
      le32(control + 4))
    return false;
  for (unsigned sent = 0; sent < length;) {
    unsigned count = length - sent;
    if (count > 1500) count = 1500;
    /* A short USB packet terminates each boot ROM transfer. */
    if (!(count % 64) || !(count % adapter.config.output_packet)) count -= 4;
    if (xhci_bulk(adapter.slot, adapter.config.output, (void *)(image + sent),
                   count, false) != (int)count)
      return false;
    sent += count;
    bool acknowledged = false;
    for (unsigned retry = 0; retry < 20; retry++) {
      if (boot_command(DL_GETSTATE, 8) != 8) return false;
      uint32_t state = le32(control), loaded = le32(control + 4);
      if ((state != DL_WAITING && state != DL_READY && state != DL_RUNNABLE) ||
          loaded > sent)
        return false;
      if (loaded == sent && (sent < length || state == DL_RUNNABLE)) {
        acknowledged = true;
        break;
      }
      sleep_ticks(1);
    }
    if (!acknowledged) return false;
  }
  /* Some boards disconnect while switching from the ROM to the runtime. */
  (void)boot_command(DL_GO, 8);
  return true;
}

int brcm_usb_dcmd(uint32_t command, bool set, void *payload, unsigned length) {
  if (!adapter.started) return -19;
  if (length > sizeof(control) - BCDC_HEADER || (length && !payload)) return -22;
  unsigned total = BCDC_HEADER + length;
  unsigned id = ++adapter.request_id;
  memset(control, 0, BCDC_HEADER);
  put32(control, command);
  put32(control + 4, length);
  put32(control + 8, (id << 16) | (set ? 2u : 0));
  if (length) memcpy(control + BCDC_HEADER, payload, length);
  int result = -5;
  unsigned slot = adapter.slot, interface = adapter.config.interface;
  if (xhci_control_transfer(slot, 0x21, 0, 0, interface, control, total) != (int)total)
    goto done;
  for (unsigned attempt = 0; attempt < 3; attempt++) {
    int bytes = xhci_control_transfer(slot, 0xa1, 1, 0, interface, control, total);
    if (bytes < BCDC_HEADER || (unsigned)bytes > total) break;
    uint32_t flags = le32(control + 8);
    if (flags >> 16 != id) continue;
    if (le32(control) != command || (flags & 0xf000)) break;
    if (flags & 1) {
      int status = (int32_t)le32(control + 12);
      result = status < 0 ? status : -5;
      break;
    }
    if (!set) {
      result = bytes - BCDC_HEADER;
      if (result) memcpy(payload, control + BCDC_HEADER, result);
    } else result = 0;
    break;
  }
done:
  wipe(control, total);
  return result;
}

int brcm_usb_start(void) {
  if (!adapter.slot) return -19;
  if (adapter.ready) return 0;
  if (boot_command(DL_GETVER, 24) < 8) return -5;
  bool already_running = le32(control) == POSTBOOT_ID;
  if (!already_running) {
    enum firmware_family family = identify_chip(le32(control), le32(control + 4));
    if (family == UNKNOWN) return -95;
    if (!download_firmware(&images[family])) return -5;
    for (unsigned retry = 0; retry < 10; retry++) {
      sleep_ticks(10);
      xhci_service_ports();
      if (adapter.slot && boot_command(DL_GETVER, 24) >= 8 &&
          le32(control) == POSTBOOT_ID) {
        already_running = true;
        break;
      }
    }
  }
  if (!already_running) return -5;
  /* RESETCFG is optional on firmware that does not use single enumeration. */
  (void)boot_command(DL_RESETCFG, 24);
  adapter.started = true;
  /* The generic post-boot USB ID is shared with other Broadcom chips. */
  uint8_t revision[68] = {0};
  int result = brcm_usb_dcmd(WLC_GET_REVINFO, false, revision, sizeof(revision));
  uint32_t chip = le32(revision + 44);
  enum firmware_family family = identify_chip(chip, le32(revision + 12));
  if (result < 48 || family == UNKNOWN) {
    adapter.started = false;
    return result < 0 ? result : -95;
  }
  uint8_t address[] = "cur_etheraddr";
  result = brcm_usb_dcmd(WLC_GET_VAR, false, address, sizeof(address));
  unsigned any = 0;
  for (unsigned n = 0; n < 6; n++) any |= address[n];
  if (result < 6 || !any || (address[0] & 1)) {
    adapter.started = false;
    return result < 0 ? result : -5;
  }
  memcpy(adapter.mac, address, sizeof(adapter.mac));
  adapter.chip = chip;
  adapter.family = family;
  adapter.rx_recovered = false;
  adapter.ready = true;
  return 0;
}

bool brcm_usb_mac(uint8_t address[6]) {
  if (!adapter.ready) return false;
  memcpy(address, adapter.mac, sizeof(adapter.mac));
  return true;
}
bool brcm_usb_send(const void *frame, unsigned length) {
  if (!adapter.ready || length < 14 || length > 1514) return false;
  memset(tx, 0, DATA_HEADER);
  tx[0] = 0x20; /* BCDC version 2, interface 0, no checksum offload. */
  memcpy(tx + DATA_HEADER, frame, length);
  unsigned size = length + DATA_HEADER;
  unsigned slot = adapter.slot, endpoint = adapter.config.output;
  if (xhci_bulk(slot, endpoint, tx, size, false) != (int)size) return false;
  return size % adapter.config.output_packet ||
         xhci_bulk(slot, endpoint, tx, 0, false) == 0;
}
void brcm_usb_poll(void (*receive)(const uint8_t *, uint32_t)) {
  if (!adapter.ready || adapter.polling) return;
  adapter.polling = true;
  int count = xhci_bulk_in_poll(adapter.slot, adapter.config.input, rx, sizeof(rx));
  if (count < 0) {
    if (!adapter.rx_recovered &&
        xhci_control(adapter.slot, 2, 1, 0, 0x80 | adapter.config.input, NULL, 0))
      adapter.rx_recovered = true;
    else {
      adapter.ready = adapter.started = false;
      brcm_wifi_detached();
    }
  } else if (count) {
    adapter.rx_recovered = false;
    unsigned offset = DATA_HEADER + (unsigned)rx[3] * 4;
    if (count >= DATA_HEADER && (rx[0] >> 4) == 2 && !(rx[2] & 15) &&
        (unsigned)count >= offset + 14) {
      const uint8_t *frame = rx + offset;
      unsigned length = (unsigned)count - offset;
      if (frame[12] == 0x88 && frame[13] == 0x6c)
        brcm_wifi_event(frame, length);
      else if (receive && length <= 1514 && brcm_wifi_connected())
        receive(frame, length);
    }
  }
  adapter.polling = false;
}
