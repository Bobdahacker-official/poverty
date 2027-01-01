#ifndef AVALANCHE_WPA2_H
#define AVALANCHE_WPA2_H
#include "system.h"

bool wpa2_ccmp_psk(const uint8_t *rsn_body, unsigned length);
int wpa2_read_key(const char *path, uint8_t key[66]);
void wpa2_derive_pmk(const uint8_t *ssid, unsigned ssid_length,
                     const uint8_t *key, unsigned key_length, uint8_t pmk[32]);

/* WPA2-Personal, CCMP-128, EAPOL-Key descriptor version 2. The driver supplies
 * nonces and the wire transport and programs traffic keys on the radio. */
struct wpa2_io {
  bool (*nonce)(void *, unsigned);
  bool (*send)(const void *, unsigned);
  bool (*install)(bool pairwise, unsigned index, const uint8_t *material,
                  const uint8_t *rsc);
};
struct wpa2_session {
  uint8_t mac[6], ap[6], pmk[32], snonce[32], anonce[32], ptk[48], gtk[16];
  uint8_t beacon_rsn[257], request_rsn[257];
  unsigned beacon_length, request_length, gtk_index;
  uint8_t active_keys[32], active_nonce[32];
  uint64_t replay, pending_replay;
  bool last_pairwise;
  bool pending, authorized;
};

bool wpa2_begin(struct wpa2_session *s, const uint8_t mac[6], const uint8_t ap[6],
                const uint8_t pmk[32], const uint8_t *rsn, unsigned length);
void wpa2_clear(struct wpa2_session *s);
bool wpa2_association_ie(struct wpa2_session *s, const uint8_t *ies, unsigned size);
/* Consume EAPOL-Key frames. False signals a fatal local I/O or entropy error. */
bool wpa2_receive(struct wpa2_session *s, const struct wpa2_io *io,
                  const uint8_t *frame, unsigned length);

#endif
