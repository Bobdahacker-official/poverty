/* SPDX-License-Identifier: ISC
 * Shared WPA2-Personal station logic. RSN selection adapted from brcm_wifi.c.
 * Copyright (c) 2010, 2012 Broadcom Corporation
 * See vendor/brcmfmac/LICENSE.
 */
#include "wpa2.h"
#include "../vendor/bearssl/bearssl_hmac.h"
#include "../vendor/bearssl/bearssl_block.h"

enum { PSK_BYTES = 64, PMK_BYTES = 32 };

static uint16_t le16(const uint8_t *p) {
  return (uint16_t)p[0] | (uint16_t)p[1] << 8;
}
static void erase(void *buffer, unsigned size) {
  volatile uint8_t *p = buffer;
  while (size--) *p++ = 0;
}
static bool rsn_suite(const uint8_t *p, unsigned suite) {
  return p[0] == 0 && p[1] == 0x0f && p[2] == 0xac && p[3] == suite;
}
static bool rsn_list(const uint8_t **data, unsigned *remaining,
                     unsigned suite) {
  const uint8_t *p = *data;
  if (*remaining < 2) return false;
  unsigned count = le16(p);
  unsigned bytes = 2 + count * 4;
  if (!count || bytes > *remaining) return false;
  bool supported = false;
  for (unsigned i = 0; i < count; i++)
    if (rsn_suite(p + 2 + i * 4, suite)) supported = true;
  *data = p + bytes;
  *remaining -= bytes;
  return supported;
}
bool wpa2_ccmp_psk(const uint8_t *data, unsigned length) {
  if (length < 6 || le16(data) != 1 || !rsn_suite(data + 2, 4)) return false;
  data += 6;
  length -= 6;
  if (!rsn_list(&data, &length, 4) || !rsn_list(&data, &length, 2))
    return false;
  /* Both station paths use WPA2 PSK with CCMP and no required PMF. */
  return !length || (length >= 2 && !(le16(data) & (1u << 6)));
}

int wpa2_read_key(const char *path, uint8_t key[PSK_BYTES + 2]) {
  int length = fs_read(path, key, PSK_BYTES + 2);
  if (length < 0) return length;
  if (length && key[length - 1] == '\n') length--;
  if (length && key[length - 1] == '\r') length--;
  if (length < 8 || length > PSK_BYTES) return -22;
  for (int i = 0; i < length; i++) {
    unsigned c = key[i];
    if (c < 32 || c > 126 || (length == PSK_BYTES &&
        !(c >= '0' && c <= '9') && !((c | 32) >= 'a' && (c | 32) <= 'f')))
      return -22;
  }
  return length;
}

static unsigned hex_value(unsigned c) {
  return c >= '0' && c <= '9' ? c - '0' : (c | 32) - 'a' + 10;
}
void wpa2_derive_pmk(const uint8_t *ssid, unsigned ssid_length,
                     const uint8_t *key,
                     unsigned key_length, uint8_t pmk[PMK_BYTES]) {
  if (key_length == PSK_BYTES) {
    for (unsigned i = 0; i < PMK_BYTES; i++)
      pmk[i] = hex_value(key[i * 2]) * 16 + hex_value(key[i * 2 + 1]);
    return;
  }

  /* WPA2-Personal uses PBKDF2-HMAC-SHA1 with the SSID and 4096 rounds. */
  br_hmac_key_context hmac_key;
  br_hmac_context hmac;
  br_hmac_key_init(&hmac_key, &br_sha1_vtable, key, key_length);
  uint8_t block[br_sha1_SIZE], round[br_sha1_SIZE];
  for (unsigned offset = 0, index = 1; offset < PMK_BYTES; index++) {
    uint8_t counter[4] = {0, 0, 0, index};
    br_hmac_init(&hmac, &hmac_key, 0);
    br_hmac_update(&hmac, ssid, ssid_length);
    br_hmac_update(&hmac, counter, sizeof(counter));
    br_hmac_out(&hmac, round);
    memcpy(block, round, sizeof(block));
    for (unsigned i = 1; i < 4096; i++) {
      br_hmac_init(&hmac, &hmac_key, 0);
      br_hmac_update(&hmac, round, sizeof(round));
      br_hmac_out(&hmac, round);
      for (unsigned j = 0; j < sizeof(block); j++) block[j] ^= round[j];
    }
    unsigned count = PMK_BYTES - offset;
    if (count > sizeof(block)) count = sizeof(block);
    memcpy(pmk + offset, block, count);
    offset += count;
  }
  erase(&hmac, sizeof(hmac));
  erase(&hmac_key, sizeof(hmac_key));
  erase(block, sizeof(block));
  erase(round, sizeof(round));
}

