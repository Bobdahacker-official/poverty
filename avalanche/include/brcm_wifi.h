#ifndef AVALANCHE_BRCM_WIFI_H
#define AVALANCHE_BRCM_WIFI_H

#include "system.h"

void brcm_wifi_profiles_init(void);
void brcm_wifi_command(const char *operation);
void brcm_wifi_event(const uint8_t *frame, unsigned length);
void brcm_wifi_poll(void);
void brcm_wifi_detached(void);
bool brcm_wifi_connected(void);

#endif
