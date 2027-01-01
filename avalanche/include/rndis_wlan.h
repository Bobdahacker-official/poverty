#ifndef AVALANCHE_RNDIS_WLAN_H
#define AVALANCHE_RNDIS_WLAN_H
#include "system.h"

struct rndis_wlan_config {
  unsigned configuration, control, data, alternate;
  unsigned input, output, input_packet, output_packet;
};

bool rndis_wlan_match(unsigned vendor, unsigned product);
bool rndis_wlan_parse(const uint8_t *descriptor, unsigned size,
                      struct rndis_wlan_config *out);
void rndis_wlan_attach(unsigned slot, unsigned vendor, unsigned product,
                       const struct rndis_wlan_config *config);
void rndis_wlan_detach(unsigned slot);
bool rndis_wlan_attached(void);
bool rndis_wlan_connected(void);
bool rndis_wlan_mac(uint8_t address[6]);
const char *rndis_wlan_model(void);
bool rndis_wlan_send(const void *frame, unsigned length);
void rndis_wlan_poll(void (*receive)(const uint8_t *, uint32_t));
void rndis_wlan_command(const char *operation);

#endif
