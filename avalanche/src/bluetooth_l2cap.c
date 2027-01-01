#include "bluetooth_l2cap.h"

/* Bluetooth Core, Vol 3 Part A. One TX queue shares HCI credits between
 * signaling and both data channels. ACL fragments arrive on the same link. */
#define SIGNAL_CID 1
#define TX_LIMIT 8
static const struct l2cap_profile *profile;
static unsigned last_id;
static struct {
  unsigned size;
  uint8_t packet[L2CAP_MTU + 4];
} tx[TX_LIMIT];
static unsigned tx_head, tx_count;
static unsigned next_cid = 0x40;
static uint8_t rx[L2CAP_MTU + 4];
static unsigned rx_used, rx_length;

static unsigned get16(const uint8_t *p) { return p[0] | (p[1] << 8); }
static void put16(uint8_t *p, unsigned value) { p[0] = value; p[1] = value >> 8; }
bool l2cap_bind(const struct l2cap_profile *owner) {
  if (profile && profile != owner) return false;
  profile = owner;
  return true;
}
void l2cap_reset(void) {
  profile = NULL;
  tx_head = tx_count = rx_used = rx_length = 0;
}
static void fail(int error) {
  const struct l2cap_profile *owner = profile;
  l2cap_reset();
  if (owner) owner->failed(error);
}
bool l2cap_busy(void) { return tx_count != 0; }
bool l2cap_send(unsigned cid, const void *data, unsigned size) {
  if (size > L2CAP_MTU || size + 4 > usb_bluetooth_acl_capacity() ||
      tx_count == TX_LIMIT)
    return false;
  unsigned at = (tx_head + tx_count++) % TX_LIMIT;
  put16(tx[at].packet, size);
  put16(tx[at].packet + 2, cid);
  memcpy(tx[at].packet + 4, data, size);
  tx[at].size = size + 4;
  return true;
}
static bool signal(unsigned code, unsigned id, const void *data, unsigned size) {
  uint8_t command[48];
  if (size > sizeof(command) - 4) return false;
  command[0] = code;
  command[1] = id;
  put16(command + 2, size);
  if (size) memcpy(command + 4, data, size);
  return l2cap_send(SIGNAL_CID, command, size + 4);
}
static unsigned identifier(void) {
  last_id = last_id % 255 + 1;
  return last_id;
}
static unsigned allocate_cid(void) {
  unsigned cid = next_cid;
  next_cid = next_cid == 0xffff ? 0x40 : next_cid + 1;
  return cid;
}
bool l2cap_connect(struct l2cap_channel *channel, unsigned psm) {
  if (!profile || (profile->first != channel && profile->second != channel))
    return false;
  unsigned cid = allocate_cid();
  uint8_t request[4];
  *channel = (struct l2cap_channel){.local = cid, .mtu = L2CAP_MTU,
                                    .connect_id = identifier()};
  put16(request, psm);
  put16(request + 2, cid);
  return signal(2, channel->connect_id, request, sizeof(request));
}
bool l2cap_ready(const struct l2cap_channel *channel) {
  return channel->remote && !channel->disconnect_id &&
         channel->local_configured && channel->remote_configured;
}
void l2cap_close(struct l2cap_channel *channel) {
  if (!channel->remote || channel->disconnect_id) return;
  uint8_t request[4];
  put16(request, channel->remote);
  put16(request + 2, channel->local);
  channel->disconnect_id = identifier();
  (void)signal(6, channel->disconnect_id, request, sizeof(request));
}
static struct l2cap_channel *find_channel(unsigned local) {
  if (!profile || local < 0x40) return NULL;
  if (profile->first->local == local) return profile->first;
  if (profile->second->local == local) return profile->second;
  return NULL;
}
static void signaling_command(unsigned code, unsigned id, const uint8_t *data,
                              unsigned size) {
  if (!id) return;
  if (code == 1 && size >= 2 && profile) {
    struct l2cap_channel *channels[] = {profile->first, profile->second};
    for (unsigned n = 0; n < 2; n++)
      if (id == channels[n]->connect_id || id == channels[n]->config_id ||
          id == channels[n]->disconnect_id) { fail(-95); return; }
  } else if (code == 3 && size == 8) {
    struct l2cap_channel *channel = find_channel(get16(data + 2));
    if (!channel || id != channel->connect_id || channel->remote) return;
    unsigned result = get16(data + 4);
    if (result == 1) return;
    if (result || get16(data) < 0x40) { fail(-5); return; }
    if (profile->first->remote == get16(data) ||
        profile->second->remote == get16(data)) { fail(-22); return; }
    channel->remote = get16(data);
    channel->connect_id = 0;
    channel->config_id = identifier();
    uint8_t request[8] = {0};
    put16(request, channel->remote);
    request[4] = 1;
    request[5] = 2;
    put16(request + 6, L2CAP_MTU);
    if (!signal(4, channel->config_id, request, sizeof(request))) fail(-5);
  } else if (code == 4 && size >= 4) {
    struct l2cap_channel *channel = find_channel(get16(data));
    if (!channel || !channel->remote) return;
    unsigned flags = get16(data + 2), result = flags ? 2 : 0;
    unsigned mtu = L2CAP_MTU;
    for (unsigned i = 4; i < size;) {
      if (size - i < 2) { result = 2; break; }
      unsigned length = data[i + 1];
      if (length > size - i - 2) { result = 2; break; }
      if (data[i] == 1 && length == 2) {
        mtu = get16(data + i + 2);
        if (mtu < 48) result = 2;
      } else if (data[i] == 2 && length == 2) {
        /* Flush timeout governs the peer's outbound channel. */
      } else if (data[i] == 4 && length == 9 && !data[i + 2]) {
        /* Basic mode is the default on both sides. */
      } else if (!(data[i] & 128))
        result = 2;
      i += 2 + length;
    }
    uint8_t reply[6] = {0};
    put16(reply, channel->remote);
    put16(reply + 4, result);
    if (!result) {
      channel->mtu = mtu;
      channel->remote_configured = true;
    }
    if (!signal(5, id, reply, sizeof(reply))) fail(-5);
  } else if (code == 5 && size >= 6) {
    struct l2cap_channel *channel = find_channel(get16(data));
    if (!channel || id != channel->config_id) return;
    if (get16(data + 4) == 4) return;
    if (get16(data + 2) || get16(data + 4)) { fail(-95); return; }
    channel->config_id = 0;
    channel->local_configured = true;
  } else if (code == 2 && size == 4) {
    uint8_t reply[8] = {0};
    put16(reply + 2, get16(data + 2));
    put16(reply + 4, 2);
    (void)signal(3, id, reply, sizeof(reply));
  } else if (code == 6 && size == 4) {
    struct l2cap_channel *channel = find_channel(get16(data));
    if (!channel || channel->remote != get16(data + 2)) return;
    if (!signal(7, id, data, size)) { fail(-5); return; }
    channel->remote = 0;
    if (!channel->disconnect_id) {
      if (profile->peer_closed) profile->peer_closed();
      else profile->failed(-19);
    }
  } else if (code == 7 && size == 4) {
    struct l2cap_channel *channel = find_channel(get16(data + 2));
    if (channel && channel->disconnect_id == id && channel->remote == get16(data))
      channel->remote = 0;
  } else if (code == 10 && size == 2) {
    uint8_t reply[12] = {data[0], data[1]};
    unsigned kind = get16(data), length = 4;
    if (kind == 1) { put16(reply + 4, L2CAP_MTU); length = 6; }
    else if (kind == 2) length = 8;
    else put16(reply + 2, 1);
    (void)signal(11, id, reply, length);
  } else if (code == 8 && size <= 44)
    (void)signal(9, id, data, size);
}
void l2cap_receive(const uint8_t *packet, unsigned size) {
  if (size < 4 || get16(packet + 2) != size - 4 || (packet[1] & 0xc0)) {
    rx_used = 0;
    return;
  }
  unsigned boundary = (packet[1] >> 4) & 3;
  packet += 4;
  size -= 4;
  if (boundary != 1) {
    rx_used = 0;
    if (size < 4) return;
    rx_length = get16(packet) + 4;
    if (rx_length > sizeof(rx)) { rx_length = 0; return; }
  } else if (!rx_used)
    return;
  if (size > rx_length - rx_used) { rx_used = 0; return; }
  memcpy(rx + rx_used, packet, size);
  rx_used += size;
  if (rx_used != rx_length) return;
  unsigned cid = get16(rx + 2);
  if (cid == SIGNAL_CID) {
    for (unsigned at = 4; at + 4 <= rx_length;) {
      unsigned length = get16(rx + at + 2);
      if (length > rx_length - at - 4) break;
      signaling_command(rx[at], rx[at + 1], rx + at + 4, length);
      at += length + 4;
    }
  } else {
    struct l2cap_channel *channel = find_channel(cid);
    if (channel && l2cap_ready(channel))
      profile->receive(channel, rx + 4, rx_length - 4);
  }
  rx_used = 0;
}
void l2cap_poll(void) {
  if (!tx_count || !usb_bluetooth_acl_capacity()) return;
  int result = usb_bluetooth_acl_send(tx[tx_head].packet, tx[tx_head].size);
  /* xHCI may deliver a disconnect while servicing a bulk transfer. */
  if (!tx_count) return;
  if (result < 0) fail(result);
  else if (result > 0) {
    tx_head = (tx_head + 1) % TX_LIMIT;
    tx_count--;
  }
}
