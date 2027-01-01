#include "bluetooth_l2cap.h"

/* AVDTP SBC source for elementary SBC streams. */
#define AVDTP_PSM 0x19
enum audio_phase {
  BT_AUDIO_IDLE, BT_AUDIO_SIGNAL, BT_AUDIO_DISCOVER, BT_AUDIO_CAPS,
  BT_AUDIO_CONFIGURE, BT_AUDIO_OPEN, BT_AUDIO_MEDIA, BT_AUDIO_START,
  BT_AUDIO_STREAM, BT_AUDIO_CLOSE, BT_AUDIO_ERROR
};
static struct {
  struct l2cap_channel signal, media;
  enum audio_phase phase;
  unsigned label, expected, seid;
  unsigned offset, size, frame_bytes, samples, rate, flags, bitpool;
  uint32_t timestamp, began, deadline, ssrc;
  uint16_t sequence;
  int error;
  char path[256];
} player;
static void big32(uint8_t *p, uint32_t value) {
  for (unsigned i = 0; i < 4; i++) p[i] = value >> (24 - i * 8);
}
static void fail(int error) {
  player.error = error;
  player.phase = BT_AUDIO_ERROR;
  l2cap_reset();
  usb_bluetooth_disconnect();
}
static bool avdtp_command(unsigned command, const void *data, unsigned size) {
  uint8_t packet[24];
  if (!player.signal.remote || size > sizeof(packet) - 2) return false;
  player.label = (player.label + 1) & 15;
  player.expected = command;
  packet[0] = player.label << 4;
  packet[1] = command;
  if (size) memcpy(packet + 2, data, size);
  player.deadline = clock_ticks() + 500;
  return l2cap_send(player.signal.remote, packet, size + 2);
}
static void sbc_configuration(uint8_t *config) {
  config[0] = (0x80u >> (player.flags >> 6)) |
              (8u >> ((player.flags >> 2) & 3));
  config[1] = (0x80u >> ((player.flags >> 4) & 3)) |
              ((player.flags & 1) ? 4u : 8u) |
              ((player.flags & 2) ? 2u : 1u);
}
static void close_channels(void) {
  l2cap_close(&player.media);
  l2cap_close(&player.signal);
  player.phase = BT_AUDIO_IDLE;
}
static void avdtp_receive(const uint8_t *data, unsigned size) {
  if (size < 2 || (data[0] & 12)) return;
  if (!(data[0] & 3)) {
    uint8_t reject[] = {(data[0] & 0xf0) | 1, data[1]};
    (void)l2cap_send(player.signal.remote, reject, sizeof(reject));
    return;
  }
  if ((data[0] >> 4) != player.label || data[1] != player.expected) return;
  if ((data[0] & 3) != 2) { fail(-95); return; }
  unsigned command = player.expected;
  player.expected = 0;
  data += 2;
  size -= 2;
  if (command == 1 && player.phase == BT_AUDIO_DISCOVER) {
    unsigned seid = 0;
    for (unsigned i = 0; i + 1 < size; i += 2)
      if (!(data[i] & 2) && (data[i + 1] & 0xf8) == 8 &&
          (data[i] >> 2) && (data[i] >> 2) < 63) {
        seid = data[i] & 0xfc;
        break;
      }
    if (!seid) { fail(-19); return; }
    player.seid = seid;
    uint8_t endpoint = seid;
    player.phase = BT_AUDIO_CAPS;
    if (!avdtp_command(2, &endpoint, 1)) fail(-5);
  } else if (command == 2 && player.phase == BT_AUDIO_CAPS) {
    uint8_t cfg[2];
    sbc_configuration(cfg);
    bool transport = false, codec = false;
    for (unsigned i = 0; i + 2 <= size;) {
      unsigned category = data[i], length = data[i + 1];
      if (length > size - i - 2) { fail(-22); return; }
      const uint8_t *p = data + i + 2;
      if (category == 1 && !length) transport = true;
      if (category == 7 && length == 6 && !p[0] && !p[1] &&
          (p[2] & cfg[0]) == cfg[0] && (p[3] & cfg[1]) == cfg[1] &&
          player.bitpool >= p[4] && player.bitpool <= p[5]) codec = true;
      i += length + 2;
    }
    if (!transport || !codec) { fail(-95); return; }
    uint8_t set[] = {player.seid, 4, 1, 0, 7, 6, 0, 0, cfg[0], cfg[1],
                     player.bitpool, player.bitpool};
    player.phase = BT_AUDIO_CONFIGURE;
    if (!avdtp_command(3, set, sizeof(set))) fail(-5);
  } else if (command == 3 && player.phase == BT_AUDIO_CONFIGURE) {
    uint8_t endpoint = player.seid;
    player.phase = BT_AUDIO_OPEN;
    if (!avdtp_command(6, &endpoint, 1)) fail(-5);
  } else if (command == 6 && player.phase == BT_AUDIO_OPEN) {
    player.phase = BT_AUDIO_MEDIA;
    player.deadline = clock_ticks() + 500;
    if (!l2cap_connect(&player.media, AVDTP_PSM)) fail(-5);
  } else if (command == 7 && player.phase == BT_AUDIO_START) {
    player.phase = BT_AUDIO_STREAM;
    player.began = clock_ticks();
    player.deadline = player.began + 200;
  } else if (command == 8 && player.phase == BT_AUDIO_CLOSE)
    close_channels();
}
static void audio_data(struct l2cap_channel *channel, const uint8_t *data, unsigned size) {
  if (channel == &player.signal) avdtp_receive(data, size);
}
static const struct l2cap_profile audio_profile = {
  &player.signal, &player.media, audio_data, fail, NULL
};
int bluetooth_audio_start(const char *path) {
  if (player.phase != BT_AUDIO_IDLE && player.phase != BT_AUDIO_ERROR) return -16;
  if (usb_bluetooth_acl_capacity() < 48) return -19;
  unsigned path_length = strlen(path);
  if (path_length >= sizeof(player.path)) return -36;
  int size = fs_size(path);
  uint8_t header[4];
  if (size < 4 || fs_read_at(path, 0, header, sizeof(header)) != 4 ||
      header[0] != 0x9c)
    return -22;
  unsigned flags = header[1], mode = (flags >> 2) & 3, bitpool = header[2];
  unsigned channels = mode ? 2 : 1, blocks = 4 * (((flags >> 4) & 3) + 1);
  unsigned bands = flags & 1 ? 8 : 4;
  if (bitpool < 2 || bitpool > 250 || bitpool > bands * (mode < 2 ? 16 : 32))
    return -22;
  unsigned bits = blocks * bitpool * (mode == 1 ? 2 : 1) +
                  (mode == 3 ? bands : 0);
  unsigned frame = 4 + bands * channels / 2 + (bits + 7) / 8;
  if ((unsigned)size % frame || frame + 17 > usb_bluetooth_acl_capacity())
    return -95;
  if (!l2cap_bind(&audio_profile)) return -16;
  memset(&player, 0, sizeof(player));
  memcpy(player.path, path, path_length + 1);
  player.size = size;
  player.flags = flags;
  player.bitpool = bitpool;
  player.frame_bytes = frame;
  player.samples = blocks * bands;
  static const unsigned rates[] = {16000, 32000, 44100, 48000};
  player.rate = rates[flags >> 6];
  player.ssrc = clock_ticks() ^ ((uint32_t)size << 12);
  player.phase = BT_AUDIO_SIGNAL;
  player.deadline = clock_ticks() + 500;
  if (!l2cap_connect(&player.signal, AVDTP_PSM)) { fail(-5); return -5; }
  return 0;
}
int bluetooth_audio_status(void) {
  if (player.phase == BT_AUDIO_ERROR) return player.error;
  return player.phase != BT_AUDIO_IDLE;
}
unsigned bluetooth_audio_bytes(void) { return player.offset; }
void bluetooth_audio_stop(void) {
  if (player.phase == BT_AUDIO_STREAM) {
    uint8_t endpoint = player.seid;
    player.phase = BT_AUDIO_CLOSE;
    if (!avdtp_command(8, &endpoint, 1)) fail(-5);
  } else if (player.phase != BT_AUDIO_IDLE && player.phase != BT_AUDIO_ERROR &&
             player.phase != BT_AUDIO_CLOSE)
    fail(-125);
}
static void media_packet(void) {
  if (l2cap_busy()) return;
  if (player.offset == player.size) {
    bluetooth_audio_stop();
    return;
  }
  unsigned mtu = usb_bluetooth_acl_capacity() - 4;
  if (mtu > player.media.mtu) mtu = player.media.mtu;
  if (mtu > L2CAP_MTU) mtu = L2CAP_MTU;
  if (mtu < 13 + player.frame_bytes) { fail(-95); return; }
  uint32_t now = clock_ticks();
  uint64_t wanted = (uint64_t)(now - player.began + 3) * player.rate / 100;
  if (player.timestamp >= wanted) return;
  unsigned frames = (wanted - player.timestamp) / player.samples;
  unsigned capacity = (mtu - 13) / player.frame_bytes;
  if (frames > capacity) frames = capacity;
  if (frames > 15) frames = 15;
  unsigned remaining = (player.size - player.offset) / player.frame_bytes;
  if (frames > remaining) frames = remaining;
  if (!frames) return;
  uint8_t media[L2CAP_MTU] = {0x80, 96};
  media[2] = player.sequence >> 8;
  media[3] = player.sequence;
  big32(media + 4, player.timestamp);
  big32(media + 8, player.ssrc);
  media[12] = frames;
  unsigned length = frames * player.frame_bytes;
  if (fs_read_at(player.path, player.offset, media + 13, length) != (int)length) {
    fail(-5);
    return;
  }
  for (unsigned i = 0; i < frames; i++) {
    uint8_t *frame = media + 13 + i * player.frame_bytes;
    if (frame[0] != 0x9c || frame[1] != player.flags || frame[2] != player.bitpool) {
      fail(-22);
      return;
    }
  }
  if (!l2cap_send(player.media.remote, media, length + 13)) return;
  player.offset += length;
  player.timestamp += frames * player.samples;
  player.sequence++;
  player.deadline = now + 200;
}
void bluetooth_audio_poll(void) {
  if (!usb_bluetooth_acl_capacity()) {
    if (bluetooth_audio_status() > 0) fail(-19);
    return;
  }
  if (bluetooth_audio_status() > 0 &&
      (int32_t)(clock_ticks() - player.deadline) >= 0) {
    fail(-110);
    return;
  }
  if (player.phase == BT_AUDIO_SIGNAL && l2cap_ready(&player.signal)) {
    player.phase = BT_AUDIO_DISCOVER;
    if (!avdtp_command(1, NULL, 0)) fail(-5);
  } else if (player.phase == BT_AUDIO_MEDIA && l2cap_ready(&player.media)) {
    uint8_t endpoint = player.seid;
    player.phase = BT_AUDIO_START;
    if (!avdtp_command(7, &endpoint, 1)) fail(-5);
  } else if (player.phase == BT_AUDIO_STREAM)
    media_packet();
}