static bool equal(const uint8_t *a, const uint8_t *b, unsigned size) {
  unsigned difference = 0;
  for (unsigned i = 0; i < size; i++) difference |= a[i] ^ b[i];
  return difference == 0;
}
static unsigned be16(const uint8_t *p) {
  return (unsigned)p[0] << 8 | p[1];
}
static void put16(uint8_t *p, unsigned value) {
  p[0] = value >> 8;
  p[1] = value;
}
void wpa2_clear(struct wpa2_session *s) {
  erase(s, sizeof(*s));
}
bool wpa2_begin(struct wpa2_session *s, const uint8_t mac[6], const uint8_t ap[6],
                const uint8_t pmk[32], const uint8_t *rsn, unsigned length) {
  static const uint8_t cc_psk[] = {
    48,20,1,0, 0,15,172,4, 1,0,0,15,172,4, 1,0,0,15,172,2, 0,0
  };
  wpa2_clear(s);
  if (length < 2 || rsn[0] != 48 || length != 2u + rsn[1] ||
      !wpa2_ccmp_psk(rsn + 2, length - 2)) return false;
  memcpy(s->mac, mac, 6);
  memcpy(s->ap, ap, 6);
  memcpy(s->pmk, pmk, 32);
  memcpy(s->beacon_rsn, rsn, length);
  s->beacon_length = length;
  memcpy(s->request_rsn, cc_psk, sizeof(cc_psk));
  s->request_length = sizeof(cc_psk);
  return true;
}
bool wpa2_association_ie(struct wpa2_session *s, const uint8_t *ies, unsigned size) {
  while (size >= 2 && size >= 2u + ies[1]) {
    unsigned bytes = 2u + ies[1];
    if (ies[0] == 48) {
      if (!wpa2_ccmp_psk(ies + 2, ies[1])) return false;
      memcpy(s->request_rsn, ies, bytes);
      s->request_length = bytes;
      return true;
    }
    ies += bytes;
    size -= bytes;
  }
  return false;
}

/* IEEE 802.11 PTK derivation orders both address and nonce pairs. */
static void ordered_pair(uint8_t *p, const uint8_t *a, const uint8_t *b, unsigned n) {
  unsigned i = 0;
  while (i < n && a[i] == b[i]) i++;
  bool swap = i < n && a[i] > b[i];
  memcpy(p, swap ? b : a, n);
  memcpy(p + n, swap ? a : b, n);
}
static void sha1_mac(const uint8_t *key, unsigned keylen, const uint8_t *data,
                     unsigned length, uint8_t *out, unsigned bytes) {
  br_hmac_key_context k;
  br_hmac_context h;
  br_hmac_key_init(&k, &br_sha1_vtable, key, keylen);
  br_hmac_init(&h, &k, bytes);
  br_hmac_update(&h, data, length);
  br_hmac_out(&h, out);
  erase(&h, sizeof(h));
  erase(&k, sizeof(k));
}
static void derive_ptk(struct wpa2_session *s) {
  static const char label[] = "Pairwise key expansion";
  uint8_t data[sizeof(label) + 12 + 64 + 1];
  memcpy(data, label, sizeof(label)); /* include the separator */
  ordered_pair(data + sizeof(label), s->ap, s->mac, 6);
  ordered_pair(data + sizeof(label) + 12, s->anonce, s->snonce, 32);
  for (unsigned i = 0; i < 3; i++) {
    data[sizeof(data) - 1] = i;
    sha1_mac(s->pmk, 32, data, sizeof(data), s->ptk + i * 20, i == 2 ? 8 : 20);
  }
  erase(data, sizeof(data));
}

