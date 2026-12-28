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

extern const uint8_t brcm43236b_firmware[], brcm43236b_firmware_end[];
static struct {
  struct brcm_usb_config config;
  unsigned slot;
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

bool brcm_usb_match(unsigned vendor, unsigned product) {
  return (vendor == 0x0a5c && (product == 0xbd17 || product == 0x0bdc)) ||
         (vendor == 0x13b1 && product == 0x0039);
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
        if (!endpoint || (d[2] & 0x70) || !packet || packet > 1024) return false;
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
void brcm_usb_attach(unsigned slot, const struct brcm_usb_config *config) {
  if (adapter.slot || !slot) return;
  adapter.slot = slot;
  adapter.config = *config;
}
void brcm_usb_detach(unsigned slot) {
  if (!slot || adapter.slot != slot) return;
  memset(&adapter, 0, sizeof(adapter));
  brcm_wifi_detached();
}

static bool boot_command(uint8_t request, unsigned length) {
  memset(control, 0, length);
  return xhci_control_transfer(adapter.slot, 0xc1, request, 0, 0,
                               control, length) == (int)length;
}
static bool supported_chip(uint32_t chip, uint32_t rev) {
  return rev == 3 && (chip == 43235 || chip == 43236 || chip == 43238);
}
static bool download_firmware(void) {
  const uint8_t *image = brcm43236b_firmware;
  unsigned length = (uintptr_t)brcm43236b_firmware_end - (uintptr_t)image;
  if (length < 28 || le32(image) != 0x30524448 || le32(image + 4) != length ||
      !(le32(image + 12) & 0x20) || le32(image + 16) > length - 28 ||
      le32(image + 8) != ~crc32(image + 12, length - 12))
    return false;
  if (!boot_command(DL_START, 8) || le32(control) != DL_WAITING ||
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
      if (!boot_command(DL_GETSTATE, 8)) return false;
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
  return boot_command(DL_GO, 8);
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
  if (!boot_command(DL_GETVER, 24)) return -5;
  bool already_running = le32(control) == POSTBOOT_ID;
  if (!already_running) {
    if (!supported_chip(le32(control), le32(control + 4))) return -95;
    if (!download_firmware()) return -5;
    for (unsigned retry = 0; retry < 10; retry++) {
      sleep_ticks(10);
      if (boot_command(DL_GETVER, 24) && le32(control) == POSTBOOT_ID) {
        already_running = true;
        break;
      }
    }
  }
  if (!already_running || !boot_command(DL_RESETCFG, 24)) return -5;
  adapter.started = true;
  /* The generic post-boot USB ID is shared with other Broadcom chips. */
  uint8_t revision[68] = {0};
  int result = brcm_usb_dcmd(WLC_GET_REVINFO, false, revision, sizeof(revision));
  if (result < 48 || !supported_chip(le32(revision + 44), le32(revision + 12))) {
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
