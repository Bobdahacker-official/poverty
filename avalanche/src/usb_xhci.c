#include "usb.h"
#include "bluetooth_discovery.h"
#include "bluetooth_usb.h"
#include "bluetooth_hid.h"
#include "bluetooth_l2cap.h"
#include "brcm_usb.h"
#include "rndis_wlan.h"
#include "mtk_bluetooth.h"
#include "rtw8821cu.h"
#define SLOTS 8
#define RING_SIZE 64
#define DMA_PAGE 4096
#define CONTROL_MAX 16384
enum { EP_RUNNING = 1, EP_HALTED = 2, EP_STOPPED = 3 };
struct trb {
  uint64_t parameter;
  uint32_t status;
  volatile uint32_t control;
};
struct ring {
  struct trb *trb;
  unsigned tail, cycle;
};
struct endpoint {
  struct ring ring;
  uint64_t awaited, control_data;
  unsigned expected, actual, code;
  bool pending, configured, short_data;
};
struct device {
  uint8_t output[2048] __attribute__((aligned(2048)));
  uint8_t input[2112] __attribute__((aligned(DMA_PAGE)));
  struct endpoint ep[32];
  uint8_t descriptor[2048];
  uint8_t report[272] __attribute__((aligned(512)));
  uint8_t old_keys[6], modifiers;
  unsigned slot, port, speed, packet, hid, hid_ep, hid_packet;
  unsigned route, depth, tt_slot, tt_port;
  unsigned hub_ports, hub_connected;
  bool used, hid_pending;
};
static struct device devices[SLOTS];
/* Allocate each hardware ring separately from its software producer state. */
#define RING_BYTES (RING_SIZE * sizeof(struct trb))
_Static_assert(RING_BYTES >= 64 && !(DMA_PAGE % RING_BYTES), "xHCI ring segment size");
static struct trb command_trbs[RING_SIZE] __attribute__((aligned(RING_BYTES)));
static struct trb transfer_trbs[SLOTS][32][RING_SIZE] __attribute__((aligned(DMA_PAGE)));
static struct ring commands;
static struct trb events[256] __attribute__((aligned(4096)));
static struct {
  uint64_t base;
  uint32_t size, reserved;
} segment __attribute__((aligned(64)));
static uint64_t dcbaa[256] __attribute__((aligned(64)));
static uint64_t scratch_list[1024] __attribute__((aligned(4096)));
static uint8_t scratch[1024][4096] __attribute__((aligned(4096)));
static uint8_t bounce[4096] __attribute__((aligned(4096)));
/* Keep a whole RNDIS BSS list in one data TRB within a 64 KiB DMA window. */
static uint8_t control_dma[CONTROL_MAX] __attribute__((aligned(CONTROL_MAX)));
static volatile uint32_t *cap, *op, *runtime, *doorbells;
static unsigned context_bytes, event_head, event_cycle, ports;
static uint64_t awaited;
static unsigned command_code, command_slot;
static bool running, polling, command_done;
static bool port_present[64], port_pending[64];
static uint32_t port_changed[64];
struct port_protocol {
  uint8_t major, slot_type, speed[16];
};
static struct port_protocol port_protocols[64];
static struct {
  unsigned slot, input, output, output_packet;
  uint8_t mac[6];
} ethernet;
static uint8_t ethernet_rx[1536] __attribute__((aligned(4096)));
#define USB_AUDIO_PACKETS 32
#define USB_AUDIO_BYTES 192
static struct {
  unsigned slot, interface, alternate, endpoint, packet;
  unsigned head, tail, pending, completed;
  bool rate_control, active, unusable;
  int error;
  struct { uint64_t address; unsigned bytes; } transfers[USB_AUDIO_PACKETS];
} uac;
static uint8_t uac_packets[USB_AUDIO_PACKETS][256] __attribute__((aligned(4096)));
static struct {
  unsigned slot, event_used;
  uint8_t event[257];
  uint8_t request_type, interface, reply[9];
  unsigned exchange_opcode, exchange_size;
  bool exchange_ok, control_verified;
  unsigned acl_in, acl_out, acl_in_packet, acl_out_packet;
  unsigned acl_limit, acl_credits, acl_outstanding, acl_used;
  bool acl_query;
  uint8_t acl_data[1028];
} bluetooth;
static struct {
  enum bluetooth_pair_state state;
  uint8_t address[6], key_address[6], key[16], next[25];
  uint8_t candidate_key[16];
  bool have_key, have_candidate_key, link, display_passkey;
  unsigned hid_devices;
  unsigned handle, error, next_size, phase;
  uint16_t opcode;
  uint32_t deadline, number;
} pairing;
static uint8_t acl_chunk[1024] __attribute__((aligned(4096)));
static bool bluetooth_send_command(uint8_t *data, unsigned size) {
  unsigned type = bluetooth.request_type;
  return xhci_control(bluetooth.slot, type, 0, 0,
                      type == 0x21 ? bluetooth.interface : 0, data, size);
}
static void pair_queue(unsigned opcode, const uint8_t *data, unsigned length) {
  pairing.next[0] = opcode;
  pairing.next[1] = opcode >> 8;
  pairing.next[2] = length;
  if (length) memcpy(pairing.next + 3, data, length);
  pairing.next_size = length + 3;
}
static void pair_deadline(unsigned ticks) { pairing.deadline = clock_ticks() + ticks; }
void usb_bluetooth_forget(void) {
  if (!__builtin_memcmp(pairing.key_address, pairing.address, 6)) {
    memset(pairing.key, 0, sizeof(pairing.key));
    pairing.have_key = false;
  }
}
static void pair_close(unsigned error) {
  bluetooth_hid_reset();
  l2cap_reset();
  bluetooth.acl_limit = bluetooth.acl_credits =
      bluetooth.acl_outstanding = bluetooth.acl_used = 0;
  bluetooth.acl_query = false;
  pairing.display_passkey = false;
  pairing.number = 0;
  memset(pairing.candidate_key, 0, sizeof(pairing.candidate_key));
  pairing.error = error;
  pairing.have_candidate_key = false;
  if (pairing.link) {
    uint8_t parameters[] = {pairing.handle, pairing.handle >> 8, 0x13};
    pair_queue(0x0406, parameters, sizeof(parameters));
    pairing.state = BT_PAIR_DISCONNECTING;
    pair_deadline(300);
  } else {
    pairing.next_size = 0;
    pairing.state = error ? BT_PAIR_FAILED : BT_PAIR_IDLE;
  }
}
int usb_bluetooth_pair(const uint8_t address[6]) {
  if (!bluetooth.slot) return -19;
  enum bluetooth_scan_state scan = usb_bluetooth_state();
  if ((scan != BT_IDLE && scan != BT_FAILED) ||
      (pairing.state != BT_PAIR_IDLE && pairing.state != BT_PAIR_FAILED))
    return -16;
  bool nonzero = false;
  for (unsigned i = 0; i < 6; i++) nonzero |= address[i] != 0;
  if (!nonzero) return -22;
  memcpy(pairing.address, address, 6);
  pairing.hid_devices = bluetooth_discovery_hid(address);
  pairing.error = pairing.phase = 0;
  pairing.have_candidate_key = pairing.link = false;
  pairing.state = BT_PAIR_STARTING;
  pair_queue(0x0c03, NULL, 0);
  pair_deadline(300);
  return 0;
}
unsigned usb_bluetooth_pair_state(uint32_t *number, unsigned *error) {
  if (number) *number = pairing.number;
  if (error) *error = pairing.error;
  if (pairing.display_passkey && pairing.state == BT_PAIR_AUTHENTICATING)
    return BT_PAIR_PASSKEY;
  return pairing.state;
}
void usb_bluetooth_confirm(bool accept) {
  if (pairing.state != BT_PAIR_CONFIRM) return;
  pair_queue(accept ? 0x042c : 0x042d, pairing.address, 6);
  pairing.state = BT_PAIR_AUTHENTICATING;
  pair_deadline(3000);
}
void usb_bluetooth_disconnect(void) {
  if (pairing.state == BT_PAIR_CONNECTED && bluetooth_hid_close()) return;
  if (pairing.state == BT_PAIR_CONNECTING && !pairing.link) {
    pair_queue(0x0408, pairing.address, 6);
    pairing.error = 0;
    pairing.state = BT_PAIR_DISCONNECTING;
    pair_deadline(300);
  } else if (pairing.state != BT_PAIR_IDLE && pairing.state != BT_PAIR_DISCONNECTING)
    pair_close(0);
}
static void pair_command_event(const uint8_t *event, unsigned size) {
  bool complete = event[0] == 0x0e;
  if (size < 6) return;
  unsigned opcode = complete ? event[3] | (event[4] << 8)
                             : event[4] | (event[5] << 8);
  unsigned status = event[complete ? 5 : 2];
  if (opcode != pairing.opcode) return;
  if (status) {
    if (pairing.state == BT_PAIR_DISCONNECTING) {
      pairing.error = status;
      return;
    }
    pair_close(status);
    return;
  }
  if (pairing.state == BT_PAIR_DISCONNECTING && opcode == 0x0408) {
    pairing.state = pairing.error ? BT_PAIR_FAILED : BT_PAIR_IDLE;
    return;
  }
  if (pairing.state != BT_PAIR_STARTING || !complete) return;
  if (pairing.phase++ == 0) {
    const uint8_t events[] = {3, 5, 6, 8, 0x16, 0x17, 0x18, 0x31, 0x32,
                             0x33, 0x34, 0x36, 0x3b};
    uint8_t mask[8] = {0};
    for (unsigned i = 0; i < sizeof(events); i++) {
      unsigned bit = events[i] - 1;
      mask[bit / 8] |= 1u << (bit % 8);
    }
    pair_queue(0x0c01, mask, sizeof(mask));
  } else if (pairing.phase == 2) {
    const uint8_t enabled = 1;
    pair_queue(0x0c56, &enabled, 1);
  } else {
    uint8_t parameters[13] = {0};
    memcpy(parameters, pairing.address, 6);
    parameters[6] = 0x18;
    parameters[7] = 0xcc;
    parameters[8] = 1;
    uint16_t offset;
    if (bluetooth_discovery_page(pairing.address, parameters + 8, &offset)) {
      parameters[10] = offset;
      parameters[11] = offset >> 8;
    }
    parameters[12] = 1;
    pair_queue(0x0405, parameters, sizeof(parameters));
    pairing.state = BT_PAIR_CONNECTING;
    pair_deadline(1500);
  }
}
static void pairing_event(const uint8_t *event, unsigned size) {
  if (pairing.state == BT_PAIR_IDLE || pairing.state == BT_PAIR_FAILED) return;
  unsigned code = event[0];
  if (code == 0x0e || code == 0x0f) {
    pair_command_event(event, size);
    return;
  }
  if (code == 3 && size == 13 &&
      (pairing.state == BT_PAIR_CONNECTING || pairing.state == BT_PAIR_DISCONNECTING) &&
      !__builtin_memcmp(event + 5, pairing.address, 6)) {
    if (event[2] || event[11] != 1) {
      pair_close(event[2] ? event[2] : 0x12);
      return;
    }
    pairing.handle = (event[3] | (event[4] << 8)) & 0x0fff;
    pairing.link = true;
    if (pairing.state == BT_PAIR_DISCONNECTING) {
      pair_close(pairing.error);
      return;
    }
    pair_queue(0x0411, event + 3, 2);
    pairing.state = BT_PAIR_AUTHENTICATING;
    pair_deadline(3000);
  } else if (code == 5 && size >= 6 && pairing.link &&
             (event[3] | ((unsigned)event[4] << 8)) == pairing.handle) {
    pairing.link = false;
    pair_close(pairing.error);
  } else if (code == 0x36 && size == 9 && pairing.link &&
             (pairing.state == BT_PAIR_AUTHENTICATING || pairing.state == BT_PAIR_CONFIRM) &&
             !__builtin_memcmp(event + 3, pairing.address, 6)) {
    pairing.display_passkey = false;
    if (event[2]) pair_close(event[2]);
  } else if (code == 6 && size >= 5 && pairing.state == BT_PAIR_AUTHENTICATING &&
             (event[3] | ((unsigned)event[4] << 8)) == pairing.handle) {
    if (event[2]) pair_close(event[2]);
    else {
      uint8_t parameters[] = {pairing.handle, pairing.handle >> 8, 1};
      pair_queue(0x0413, parameters, sizeof(parameters));
      pairing.state = BT_PAIR_ENCRYPTING;
      pair_deadline(500);
    }
  } else if ((code == 8 || code == 0x59) && size >= 6 &&
             (pairing.state == BT_PAIR_ENCRYPTING || pairing.state == BT_PAIR_CONNECTED) &&
             (event[3] | ((unsigned)event[4] << 8)) == pairing.handle) {
    if (event[2] || !event[5]) pair_close(event[2] ? event[2] : 0x05);
    else if (pairing.state == BT_PAIR_ENCRYPTING) {
      if (pairing.have_candidate_key) {
        memcpy(pairing.key, pairing.candidate_key, 16);
        memcpy(pairing.key_address, pairing.address, 6);
        memset(pairing.candidate_key, 0, sizeof(pairing.candidate_key));
        pairing.have_key = true;
        pairing.have_candidate_key = false;
      }
      pairing.state = BT_PAIR_CONNECTED;
      pairing.number = 0;
      bluetooth_hid_start(pairing.hid_devices);
    }
  } else if (code == 0x18 && size == 25 &&
             (pairing.state == BT_PAIR_AUTHENTICATING ||
              pairing.state == BT_PAIR_ENCRYPTING) &&
             !__builtin_memcmp(event + 2, pairing.address, 6)) {
    memcpy(pairing.candidate_key, event + 8, 16);
    pairing.have_candidate_key = true;
  } else if (pairing.state == BT_PAIR_AUTHENTICATING && size >= 8 &&
             !__builtin_memcmp(event + 2, pairing.address, 6)) {
    if (code == 0x17) {
      uint8_t reply[22];
      memcpy(reply, pairing.address, 6);
      if (pairing.have_key && !__builtin_memcmp(pairing.key_address, pairing.address, 6)) {
        memcpy(reply + 6, pairing.key, 16);
        pair_queue(0x040b, reply, sizeof(reply));
      } else pair_queue(0x040c, reply, 6);
    } else if (code == 0x31) {
      uint8_t reply[9];
      memcpy(reply, pairing.address, 6);
      reply[6] = 1;
      reply[7] = 0;
      /* DisplayYesNo plus MITM on keyboards selects SSP Passkey Entry. */
      reply[8] = pairing.hid_devices & BT_HID_KEYBOARD ? 5 : 4;
      pair_queue(0x042b, reply, sizeof(reply));
    } else if ((code == 0x33 || code == 0x3b) && size == 12) {
      pairing.number = event[8] | ((uint32_t)event[9] << 8) |
                       ((uint32_t)event[10] << 16) | ((uint32_t)event[11] << 24);
      if (pairing.number > 999999) { pair_close(0x12); return; }
      pairing.display_passkey = code == 0x3b;
      if (!pairing.display_passkey) pairing.state = BT_PAIR_CONFIRM;
      pair_deadline(pairing.display_passkey ? 3000 : 2500);
    } else if (code == 0x16) {
      pair_queue(0x040e, pairing.address, 6);
    } else if (code == 0x34) {
      pair_queue(0x042f, pairing.address, 6);
    }
  }
}
static void service_pairing(void) {
  if (!bluetooth.slot || pairing.state == BT_PAIR_IDLE ||
      pairing.state == BT_PAIR_FAILED || pairing.state == BT_PAIR_CONNECTED)
    return;
  if ((int32_t)(clock_ticks() - pairing.deadline) >= 0) {
    if (pairing.state == BT_PAIR_DISCONNECTING) {
      pairing.error = 0x08;
      pairing.state = BT_PAIR_FAILED;
      pairing.next_size = 0;
    } else if (pairing.state == BT_PAIR_CONNECTING && !pairing.link) {
      usb_bluetooth_disconnect();
      pairing.error = 0x08;
    } else
      pair_close(0x08);
  }
  if (!pairing.next_size) return;
  uint8_t command_data[sizeof(pairing.next)];
  unsigned size = pairing.next_size;
  memcpy(command_data, pairing.next, size);
  pairing.next_size = 0;
  pairing.opcode = command_data[0] | (command_data[1] << 8);
  if (!bluetooth_send_command(command_data, size))
    pair_close(0x03);
}
bool usb_bluetooth_scan(enum bluetooth_scan_mode mode) {
  if (!bluetooth.slot || (mode != BT_SCAN_OFF && pairing.state != BT_PAIR_IDLE &&
                         pairing.state != BT_PAIR_FAILED)) return false;
  return bluetooth_discovery_request(mode);
}
static void bluetooth_event(const uint8_t *event, unsigned size) {
  if (size < 2 || event[1] != size - 2) return;
  if (bluetooth.exchange_opcode && size >= 6) {
    if (event[0] == 0x0e && (event[3] | ((unsigned)event[4] << 8)) == bluetooth.exchange_opcode) {
      bluetooth.exchange_ok = !event[5] && size - 5 == bluetooth.exchange_size;
      if (bluetooth.exchange_ok) memcpy(bluetooth.reply, event + 5, size - 5);
      bluetooth.exchange_opcode = 0;
      return;
    }
    if (event[0] == 0x0f && event[2] &&
        (event[4] | ((unsigned)event[5] << 8)) == bluetooth.exchange_opcode) {
      bluetooth.exchange_opcode = 0;
      return;
    }
  }
  pairing_event(event, size);
  if (event[0] == 0x0e && size >= 13 && event[3] == 5 && event[4] == 0x10 &&
      !event[5] && event[9] + event[10]) {
    unsigned limit = event[6] | (event[7] << 8);
    unsigned packets = event[9] | (event[10] << 8);
    bluetooth.acl_limit = limit < 1024 ? limit : 1024;
    bluetooth.acl_credits = packets < 8 ? packets : 8;
  }
  if (event[0] == 0x13 && size >= 3 && event[2] <= (size - 3) / 4)
    for (unsigned i = 0; i < event[2]; i++) {
      const uint8_t *entry = event + 3 + i * 4;
      if ((entry[0] | ((unsigned)entry[1] << 8)) == pairing.handle) {
        unsigned done = entry[2] | (entry[3] << 8);
        bluetooth.acl_outstanding -= done < bluetooth.acl_outstanding
                                         ? done : bluetooth.acl_outstanding;
      }
    }
  bluetooth_discovery_event(event, size);
}
static void bluetooth_receive(const uint8_t *packet, unsigned size) {
  while (size--) {
    bluetooth.event[bluetooth.event_used++] = *packet++;
    if (bluetooth.event_used >= 2 &&
        bluetooth.event_used == (unsigned)bluetooth.event[1] + 2) {
      bluetooth_event(bluetooth.event, bluetooth.event_used);
      bluetooth.event_used = 0;
    }
  }
}
static bool bluetooth_exchange_once(uint16_t opcode, uint8_t *data, unsigned size,
                                     unsigned reply_size) {
  bluetooth.exchange_opcode = opcode;
  bluetooth.exchange_size = reply_size;
  bluetooth.exchange_ok = false;
  if (bluetooth_send_command(data, size)) {
    uint32_t start = clock_ticks();
    while (running && bluetooth.exchange_opcode && clock_ticks() - start < 200) {
      xhci_poll();
      cpu_pause();
    }
  }
  bluetooth.exchange_opcode = 0;
  return bluetooth.exchange_ok;
}
static bool bluetooth_exchange(uint16_t opcode, const uint8_t *parameters,
                               unsigned size, uint8_t *reply, unsigned reply_size) {
  uint8_t data[258];
  if (size > 255 || reply_size > sizeof(bluetooth.reply)) return false;
  data[0] = opcode;
  data[1] = opcode >> 8;
  data[2] = size;
  if (size) memcpy(data + 3, parameters, size);
  if (!bluetooth_exchange_once(opcode, data, size + 3, reply_size)) {
    if (bluetooth.control_verified || !running) return false;
    /* Some controllers only accept device class requests even when composite. */
    bluetooth.request_type ^= 1;
    if (!bluetooth_exchange_once(opcode, data, size + 3, reply_size)) return false;
  }
  bluetooth.control_verified = true;
  memcpy(reply, bluetooth.reply, reply_size);
  return true;
}
static uint32_t read_reg(volatile uint32_t *base, unsigned offset) {
  return base[offset / 4];
}
static void write_reg(volatile uint32_t *base, unsigned offset,
                      uint32_t value) {
  base[offset / 4] = value;
}
static void write64(volatile uint32_t *base, unsigned offset, uint64_t value) {
  write_reg(base, offset, value);
  write_reg(base, offset + 4, value >> 32);
}
static bool wait_bits(volatile uint32_t *base, unsigned offset, uint32_t mask,
                      uint32_t value, unsigned timeout) {
  uint32_t start = clock_ticks();
  while ((read_reg(base, offset) & mask) != value) {
    if (clock_ticks() - start > timeout)
      return false;
    cpu_pause();
  }
  return true;
}
static unsigned protocol_speed(unsigned major, uint32_t psi) {
  if (major == 3) return 4;
  static const uint32_t units[] = {1, 1000, 1000000, 1000000000};
  uint64_t rate = (uint64_t)(psi >> 16) * units[(psi >> 4) & 3];
  switch (rate) {
  case 12000000: return 1;
  case 1500000: return 2;
  case 480000000: return 3;
  default: return 0;
  }
}
static void protocol_ports(const volatile uint32_t *registers) {
  unsigned major = registers[0] >> 24;
  if ((major != 2 && major != 3) || registers[1] != 0x20425355) return;
  uint32_t port_info = registers[2];
  unsigned first = port_info & 255, count = (port_info >> 8) & 255;
  if (!first || !count || first + count - 1 > ports) return;
  struct port_protocol protocol = {.major = major, .slot_type = registers[3] & 31};
  unsigned entries = port_info >> 28;
  if (entries) {
    for (unsigned i = 0; i < entries; i++) {
      uint32_t psi = registers[4 + i];
      unsigned id = psi & 15;
      if (id) protocol.speed[id] = protocol_speed(major, psi);
    }
  } else if (major == 2) {
    protocol.speed[1] = 1;
    protocol.speed[2] = 2;
    protocol.speed[3] = 3;
  } else {
    protocol.speed[4] = 4;
    protocol.speed[5] = 4;
  }
  for (unsigned port = first; port < first + count; port++)
    if (!port_protocols[port - 1].major) port_protocols[port - 1] = protocol;
}
static unsigned speed_id_for(unsigned port, unsigned speed) {
  const struct port_protocol *protocol = &port_protocols[port - 1];
  if (!protocol->major) return speed;
  for (unsigned id = 1; id < sizeof(protocol->speed); id++)
    if (protocol->speed[id] == speed) return id;
  return 0;
}
static void ring_init(struct ring *ring, struct trb trbs[RING_SIZE]) {
  memset(trbs, 0, RING_BYTES);
  ring->trb = trbs;
  ring->tail = 0;
  ring->cycle = 1;
  ring->trb[RING_SIZE - 1].parameter = page_physical(ring->trb);
  ring->trb[RING_SIZE - 1].control = (6u << 10) | 2;
}
static uint64_t enqueue(struct ring *ring, uint64_t parameter, uint32_t status,
                        uint32_t control) {
  struct trb *trb = &ring->trb[ring->tail];
  trb->parameter = parameter;
  trb->status = status;
  __asm__ volatile("sfence" ::: "memory");
  trb->control = control | ring->cycle;
  uint64_t address = page_physical(trb);
  if (++ring->tail == RING_SIZE - 1) {
    __asm__ volatile("sfence" ::: "memory");
    ring->trb[RING_SIZE - 1].control = (6u << 10) | 2 | ring->cycle;
    ring->tail = 0;
    ring->cycle ^= 1;
  }
  return address;
}
static struct device *find(unsigned slot) {
  for (unsigned i = 0; i < SLOTS; i++)
    if (devices[i].used && devices[i].slot == slot)
      return &devices[i];
  return NULL;
}
static void arm_hid(struct device *device) {
  struct endpoint *ep = &device->ep[device->hid_ep];
  ep->pending = true;
  ep->expected = device->hid_packet;
  ep->code = 0;
  ep->awaited = enqueue(&ep->ring, page_physical(device->report),
                        device->hid_packet, (1u << 10) | 32 | 4);
  __asm__ volatile("sfence" ::: "memory");
  doorbells[device->slot] = device->hid_ep;
  device->hid_pending = true;
}
void xhci_poll(void) {
  if (!running || polling)
    return;
  polling = true;
  for (unsigned n = 0; n < 256; n++) {
    struct trb *event = &events[event_head];
    uint32_t control = event->control;
    if ((control & 1) != event_cycle)
      break;
    __asm__ volatile("lfence" ::: "memory");
    unsigned type = (control >> 10) & 63, code = event->status >> 24;
    if (type == 33 && event->parameter == awaited) {
      command_code = code;
      command_slot = control >> 24;
      command_done = true;
    } else if (type == 32) {
      struct device *device = find(control >> 24);
      unsigned endpoint = (control >> 16) & 31;
      if (device && uac.active && device->slot == uac.slot &&
          endpoint == uac.endpoint * 2) {
        if (uac.pending && event->parameter == uac.transfers[uac.head].address) {
          if (code == 1)
            uac.completed += uac.transfers[uac.head].bytes;
          else
            uac.error = -5;
          uac.head = (uac.head + 1) % USB_AUDIO_PACKETS;
          uac.pending--;
        } else if (code != 14 && code != 15)
          uac.error = -5;
      } else if (device && endpoint) {
        struct endpoint *ep = &device->ep[endpoint];
        if (ep->pending && code == 13 && ep->control_data &&
            event->parameter == ep->control_data) {
          unsigned residue = event->status & 0xffffff;
          ep->actual = residue <= ep->expected ? ep->expected - residue : 0;
          ep->short_data = true;
          goto next_event;
        }
        if (!ep->pending ||
            (event->parameter != ep->awaited && (code == 1 || code == 13)))
          goto next_event;
        unsigned residue = event->status & 0xffffff;
        if (!ep->short_data)
          ep->actual = residue <= ep->expected ? ep->expected - residue : 0;
        ep->code = code;
        ep->pending = false;
      }
    }
  next_event:
    if (++event_head == 256) {
      event_head = 0;
      event_cycle ^= 1;
    }
    write64(runtime, 0x38, page_physical(&events[event_head]) | 8);
  }
  for (unsigned i = 0; i < SLOTS; i++) {
    struct device *device = &devices[i];
    if (!device->used || !device->hid_pending)
      continue;
    struct endpoint *ep = &device->ep[device->hid_ep];
    if (ep->pending)
      continue;
    device->hid_pending = false;
    if (ep->code != 1 && ep->code != 13)
      continue;
    if (device->hid == 1 && ep->actual >= 8)
      usb_keyboard_report(device->old_keys, &device->modifiers, device->report);
    else if (device->hid == 2 && ep->actual >= 3)
      mouse_feed_relative((int8_t)device->report[1], (int8_t)device->report[2],
                          device->report[0]);
    else if (device->hid == 3 && device->slot == bluetooth.slot)
      bluetooth_receive(device->report, ep->actual);
    arm_hid(device);
  }
  polling = false;
}
static void stop_controller(void) {
  write_reg(op, 0, read_reg(op, 0) & ~1u);
  (void)wait_bits(op, 4, 1, 1, 100);
  running = false;
}
static bool command(uint64_t parameter, uint32_t control) {
  if (!running)
    return false;
  command_done = false;
  awaited = enqueue(&commands, parameter, 0, control);
  __asm__ volatile("sfence" ::: "memory");
  doorbells[0] = 0;
  uint32_t start = clock_ticks();
  while (!command_done) {
    xhci_poll();
    if (!command_done && clock_ticks() - start > 200) {
      stop_controller();
      return false;
    }
    cpu_pause();
  }
  return command_code == 1;
}
static unsigned endpoint_state(const struct device *device, unsigned dci) {
  return (*(const volatile uint32_t *)(device->output + dci * context_bytes)) & 7;
}
static bool set_endpoint_dequeue(struct device *device, unsigned dci) {
  struct endpoint *ep = &device->ep[dci];
  uint64_t next = page_physical(&ep->ring.trb[ep->ring.tail]) | ep->ring.cycle;
  if (!command(next, (16u << 10) | (dci << 16) | (device->slot << 24)))
    return false;
  ep->pending = false;
  ep->code = 0;
  return true;
}
static bool recover_endpoint(struct device *device, unsigned dci) {
  unsigned state = endpoint_state(device, dci);
  if (state == EP_RUNNING) return true;
  if (state == EP_HALTED &&
      !command(0, (14u << 10) | (dci << 16) | (device->slot << 24)))
    return false;
  if (state != EP_HALTED && state != EP_STOPPED) return false;
  return set_endpoint_dequeue(device, dci);
}
static bool cancel_transfer(struct device *device, unsigned dci) {
  if (endpoint_state(device, dci) != EP_RUNNING) return recover_endpoint(device, dci);
  if (!command(0, (15u << 10) | (dci << 16) | (device->slot << 24))) return false;
  return set_endpoint_dequeue(device, dci);
}
static bool complete(struct device *device, unsigned endpoint) {
  __asm__ volatile("sfence" ::: "memory");
  doorbells[device->slot] = endpoint;
  uint32_t start = clock_ticks();
  while (device->ep[endpoint].pending) {
    xhci_poll();
    if (device->ep[endpoint].pending && clock_ticks() - start > 200) {
      /* Reclaim this transfer before reusing the DMA buffer. */
      if (!cancel_transfer(device, endpoint) && running) stop_controller();
      return false;
    }
    cpu_pause();
  }
  if (device->ep[endpoint].code == 1 || device->ep[endpoint].code == 13)
    return true;
  console_write("xHCI transfer error: slot ");
  print_uint(device->slot);
  console_write(" endpoint ");
  print_uint(endpoint);
  console_write(" completion ");
  print_uint(device->ep[endpoint].code);
  console_putc('\n');
  return false;
}
int xhci_control_transfer(unsigned slot, uint8_t type, uint8_t request,
                          uint16_t value, uint16_t index, void *data,
                          unsigned size) {
  struct device *device = find(slot);
  if (!running || !device || size > sizeof(control_dma) || (size && !data))
    return -1;
  struct endpoint *ep = &device->ep[1];
  /* A protocol STALL halts the controller's default pipe. The next Setup
     clears the device-side stall, so recover only the host endpoint here. */
  if (ep->pending || !recover_endpoint(device, 1)) return -1;
  ep->expected = size;
  ep->pending = true;
  ep->code = 0;
  ep->short_data = false;
  ep->control_data = 0;
  uint64_t setup = type | (uint64_t)request << 8 | (uint64_t)value << 16 |
                   (uint64_t)index << 32 | (uint64_t)size << 48;
  bool input = type & 0x80;
  if (size && !input) memcpy(control_dma, data, size);
  enqueue(&ep->ring, setup, 8,
          (2u << 10) | 64 | (size ? (input ? 3u : 2u) << 16 : 0));
  if (size) {
    ep->control_data = enqueue(&ep->ring, page_physical(control_dma), size,
                               (3u << 10) | (input ? (1u << 16) | 4 : 0));
  }
  ep->awaited = enqueue(&ep->ring, 0, 0,
                        (4u << 10) | 32 | (!size || !input ? 1u << 16 : 0));
  bool ok = complete(device, 1);
  if (ok && size && input) memcpy(data, control_dma, ep->actual);
  if (running && size) memset(control_dma, 0, size);
  if (!ok) return -1;
  if (type == 2 && request == 1 && !value) {
    unsigned dci = (index & 15) * 2 + ((index & 0x80) ? 1 : 0);
    if (dci < 2 || dci >= 32)
      return -1;
    if (device->ep[dci].configured && !recover_endpoint(device, dci)) return -1;
  }
  return ep->actual;
}
bool xhci_control(unsigned slot, uint8_t type, uint8_t request, uint16_t value,
                  uint16_t index, void *data, unsigned size) {
  return xhci_control_transfer(slot, type, request, value, index, data, size) >= 0;
}
int xhci_bulk(unsigned slot, unsigned endpoint, void *data, unsigned size,
              bool input) {
  struct device *device = find(slot);
  unsigned dci = endpoint * 2 + (input ? 1 : 0);
  if (!running || !device || !endpoint || dci >= 32 || (input && !size) ||
      size > sizeof(bounce))
    return -1;
  struct endpoint *ep = &device->ep[dci];
  if (!ep->configured)
    return -1;
  if (!input)
    memcpy(bounce, data, size);
  ep->expected = size;
  ep->pending = true;
  ep->code = 0;
  ep->awaited =
      enqueue(&ep->ring, page_physical(bounce), size, (1u << 10) | 32 | 4);
  if (!complete(device, dci))
    return -1;
  if (input)
    memcpy(data, bounce, ep->actual);
  return ep->actual;
}
int xhci_bulk_in_poll(unsigned slot, unsigned endpoint, void *dma,
                      unsigned size) {
  struct device *device = find(slot);
  if (!running || !device || !endpoint || endpoint > 15 || !size ||
      size > 4096 || ((uintptr_t)dma & 4095))
    return -1;
  unsigned dci = endpoint * 2 + 1;
  struct endpoint *ep = &device->ep[dci];
  if (!ep->configured) return -1;
  if (ep->pending) return 0;
  if (ep->code) {
    unsigned code = ep->code;
    ep->code = 0;
    return code == 1 || code == 13 ? (int)ep->actual : -1;
  }
  ep->expected = size;
  ep->pending = true;
  ep->awaited = enqueue(&ep->ring, page_physical(dma), size,
                        (1u << 10) | 32 | 4);
  __asm__ volatile("sfence" ::: "memory");
  doorbells[slot] = dci;
  return 0;
}
static uint32_t *input_context(struct device *device, unsigned index) {
  return (void *)(device->input + (index + 1) * context_bytes);
}
static void endpoint_context(struct device *device, unsigned dci, unsigned type,
                             unsigned packet, unsigned interval) {
  struct endpoint *ep = &device->ep[dci];
  ring_init(&ep->ring, transfer_trbs[device - devices][dci]);
  ep->configured = true;
  uint32_t *ctx = input_context(device, dci);
  ctx[0] = interval << 16;
  ctx[1] = (3u << 1) | (type << 3) | (packet << 16);
  uint64_t ptr = page_physical(ep->ring.trb) | 1;
  ctx[2] = ptr;
  ctx[3] = ptr >> 32;
  ctx[4] = packet | ((type == 7 ? packet : 0) << 16);
}
static bool configure_bluetooth(struct device *device,
                                const struct bluetooth_usb_config *config,
                                bool usb_already_configured) {
  unsigned slot = device->slot, irq = config->interrupt * 2 + 1;
  unsigned rx = config->input * 2 + 1, tx = config->output * 2;
  if (bluetooth.slot || device->hid || device->ep[irq].configured ||
      device->ep[rx].configured || device->ep[tx].configured) return false;
  unsigned interval = config->interval;
  if (device->speed >= 3) {
    if (interval > 16) return false;
    interval--;
  } else {
    unsigned frames = 1;
    while (frames * 2 <= config->interval) frames *= 2;
    interval = 3;
    for (; frames > 1; frames >>= 1) interval++;
  }
  memset(device->input, 0, sizeof(device->input));
  uint32_t *flags = (void *)device->input;
  flags[1] = 1u | (1u << irq) | (1u << rx) | (1u << tx);
  uint32_t *ctx = input_context(device, 0);
  memcpy(ctx, device->output, context_bytes);
  unsigned max_dci = ctx[0] >> 27;
  if (irq > max_dci) max_dci = irq;
  if (rx > max_dci) max_dci = rx;
  if (tx > max_dci) max_dci = tx;
  ctx[0] = (ctx[0] & ~(31u << 27)) | (max_dci << 27);
  endpoint_context(device, irq, 7, config->interrupt_packet, interval);
  endpoint_context(device, rx, 6, config->input_packet, 0);
  endpoint_context(device, tx, 2, config->output_packet, 0);
  if (!command(page_physical(device->input), (12u << 10) | (slot << 24)) ||
      (!usb_already_configured && !xhci_control(slot, 0, 9, config->configuration, 0, NULL, 0))) {
    device->ep[irq].configured = device->ep[rx].configured = device->ep[tx].configured = false;
    return false;
  }
  if (mtk_bluetooth_match(config->vendor, config->product) &&
      !mtk_bluetooth_start(slot)) {
    console_write("MediaTek Bluetooth ROM patch failed\n");
    return false;
  }
  bluetooth.slot = slot;
  bluetooth.request_type = config->request_type;
  bluetooth.interface = config->interface;
  bluetooth.acl_in = config->input;
  bluetooth.acl_out = config->output;
  bluetooth.acl_in_packet = config->input_packet;
  bluetooth.acl_out_packet = config->output_packet;
  device->hid = 3;
  device->hid_ep = irq;
  device->hid_packet = config->interrupt_transfer;
  arm_hid(device);
  if (!bluetooth_usb_initialize(bluetooth_exchange)) {
    device->hid_pending = false;
    device->hid = 0;
    if (usb_already_configured && device->ep[irq].pending)
      (void)cancel_transfer(device, irq);
    memset(&bluetooth, 0, sizeof(bluetooth));
    console_write("USB Bluetooth controller setup failed\n");
    return false;
  }
  bluetooth_discovery_reset(true);
  console_write("USB Bluetooth controller ready\n");
  return true;
}
static bool configure_wlan_bulk(struct device *device, unsigned configuration,
                                unsigned input, unsigned output,
                                unsigned input_packet, unsigned output_packet) {
  unsigned rx = input * 2 + 1, tx = output * 2;
  unsigned slot = device->slot;
  memset(device->input, 0, sizeof(device->input));
  uint32_t *flags = (void *)device->input;
  flags[1] = 1u | (1u << rx) | (1u << tx);
  uint32_t *ctx = input_context(device, 0);
  memcpy(ctx, device->output, context_bytes);
  ctx[0] = (ctx[0] & ~(31u << 27)) | ((rx > tx ? rx : tx) << 27);
  endpoint_context(device, rx, 6, input_packet, 0);
  endpoint_context(device, tx, 2, output_packet, 0);
  if (!command(page_physical(device->input), (12u << 10) | (slot << 24)) ||
      !xhci_control(slot, 0, 9, configuration, 0, NULL, 0))
    return false;
  return true;
}
static bool configure_wlan(struct device *device, unsigned vendor,
                           unsigned product, unsigned length) {
  if (rndis_wlan_match(vendor, product)) {
    struct rndis_wlan_config config;
    if (rndis_wlan_attached() ||
        !rndis_wlan_parse(device->descriptor, length, &config) ||
        !configure_wlan_bulk(device, config.configuration, config.input, config.output,
                             config.input_packet, config.output_packet) ||
        (config.alternate && !xhci_control(device->slot, 1, 11, config.alternate,
                                           config.data, NULL, 0)))
      return false;
    rndis_wlan_attach(device->slot, vendor, product, &config);
    return true;
  }
  struct brcm_usb_config config;
  if (brcm_usb_attached() || !brcm_usb_parse(device->descriptor, length, &config) ||
      !configure_wlan_bulk(device, config.configuration, config.input, config.output,
                           config.input_packet, config.output_packet))
    return false;
  brcm_usb_attach(device->slot, vendor, product, &config);
  return true;
}
static bool configure_rtw8821cu(struct device *device, unsigned vendor,
                               unsigned product, unsigned length) {
  struct rtw8821cu_usb_config config;
  if (!rtw8821cu_usb_parse(device->descriptor, length, &config))
    return false;
  unsigned rx = config.rx.number * 2 + 1, last = rx;
  memset(device->input, 0, sizeof(device->input));
  uint32_t *flags = (void *)device->input;
  flags[1] = 1u | (1u << rx);
  uint32_t *ctx = input_context(device, 0);
  memcpy(ctx, device->output, context_bytes);
  endpoint_context(device, rx, 6, config.rx.packet_size, 0);
  for (unsigned i = 0; i < config.tx_count; i++) {
    unsigned tx = config.tx[i].number * 2;
    flags[1] |= 1u << tx;
    if (tx > last) last = tx;
    endpoint_context(device, tx, 2, config.tx[i].packet_size, 0);
  }
  ctx[0] = (ctx[0] & ~(31u << 27)) | (last << 27);
  unsigned slot = device->slot;
  if (!command(page_physical(device->input), (12u << 10) | (slot << 24)) ||
      !xhci_control(slot, 0, 9, config.configuration, 0, NULL, 0))
    return false;
  rtw8821cu_usb_attach(slot, vendor, product, &config);
  return true;
}
static bool descriptor(struct device *device, unsigned kind, unsigned size) {
  memset(device->descriptor, 0, sizeof(device->descriptor));
  return xhci_control_transfer(device->slot, 0x80, 6, kind << 8, 0,
                               device->descriptor, size) == (int)size;
}
unsigned usb_bluetooth_acl_capacity(void) {
  return pairing.state == BT_PAIR_CONNECTED && bluetooth.acl_in && bluetooth.acl_out
             ? bluetooth.acl_limit : 0;
}
int usb_bluetooth_acl_send(const void *payload, unsigned size) {
  unsigned limit = usb_bluetooth_acl_capacity();
  if (!limit) return -19;
  if (size > limit) return -27;
  if (bluetooth.acl_outstanding >= bluetooth.acl_credits) return 0;
  uint8_t packet[1028];
  unsigned handle = pairing.handle | (2u << 12);
  packet[0] = handle;
  packet[1] = handle >> 8;
  packet[2] = size;
  packet[3] = size >> 8;
  memcpy(packet + 4, payload, size);
  bluetooth.acl_outstanding++;
  if (xhci_bulk(bluetooth.slot, bluetooth.acl_out, packet, size + 4, false)
      != (int)(size + 4))
    return -5;
  if (!((size + 4) % bluetooth.acl_out_packet) &&
      xhci_bulk(bluetooth.slot, bluetooth.acl_out, packet, 0, false) < 0)
    return -5;
  return size;
}
static void service_bt_acl(void) {
  if (pairing.state != BT_PAIR_CONNECTED || !bluetooth.acl_in || !bluetooth.acl_out)
    return;
  struct device *device = find(bluetooth.slot);
  if (!device) return;
  if (!bluetooth.acl_query) {
    bluetooth.acl_query = true;
    uint8_t command_data[] = {5, 0x10, 0};
    (void)bluetooth_send_command(command_data, sizeof(command_data));
  }
  unsigned dci = bluetooth.acl_in * 2 + 1;
  struct endpoint *endpoint = &device->ep[dci];
  if (!endpoint->pending) {
    if (endpoint->code == 1 || endpoint->code == 13)
      for (unsigned i = 0; i < endpoint->actual; i++) {
        uint8_t *packet = bluetooth.acl_data;
        packet[bluetooth.acl_used++] = acl_chunk[i];
        if (bluetooth.acl_used >= 4) {
          unsigned length = packet[2] | (packet[3] << 8);
          if (length > sizeof(bluetooth.acl_data) - 4) {
            bluetooth.acl_used = 0;
            break;
          }
          if (bluetooth.acl_used == length + 4) {
            if (((packet[0] | (packet[1] << 8)) & 0x0fff) == pairing.handle)
              l2cap_receive(packet, length + 4);
            if (pairing.state != BT_PAIR_CONNECTED) {
              endpoint->code = 0;
              return;
            }
            bluetooth.acl_used = 0;
          }
        }
      }
    endpoint->expected = bluetooth.acl_in_packet;
    endpoint->pending = true;
    endpoint->code = 0;
    endpoint->awaited = enqueue(&endpoint->ring, page_physical(acl_chunk),
                                 bluetooth.acl_in_packet, (1u << 10) | 32 | 4);
    __asm__ volatile("sfence" ::: "memory");
    doorbells[bluetooth.slot] = dci;
  }
}
static bool uac1_find(struct device *device, unsigned total) {
  if (uac.slot || (device->speed != 1 && device->speed != 3)) return false;
  unsigned interface = 0, alternate = 0, endpoint = 0, packet = 0;
  bool stream = false, pcm = false, format = false, rate_control = false;
  for (unsigned at = 0; at <= total;) {
    const uint8_t *d = device->descriptor + at;
    if (at == total || (at + 2 <= total && d[1] == 4)) {
      if (stream && pcm && format && endpoint) break;
      stream = pcm = format = rate_control = false;
      endpoint = 0;
      if (at == total) break;
      if (d[0] >= 9 && d[0] <= total - at) {
        interface = d[2];
        alternate = d[3];
        stream = alternate && d[4] == 1 && d[5] == 1 && d[6] == 2 && !d[7];
      }
    }
    if (total - at < 2 || d[0] < 2 || d[0] > total - at) return false;
    if (stream && d[1] == 0x24 && d[0] >= 7 && d[2] == 1)
      pcm = d[5] == 1 && !d[6];
    if (stream && d[1] == 0x24 && d[0] >= 8 && d[2] == 2 &&
        d[3] == 1 && d[4] == 2 && d[5] == 2 && d[6] == 16) {
      unsigned entries = d[7];
      if (entries && entries <= (unsigned)(d[0] - 8) / 3)
        for (unsigned i = 0; i < entries; i++) {
          const uint8_t *frequency = d + 8 + i * 3;
          unsigned rate = frequency[0] | (frequency[1] << 8) | (frequency[2] << 16);
          if (rate == 48000) format = true;
        }
      else if (!entries && d[0] >= 14) {
        unsigned minimum = d[8] | (d[9] << 8) | (d[10] << 16);
        unsigned maximum = d[11] | (d[12] << 8) | (d[13] << 16);
        format = minimum <= 48000 && maximum >= 48000;
      }
    }
    if (stream && d[1] == 5 && d[0] >= 7) {
      unsigned sync = (d[3] >> 2) & 3;
      unsigned max_packet = d[4] | (d[5] << 8);
      if ((d[3] & 0x33) == 1 && (sync == 2 || sync == 3) &&
          !(d[2] & 0x80) && (d[2] & 15) &&
          max_packet >= USB_AUDIO_BYTES && max_packet <= 1024 &&
          d[6] == (device->speed == 1 ? 1 : 4)) {
        endpoint = d[2] & 15;
        packet = max_packet;
      }
    }
    if (stream && endpoint && d[1] == 0x25 && d[0] >= 4 && d[2] == 1)
      rate_control = d[3] & 1;
    at += d[0];
  }
  if (!stream || !pcm || !format || !endpoint) return false;
  if (!xhci_control(device->slot, 0, 9, device->descriptor[5], 0, NULL, 0))
    return false;
  uac.slot = device->slot;
  uac.interface = interface;
  uac.alternate = alternate;
  uac.endpoint = endpoint;
  uac.packet = packet;
  uac.rate_control = rate_control;
  return true;
}
bool usb_audio_available(void) { return uac.slot && !uac.unusable; }
static bool uac_endpoint(struct device *device, bool enable) {
  unsigned dci = uac.endpoint * 2;
  memset(device->input, 0, sizeof(device->input));
  uint32_t *flags = (void *)device->input;
  flags[0] = enable ? 0 : 1u << dci;
  flags[1] = enable ? 1u | (1u << dci) : 1u;
  uint32_t *ctx = input_context(device, 0);
  memcpy(ctx, device->output, context_bytes);
  ctx[0] = (ctx[0] & ~(31u << 27)) | ((enable ? dci : 1u) << 27);
  if (enable) {
    endpoint_context(device, dci, 1, uac.packet, 3);
    uint32_t *endpoint = input_context(device, dci);
    endpoint[1] &= ~(3u << 1);
    endpoint[4] = USB_AUDIO_BYTES | (uac.packet << 16);
  }
  return command(page_physical(device->input), (12u << 10) | (device->slot << 24));
}
int usb_audio_start(void) {
  if (!usb_audio_available()) return -19;
  if (uac.active) return -16;
  struct device *device = find(uac.slot);
  if (!device || !uac_endpoint(device, true)) return -5;
  uint8_t frequency[3] = {0x80, 0xbb, 0};
  if (!xhci_control(uac.slot, 1, 11, uac.alternate, uac.interface, NULL, 0) ||
      (uac.rate_control && !xhci_control(uac.slot, 0x22, 1, 0x0100,
                                        uac.endpoint, frequency, 3))) {
    (void)xhci_control(uac.slot, 1, 11, 0, uac.interface, NULL, 0);
    if (!uac_endpoint(device, false)) uac.unusable = true;
    return -5;
  }
  uac.head = uac.tail = uac.pending = uac.completed = 0;
  uac.error = 0;
  uac.active = true;
  return 0;
}
void usb_audio_stop(void) {
  if (!uac.active) return;
  uac.active = false;
  struct device *device = find(uac.slot);
  if (!device) return;
  unsigned dci = uac.endpoint * 2;
  bool stopped = !uac.pending ||
      command(0, (15u << 10) | (dci << 16) | (uac.slot << 24));
  if (!stopped ||
      !xhci_control(uac.slot, 1, 11, 0, uac.interface, NULL, 0) ||
      !uac_endpoint(device, false))
    uac.unusable = true;
  uac.pending = 0;
}
int usb_audio_queue(const void *data, unsigned bytes) {
  struct device *device = find(uac.slot);
  if (!uac.active || !device) return -19;
  if (uac.error) return uac.error;
  if (!bytes || bytes > USB_AUDIO_BYTES) return -22;
  if (uac.pending == USB_AUDIO_PACKETS) return 0;
  unsigned dci = uac.endpoint * 2, at = uac.tail;
  memcpy(uac_packets[at], data, bytes);
  memset(uac_packets[at] + bytes, 0, USB_AUDIO_BYTES - bytes);
  uac.transfers[at].bytes = bytes;
  uac.transfers[at].address = enqueue(&device->ep[dci].ring,
      page_physical(uac_packets[at]), USB_AUDIO_BYTES, (1u << 31) | (5u << 10) | 32);
  uac.tail = (at + 1) % USB_AUDIO_PACKETS;
  uac.pending++;
  __asm__ volatile("sfence" ::: "memory");
  doorbells[uac.slot] = dci;
  return bytes;
}
unsigned usb_audio_completed(void) { return uac.completed; }
int usb_audio_error(void) { return uac.active ? uac.error : -19; }
static int ethernet_hex(uint8_t c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  return -1;
}
static bool ethernet_address(unsigned slot, unsigned index, uint8_t mac[6]) {
  uint8_t text[26] = {0};
  if (!index || !xhci_control(slot, 0x80, 6, 0x300, 0, text, 4) ||
      text[0] < 4 || text[1] != 3)
    return false;
  unsigned language = text[2] | ((unsigned)text[3] << 8);
  memset(text, 0, sizeof(text));
  if (!xhci_control(slot, 0x80, 6, 0x300 | index, language, text, sizeof(text)) ||
      text[0] != sizeof(text) || text[1] != 3)
    return false;
  unsigned nonzero = 0;
  for (unsigned i = 0; i < 6; i++) {
    int high = ethernet_hex(text[2 + 4 * i]);
    int low = ethernet_hex(text[4 + 4 * i]);
    if (high < 0 || low < 0 || text[3 + 4 * i] || text[5 + 4 * i]) return false;
    mac[i] = (high << 4) | low;
    nonzero |= mac[i];
  }
  return nonzero && !(mac[0] & 1);
}
static bool ethernet_configure(struct device *device, unsigned total) {
  if (ethernet.slot) return false;
  unsigned control = 256, data_interface = 256, mac_index = 0, segment = 0;
  bool in_control = false;
  for (unsigned at = 0; at + 2 <= total;) {
    const uint8_t *d = device->descriptor + at;
    if (d[0] < 2 || d[0] > total - at) return false;
    if (d[1] == 4 && d[0] >= 9) {
      in_control = d[3] == 0 && d[5] == 2 && d[6] == 6 && d[7] == 0;
      if (in_control) {
        if (control != 256) break;
        control = d[2];
      }
    } else if (in_control && d[1] == 0x24 && d[0] >= 5) {
      if (d[2] == 6 && d[3] == control)
        data_interface = d[4];
      if (d[2] == 15 && d[0] >= 13) {
        mac_index = d[3];
        segment = d[8] | ((unsigned)d[9] << 8);
      }
    }
    at += d[0];
  }
  if (control == 256 || data_interface == 256 || segment < 1514) return false;
  unsigned alternate = 0, input = 0, output = 0, in_packet = 0, out_packet = 0;
  bool in_data = false;
  for (unsigned at = 0; at + 2 <= total;) {
    const uint8_t *d = device->descriptor + at;
    if (d[0] < 2 || d[0] > total - at) return false;
    if (d[1] == 4 && d[0] >= 9) {
      if (input && output) break;
      input = output = 0;
      in_data = d[2] == data_interface && d[5] == 10;
      if (in_data) alternate = d[3];
    } else if (in_data && d[1] == 5 && d[0] >= 7 && (d[3] & 3) == 2) {
      unsigned packet = (d[4] | ((unsigned)d[5] << 8)) & 2047;
      if (!packet || packet > 1024 || !(d[2] & 15)) return false;
      if (d[2] & 0x80) {
        input = d[2] & 15;
        in_packet = packet;
      } else {
        output = d[2] & 15;
        out_packet = packet;
      }
    }
    at += d[0];
  }
  unsigned slot = device->slot, configuration = device->descriptor[5];
  uint8_t mac[6];
  if (!configuration || !input || !output || !ethernet_address(slot, mac_index, mac))
    return false;
  unsigned in_dci = input * 2 + 1, out_dci = output * 2;
  unsigned entries = in_dci > out_dci ? in_dci : out_dci;
  memset(device->input, 0, sizeof(device->input));
  ((uint32_t *)(void *)device->input)[1] = 1u | (1u << in_dci) | (1u << out_dci);
  uint32_t *ctx = input_context(device, 0);
  memcpy(ctx, device->output, context_bytes);
  ctx[0] = (ctx[0] & ~(31u << 27)) | (entries << 27);
  endpoint_context(device, in_dci, 6, in_packet, 0);
  endpoint_context(device, out_dci, 2, out_packet, 0);
  if (!command(page_physical(device->input), (12u << 10) | (slot << 24)) ||
      !xhci_control(slot, 0, 9, configuration, 0, NULL, 0) ||
      (alternate && !xhci_control(slot, 1, 11, alternate, data_interface, NULL, 0)) ||
      !xhci_control(slot, 0x21, 0x43, 0x0e, control, NULL, 0))
    return false;
  ethernet.slot = slot;
  ethernet.input = input;
  ethernet.output = output;
  ethernet.output_packet = out_packet;
  memcpy(ethernet.mac, mac, sizeof(mac));
  console_write("USB CDC Ethernet ready\n");
  return true;
}
bool usb_ethernet_mac(uint8_t mac[6]) {
  if (!ethernet.slot) return false;
  memcpy(mac, ethernet.mac, 6);
  return true;
}
bool usb_ethernet_send(const void *frame, unsigned length) {
  if (!ethernet.slot || length < 14 || length > 1514) return false;
  if (xhci_bulk(ethernet.slot, ethernet.output, (void *)frame, length, false)
      != (int)length)
    return false;
  return length % ethernet.output_packet ||
         xhci_bulk(ethernet.slot, ethernet.output, (void *)frame, 0, false) == 0;
}
void usb_ethernet_poll(void (*receive)(const uint8_t *, uint32_t)) {
  struct device *device = find(ethernet.slot);
  if (!device) return;
  unsigned dci = ethernet.input * 2 + 1;
  struct endpoint *ep = &device->ep[dci];
  if (ep->pending) return;
  if ((ep->code == 1 || ep->code == 13) && ep->actual >= 14 && ep->actual <= 1514)
    receive(ethernet_rx, ep->actual);
  ep->expected = sizeof(ethernet_rx);
  ep->pending = true;
  ep->code = 0;
  ep->awaited = enqueue(&ep->ring, page_physical(ethernet_rx), sizeof(ethernet_rx),
                        (1u << 10) | 32 | 4);
  __asm__ volatile("sfence" ::: "memory");
  doorbells[device->slot] = dci;
}
static bool enumerate(unsigned port, unsigned speed_id, unsigned route,
                      unsigned depth, unsigned tt_slot, unsigned tt_port);