/* RFC 3394 section 2.2.2. One AES block with a zero CBC IV is AES^-1. */
static bool unwrap(const uint8_t *kek, uint8_t *data, unsigned size) {
  if (size < 24 || size % 8) return false;
  br_aes_ct_cbcdec_keys aes;
  br_aes_ct_cbcdec_init(&aes, kek, 16);
  unsigned n = size / 8 - 1;
  uint8_t block[16];
  for (unsigned t = 6 * n; t; t--) {
    unsigned offset = 8 * (1 + (t - 1) % n);
    uint8_t iv[16] = {0};
    memcpy(block, data, 8);
    block[6] ^= t >> 8;
    block[7] ^= t;
    memcpy(block + 8, data + offset, 8);
    br_aes_ct_cbcdec_run(&aes, iv, block, 16);
    memcpy(data, block, 8);
    memcpy(data + offset, block + 8, 8);
  }
  erase(&aes, sizeof(aes));
  erase(block, sizeof(block));
  static const uint8_t a[8] = {166,166,166,166,166,166,166,166};
  return equal(a, data, 8);
}

enum {
  KEY_HEADER = 99, MIC = 81, MAX_KEY_DATA = 1024,
  PAIR_1 = 0x008a, PAIR_2 = 0x010a, PAIR_3 = 0x13ca, PAIR_4 = 0x030a,
  GROUP_1 = 0x1382, GROUP_2 = 0x0302
};
static bool reply(struct wpa2_session *s, const struct wpa2_io *io,
                  const uint8_t *request, unsigned flags, const uint8_t *kck) {
  unsigned extra = flags == PAIR_2 ? s->request_length : 0;
  uint8_t frame[14 + KEY_HEADER + sizeof(s->request_rsn)] = {0};
  memcpy(frame, s->ap, 6);
  memcpy(frame + 6, s->mac, 6);
  put16(frame + 12, 0x888e);
  uint8_t *p = frame + 14;
  p[0] = request[0];
  p[1] = 3;
  put16(p + 2, KEY_HEADER + extra - 4);
  p[4] = 2;
  put16(p + 5, flags);
  memcpy(p + 9, request + 9, 8);
  if (extra) {
    memcpy(p + 17, s->snonce, 32);
    put16(p + 97, extra);
    memcpy(p + KEY_HEADER, s->request_rsn, extra);
  }
  sha1_mac(kck, 16, p, KEY_HEADER + extra, p + MIC, 16);
  return io->send(frame, 14 + KEY_HEADER + extra);
}

