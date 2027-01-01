#ifndef AVALANCHE_BLUETOOTH_L2CAP_H
#define AVALANCHE_BLUETOOTH_L2CAP_H
#include "usb.h"

#define L2CAP_MTU 672
struct l2cap_channel {
  unsigned local, remote, mtu, connect_id, config_id, disconnect_id;
  bool local_configured, remote_configured;
};
/* One encrypted ACL link, two Basic Mode channels per profile. Channel
 * storage belongs to the profile until the link closes. */
struct l2cap_profile {
  struct l2cap_channel *first, *second;
  void (*receive)(struct l2cap_channel *, const uint8_t *, unsigned);
  void (*failed)(int);
  void (*peer_closed)(void);
};
bool l2cap_bind(const struct l2cap_profile *);
void l2cap_reset(void);
bool l2cap_connect(struct l2cap_channel *, unsigned psm);
bool l2cap_ready(const struct l2cap_channel *);
void l2cap_close(struct l2cap_channel *);
bool l2cap_send(unsigned cid, const void *, unsigned);
bool l2cap_busy(void);
void l2cap_receive(const uint8_t *, unsigned);
void l2cap_poll(void);

#endif