static bool hub_child_start(struct device *hub, unsigned child) {
  unsigned slot = hub->slot;
  unsigned route = hub->route | (child << (hub->depth * 4));
  for (unsigned i = 0; i < SLOTS; i++)
    if (devices[i].used && devices[i].port == hub->port &&
        devices[i].route == route && devices[i].depth == hub->depth + 1)
      return false;
  if (!xhci_control(slot, 0x23, 3, 4, child, NULL, 0))
    return false;
  for (unsigned tries = 0; tries < 20; tries++) {
    sleep_ticks(1);
    if (!xhci_control(slot, 0xa3, 0, 0, child, hub->descriptor, 4))
      return false;
    if ((hub->descriptor[0] & 3) != 3 || (hub->descriptor[0] & 16))
      continue;
    unsigned speed = hub->speed >= 4 ? 4
                     : (hub->descriptor[1] & 4) ? 3
                     : (hub->descriptor[1] & 2) ? 2 : 1;
    (void)xhci_control(slot, 0x23, 1, 20, child, NULL, 0);
    unsigned tt_slot = hub->tt_slot, tt_port = hub->tt_port;
    if (hub->speed == 3 && speed <= 2) {
      tt_slot = slot;
      tt_port = child;
    }
    return enumerate(hub->port, speed_id_for(hub->port, speed), route,
                     hub->depth + 1, tt_slot, tt_port);
  }
  return false;
}
static bool enumerate(unsigned port, unsigned speed_id, unsigned route,
                      unsigned depth, unsigned tt_slot, unsigned tt_port) {
  const struct port_protocol *root_protocol = &port_protocols[port - 1];
  unsigned speed = root_protocol->major ? root_protocol->speed[speed_id]
                                       : speed_id >= 4 ? 4 : speed_id;
  if (!speed) return false;
  struct device *device = NULL;
  for (unsigned i = 0; i < SLOTS; i++)
    if (!devices[i].used) {
      device = &devices[i];
      break;
    }
  if (!device || !command(0, (9u << 10) | ((unsigned)root_protocol->slot_type << 16)))
    return false;
  unsigned slot = command_slot;
  memset(device, 0, sizeof(*device));
  device->used = true;
  device->slot = slot;
  device->port = port;
  device->speed = speed;
  device->route = route;
  device->depth = depth;
  device->tt_slot = tt_slot;
  device->tt_port = tt_port;
  device->packet = speed >= 4 ? 512 : speed == 3 ? 64 : 8;
  dcbaa[slot] = page_physical(device->output);
  uint32_t *flags = (void *)device->input;
  flags[1] = 3;
  uint32_t *ctx = input_context(device, 0);
  ctx[0] = route | (speed_id << 20) | (1u << 27);
  ctx[1] = port << 16;
  ctx[2] = tt_slot | (tt_port << 8);
  endpoint_context(device, 1, 4, device->packet, 0);
  if (!command(page_physical(device->input), (11u << 10) | (slot << 24)))
    goto failed;
  if (!descriptor(device, 1, 8))
    goto failed;
  if (speed >= 4 && device->descriptor[7] != 9)
    goto failed;
  unsigned packet = speed >= 4 ? 512 : device->descriptor[7];
  if (packet != 8 && packet != 16 && packet != 32 && packet != 64 &&
      packet != 512)
    goto failed;
  if (packet != device->packet) {
    memset(device->input, 0, sizeof(device->input));
    flags[1] = 2;
    ctx = input_context(device, 1);
    memcpy(ctx, device->output + context_bytes, context_bytes);
    ctx[1] = (ctx[1] & 65535u) | (packet << 16);
    if (!command(page_physical(device->input), (13u << 10) | (slot << 24)))
      goto failed;
    device->packet = packet;
  }
  if (!descriptor(device, 1, 18))
    goto failed;
  unsigned device_class = device->descriptor[4], device_subclass = device->descriptor[5],
           device_protocol = device->descriptor[6];
  unsigned vendor = device->descriptor[8] | (device->descriptor[9] << 8);
  unsigned product = device->descriptor[10] | (device->descriptor[11] << 8);
  if (!descriptor(device, 2, 9))
    goto failed;
  unsigned total = device->descriptor[2] | (unsigned)device->descriptor[3] << 8;
  if (total < 9 || total > sizeof(device->descriptor) || !descriptor(device, 2, total))
    goto failed;
  struct bluetooth_usb_config bt_config;
  bool has_bluetooth = !bluetooth.slot && bluetooth_usb_parse(device->descriptor, total,
      device_class, device_subclass, device_protocol, vendor, product, &bt_config);
  if (brcm_usb_match(vendor, product) || rndis_wlan_match(vendor, product)) {
    if (configure_wlan(device, vendor, product, total)) {
      if (has_bluetooth) (void)configure_bluetooth(device, &bt_config, true);
      return true;
    }
    goto failed;
  }
  if (rtw8821cu_usb_match(vendor, product)) {
    if (configure_rtw8821cu(device, vendor, product, total)) {
      if (has_bluetooth) (void)configure_bluetooth(device, &bt_config, true);
      return true;
    }
    goto failed;
  }
  if (has_bluetooth) {
    if (configure_bluetooth(device, &bt_config, false)) return true;
    goto failed;
  }
  if (ethernet_configure(device, total))
    return true;
  if (uac1_find(device, total))
    return true;
  unsigned configuration = device->descriptor[5], interface = 0, kind = 0,
           protocol = 0;
  unsigned in = 0, out = 0, in_packet = 0, out_packet = 0, max_dci = 1;
  memset(device->input, 0, sizeof(device->input));
  flags[1] = 1;
  memcpy(input_context(device, 0), device->output, context_bytes);
  for (unsigned at = 0; at + 2 <= total;) {
    uint8_t *d = device->descriptor + at;
    if (d[0] < 2 || d[0] > total - at)
      goto failed;
    if (d[1] == 4 && d[0] >= 9) {
      if (in || out)
        break;
      interface = d[2];
      kind = 0;
      protocol = d[7];
      if (!d[3] && d[5] == 3 && d[6] == 1 && (protocol == 1 || protocol == 2))
        kind = 3;
      if (!d[3] && d[5] == 8 && d[6] == 6 && protocol == 0x50)
        kind = 8;
      if (!d[3] && (d[5] == 9 || device_class == 9))
        kind = 9;
    } else if (d[1] == 5 && d[0] >= 7 && kind) {
      unsigned number = d[2] & 15, packet = (d[4] | (unsigned)d[5] << 8) & 2047;
      bool input = d[2] & 0x80;
      unsigned type = d[3] & 3, dci = number * 2 + (input ? 1 : 0),
               interval = 0;
      if (!number || !packet || packet > 1024)
        goto failed;
      if ((kind == 8 && type == 2) ||
          ((kind == 3 || kind == 9) && type == 3 && input && packet <= 16)) {
        if (type == 3) {
          if (speed >= 3)
            interval = d[6] ? d[6] - 1 : 0;
          else {
            unsigned frames = 1;
            interval = 3;
            while (frames < d[6] && interval < 10) {
              frames *= 2;
              interval++;
            }
          }
          if (interval > 15)
            goto failed;
        }
        endpoint_context(device, dci, type == 2 ? (input ? 6 : 2) : 7, packet,
                         interval);
        flags[1] |= 1u << dci;
        if (dci > max_dci)
          max_dci = dci;
        if (input) {
          in = number;
          in_packet = packet;
        } else {
          out = number;
          out_packet = packet;
        }
      }
    }
    at += d[0];
  }
  if (!configuration || !in || (kind == 8 && !out))
    goto failed;
  ctx = input_context(device, 0);
  ctx[0] = (ctx[0] & ~(31u << 27)) | (max_dci << 27);
  if (!command(page_physical(device->input), (12u << 10) | (slot << 24)) ||
      !xhci_control(slot, 0, 9, configuration, 0, NULL, 0))
    goto failed;
  if (kind == 9) {
    if (depth >= 5 ||
        !xhci_control(slot, 0xa0, 6, (speed >= 4 ? 0x2a : 0x29) << 8, 0,
                      device->descriptor, speed >= 4 ? 12 : 9))
      goto failed;
    unsigned children = device->descriptor[2],
             power_delay = device->descriptor[5];
    if (!children || children > 15)
      goto failed;
    memset(device->input, 0, sizeof(device->input));
    flags[1] = 1;
    ctx = input_context(device, 0);
    memcpy(ctx, device->output, context_bytes);
    ctx[0] |= 1u << 26;
    if (speed == 3 && device_protocol == 2)
      ctx[0] |= 1u << 25;
    ctx[1] = (ctx[1] & 0x00ffffff) | (children << 24);
    if (!command(page_physical(device->input), (13u << 10) | (slot << 24)))
      goto failed;
    if (speed >= 4 && !xhci_control(slot, 0x20, 12, depth, 0, NULL, 0))
      goto failed;
    for (unsigned child = 1; child <= children; child++)
      (void)xhci_control(slot, 0x23, 3, 8, child, NULL, 0);
    sleep_ticks((power_delay + 4) / 5 + 2);
    device->hub_ports = children;
    console_write("xHCI USB hub ready\n");
    for (unsigned child = 1; child <= children; child++) {
      if (!xhci_control(slot, 0xa3, 0, 0, child, device->descriptor, 4) ||
          !(device->descriptor[0] & 1))
        continue;
      device->hub_connected |= 1u << child;
      (void)xhci_control(slot, 0x23, 1, 16, child, NULL, 0);
      (void)hub_child_start(device, child);
    }
  } else if (kind == 8) {
    if (!usb_storage_attach(128 + slot, device->packet, interface, in, out,
                            in_packet, out_packet))
      goto failed;
  } else {
    if (!xhci_control(slot, 0x21, 11, 0, interface, NULL, 0))
      goto failed;
    device->hid = protocol;
    device->hid_ep = in * 2 + 1;
    device->hid_packet = in_packet;
    arm_hid(device);
    console_write(protocol == 1 ? "xHCI USB keyboard ready\n"
                                : "xHCI USB mouse ready\n");
  }
  return true;
failed:
  if (command(0, (10u << 10) | (slot << 24))) {
    dcbaa[slot] = 0;
    device->used = false;
  }
  return false;
}
static bool start_port(unsigned port, uint32_t status) {
  unsigned offset = 0x400 + (port - 1) * 16;
  if (!(status & 1)) return false;
  if (!(status & 2)) {
    write_reg(op, offset, (status & 0x0e00c200u) | (1u << 9) | 16);
    if (!wait_bits(op, offset, 16, 0, 100)) return false;
    status = read_reg(op, offset);
  }
  return (status & 3) == 3 &&
         enumerate(port, (status >> 10) & 15, 0, 0, 0, 0);
}
static void detach_branch(unsigned port, unsigned route, unsigned depth) {
  unsigned route_mask = (1u << (depth * 4)) - 1;
  for (int level = 5; level >= (int)depth; level--)
    for (unsigned i = 0; i < SLOTS; i++) {
      struct device *device = &devices[i];
      if (!device->used || device->port != port ||
          device->depth != (unsigned)level ||
          (device->route & route_mask) != route)
        continue;
      device->hid_pending = false;
      device->hub_ports = 0;
      if (bluetooth.slot == device->slot) {
        bluetooth_hid_reset();
        l2cap_reset();
        bluetooth_discovery_reset(false);
        memset(&bluetooth, 0, sizeof(bluetooth));
        memset(&pairing, 0, sizeof(pairing));
      }
      if (ethernet.slot == device->slot)
        memset(&ethernet, 0, sizeof(ethernet));
      if (uac.slot == device->slot)
        memset(&uac, 0, sizeof(uac));
      usb_storage_detach(128 + device->slot);
      brcm_usb_detach(device->slot);
      rndis_wlan_detach(device->slot);
      rtw8821cu_usb_detach(device->slot);
      if (command(0, (10u << 10) | (device->slot << 24))) {
        dcbaa[device->slot] = 0;
        device->used = false;
      }
    }
}
static void service_hubs(void) {
  static uint32_t last_poll;
  uint32_t now = clock_ticks();
  if ((uint32_t)(now - last_poll) < 25) return;
  last_poll = now;
  for (unsigned i = 0; i < SLOTS; i++) {
    struct device *hub = &devices[i];
    if (!hub->used || !hub->hub_ports) continue;
    for (unsigned child = 1; child <= hub->hub_ports; child++) {
      if (!xhci_control(hub->slot, 0xa3, 0, 0, child, hub->descriptor, 4))
        break;
      unsigned bit = 1u << child;
      bool connected = hub->descriptor[0] & 1;
      bool was_connected = (hub->hub_connected & bit) != 0;
      bool changed = hub->descriptor[2] & 1;
      if (!changed && connected == was_connected) continue;
      if (changed) (void)xhci_control(hub->slot, 0x23, 1, 16, child, NULL, 0);
      unsigned route = hub->route | (child << (hub->depth * 4));
      if (was_connected) detach_branch(hub->port, route, hub->depth + 1);
      hub->hub_connected &= ~bit;
      if (connected) {
        hub->hub_connected |= bit;
        (void)hub_child_start(hub, child);
      }
    }
  }
}
void xhci_service_ports(void) {
  if (!running || polling) return;
  for (unsigned port = 1; port <= ports; port++) {
    unsigned index = port - 1, offset = 0x400 + index * 16;
    uint32_t status = read_reg(op, offset);
    bool connected = status & 1;
    if (connected != port_present[index] || (status & (1u << 17))) {
      if (status & (1u << 17))
        write_reg(op, offset, (status & 0x0e00c200u) | (1u << 17));
      if (port_present[index]) detach_branch(port, 0, 0);
      port_present[index] = connected;
      port_pending[index] = connected;
      port_changed[index] = clock_ticks();
      continue;
    }
    if (port_pending[index] &&
        (uint32_t)(clock_ticks() - port_changed[index]) >= 10) {
      port_pending[index] = false;
      bool occupied = false;
      for (unsigned i = 0; i < SLOTS; i++)
        occupied |= devices[i].used && devices[i].port == port;
      if (!occupied) (void)start_port(port, status);
    }
  }
  service_hubs();
  bluetooth_discovery_poll(bluetooth_send_command);
  service_pairing();
  service_bt_acl();
  bluetooth_audio_poll();
  bluetooth_hid_poll();
  l2cap_poll();
}
void xhci_init(void) {
  const struct pci_device *pci = pci_find_class(12, 3, 0x30);
  uint64_t base = pci_memory_bar(pci, 0);
  if (!base || !platform_mmio(base, 0x10000))
    return;
  pci_enable(pci, 6);
  cap = page_pointer(base);
  unsigned length = read_reg(cap, 0) & 255;
  uint32_t hcs = read_reg(cap, 4), hcc = read_reg(cap, 16);
  ports = hcs >> 24;
  unsigned dboff = read_reg(cap, 20) & ~3u, rtoff = read_reg(cap, 24) & ~31u;
  if (length < 32 || !ports || ports > 64 ||
      !platform_mmio(base, length + 0x400 + ports * 16) ||
      !platform_mmio(base + dboff, 1024) || !platform_mmio(base + rtoff, 0x40))
    return;
  op = page_pointer(base + length);
  runtime = page_pointer(base + rtoff);
  doorbells = page_pointer(base + dboff);
  context_bytes = hcc & 4 ? 64 : 32;
  unsigned ext = (hcc >> 16) * 4;
  for (unsigned i = 0; ext && i < 64; i++) {
    if (!platform_mmio(base + ext, 8))
      return;
    volatile uint32_t *registers = page_pointer(base + ext);
    uint32_t value = registers[0];
    unsigned next = (value >> 8) & 255;
    if ((value & 255) == 1) {
      registers[0] = value | (1u << 24);
      if (!wait_bits(registers, 0, 1u << 16, 0, 200))
        return;
      registers[1] = 0;
    } else if ((value & 255) == 2 && (!next || next >= 4)) {
      if (!platform_mmio(base + ext, 16)) return;
      unsigned words = 4 + (registers[2] >> 28);
      if (!next || next >= words) {
        if (!platform_mmio(base + ext, words * 4)) return;
        protocol_ports(registers);
      }
    }
    if (!next)
      break;
    ext += next * 4;
  }
  write_reg(op, 0, read_reg(op, 0) & ~1u);
  if (!wait_bits(op, 4, 1, 1, 100))
    return;
  write_reg(op, 0, 2);
  if (!wait_bits(op, 0, 2, 0, 100) || !wait_bits(op, 4, 1u << 11, 0, 100) ||
      !(read_reg(op, 8) & 1))
    return;
  uint32_t params = read_reg(cap, 8);
  unsigned pads = ((params >> 27) & 31) | (((params >> 21) & 31) << 5);
  if (pads >= 1024)
    return;
  for (unsigned i = 0; i < pads; i++)
    scratch_list[i] = page_physical(scratch[i]);
  if (pads)
    dcbaa[0] = page_physical(scratch_list);
  ring_init(&commands, command_trbs);
  event_cycle = 1;
  segment.base = page_physical(events);
  segment.size = 256;
  write64(op, 0x30, page_physical(dcbaa));
  write64(op, 0x18, page_physical(commands.trb) | 1);
  write_reg(op, 0x38, (hcs & 255) < SLOTS ? hcs & 255 : SLOTS);
  write_reg(runtime, 0x28, 1);
  write64(runtime, 0x30, page_physical(&segment));
  write64(runtime, 0x38, page_physical(events));
  write_reg(runtime, 0x20, 0);
  write_reg(op, 0, 1);
  if (!wait_bits(op, 4, 1, 0, 100))
    return;
  running = true;
  console_write("xHCI controller ready\n");
  for (unsigned port = 1; port <= ports; port++) {
    unsigned offset = 0x400 + (port - 1) * 16;
    uint32_t status = read_reg(op, offset);
    if ((hcc & 8) && !(status & (1u << 9))) {
      write_reg(op, offset, (status & 0x0e00c200u) | (1u << 9));
      status = read_reg(op, offset);
    }
    port_present[port - 1] = status & 1;
    if (status & (1u << 17))
      write_reg(op, offset, (status & 0x0e00c200u) | (1u << 17));
    if (status & 1) (void)start_port(port, status);
  }
}