static const uint8_t *find_gtk(const struct wpa2_session *s, const uint8_t *ie,
                                unsigned length, bool pairwise) {
  bool rsn = false;
  const uint8_t *gtk = NULL;
  while (length) {
    if (ie[0] == 221 && (length == 1 || !ie[1])) break; /* AES wrap padding */
    if (length < 2 || length < 2u + ie[1]) return NULL;
    unsigned bytes = 2u + ie[1];
    if (ie[0] == 48) {
      if (rsn || bytes != s->beacon_length || !equal(ie, s->beacon_rsn, bytes))
        return NULL;
      rsn = true;
    } else if (ie[0] == 221 && bytes >= 6 && rsn_suite(ie + 2, 1)) {
      if (gtk || bytes != 24) return NULL;
      gtk = ie + 6;
    }
    length -= bytes;
    ie += bytes;
  }
  return pairwise && !rsn ? NULL : gtk;
}
static bool install_keys(struct wpa2_session *s, const struct wpa2_io *io,
                         const uint8_t *p, unsigned length, uint64_t replay) {
  bool pair = be16(p + 5) == PAIR_3;
  bool retry = s->authorized && s->last_pairwise == pair &&
               (!pair || equal(p + 17, s->active_nonce, 32));
  if (s->authorized && (replay < s->replay || (replay == s->replay && !retry)))
    return true;
  if (pair && !retry && (!s->pending || replay <= s->pending_replay ||
                          !equal(p + 17, s->anonce, 32))) return true;
  if (!pair && !s->authorized) return true;
  const uint8_t *keys = pair && !retry ? s->ptk : s->active_keys;
  uint8_t copy[KEY_HEADER + MAX_KEY_DATA], mic[16];
  memcpy(copy, p, length);
  memset(copy + MIC, 0, 16);
  sha1_mac(keys, 16, copy, length, mic, sizeof(mic));
  if (!equal(mic, p + MIC, 16) ||
      !unwrap(keys + 16, copy + KEY_HEADER, length - KEY_HEADER)) {
    erase(copy, length);
    return true;
  }
  const uint8_t *gtk = find_gtk(s, copy + KEY_HEADER + 8, length - KEY_HEADER - 8, pair);
  if (!gtk) {
    erase(copy, length);
    return true;
  }

  /* A lost final response can trigger retries with fresh replay counters.
   * Re-acknowledge them without resetting the radio's packet numbers. */
  unsigned index = gtk[0] & 3;
  bool same = s->authorized && equal(s->gtk, gtk + 2, 16);
  if ((same && index != s->gtk_index) ||
      (!same && ((pair && retry) || (s->authorized && replay == s->replay)))) {
    erase(copy, length);
    return true;
  }
  bool ok;
  if (pair) {
    ok = reply(s, io, p, PAIR_4, keys);
    if (ok && !retry) {
      ok = io->install(true, 0, s->ptk + 32, NULL);
      memcpy(s->active_keys, s->ptk, 32);
      memcpy(s->active_nonce, s->anonce, 32);
      erase(s->ptk, sizeof(s->ptk));
      s->pending = false;
    }
  } else ok = true;
  if (ok && !same) {
    ok = io->install(false, index, gtk + 2, p + 65);
    memcpy(s->gtk, gtk + 2, 16);
    s->gtk_index = index;
  }
  if (ok && !pair) ok = reply(s, io, p, GROUP_2, keys);
  erase(copy, length);
  if (ok) {
    s->last_pairwise = pair;
    s->replay = replay;
    s->authorized = true;
  }
  return ok;
}

bool wpa2_receive(struct wpa2_session *s, const struct wpa2_io *io,
                  const uint8_t *frame, unsigned length) {
  if (length < 14 + KEY_HEADER || be16(frame + 12) != 0x888e ||
      !equal(frame, s->mac, 6) || !equal(frame + 6, s->ap, 6)) return true;
  const uint8_t *p = frame + 14;
  unsigned extra = be16(p + 97), flags = be16(p + 5);
  if ((p[0] != 1 && p[0] != 2) || p[1] != 3 || p[4] != 2 ||
      extra > MAX_KEY_DATA || KEY_HEADER + extra > length - 14 ||
      be16(p + 2) != KEY_HEADER + extra - 4) return true;
  uint64_t replay = 0;
  for (unsigned i = 9; i < 17; i++) replay = (replay << 8) | p[i];
  if (flags == PAIR_1 && be16(p + 7) == 16) {
    static const uint8_t zero[32] = {0};
    if (equal(p + 17, zero, 32) || (s->authorized &&
        (replay <= s->replay || equal(p + 17, s->active_nonce, 32)))) return true;
    if (!s->pending || !equal(s->anonce, p + 17, 32)) {
      if (!io->nonce(s->snonce, 32)) return false;
      memcpy(s->anonce, p + 17, 32);
      derive_ptk(s);
      s->pending = true;
    } else if (replay < s->pending_replay) return true;
    s->pending_replay = replay;
    return reply(s, io, p, PAIR_2, s->ptk);
  }
  if ((flags == PAIR_3 && be16(p + 7) == 16) ||
      (flags & ~0x40u) == GROUP_1)
    return install_keys(s, io, p, KEY_HEADER + extra, replay);
  return true;
}
