"""USB RNDIS 1.0 and NDIS 5 WLAN peer for the xHCI integration test."""

from struct import pack, pack_into, unpack_from


class RndisFixture:
    interfaces = [(0, 2, 2, 255), (1, 10, 0, 0)]
    endpoints = [
        (0, 0, 64, 0, 0),
        (16, 0, 64, 0, 0),
        (19, 3, 8, 4, 0),
        (2, 2, 512, 0, 1),
        (17, 2, 512, 0, 1),
    ]
    descriptor = bytes.fromhex(
        "09 04 00 00 01 02 02 ff 00 05 24 06 00 01 07 05 83 03 08 00 04 "
        "09 04 01 00 02 0a 00 00 00 07 05 81 02 00 02 00 07 05 02 02 00 02 00"
    )

    def __init__(self, mac, ap, ssid):
        self.mac, self.ap, self.ssid = mac, ap, ssid
        self.started = self.awake = self.scanned = self.joined = False
        self.target = None
        self.settings = {}

    def query(self, oid):
        if oid == 0x10202:
            return pack("<I", 1)
        if oid == 0x1010101:
            return self.mac
        if oid == 0xD010101:
            return self.ap if self.joined else bytes(6)
        assert oid == 0xD010217 and self.scanned
        entry = bytearray(128)
        pack_into(
            "<I6s2xI32s", entry, 0, len(entry), self.ap, len(self.ssid), self.ssid
        )
        pack_into("<i", entry, 52, -52)
        pack_into("<I", entry, 72, 2437000)
        pack_into("<I", entry, 92, 1)
        pack_into("<I8xHH", entry, 112, 12, 100, 1)
        # Force an actual completion past the old 2048-byte EP0 limit.
        entries = [entry]
        for i in range(1, 25):
            other = entry.copy()
            other[9] = i
            entries.append(other)
        return pack("<I", len(entries)) + b"".join(entries)

    def set_value(self, oid, body):
        if oid == 0xD010102:
            assert len(body) == 36
            assert self.settings == {
                0x1010E: 9,
                0xD010108: 1,
                0xD010118: 0,
                0xD010119: 0,
                0xD01011B: 1,
            }
            if self.target:
                assert self.scanned and self.target == self.ap
                assert body == pack("<I32s", len(self.ssid), self.ssid)
                self.joined = True
            else:
                assert body[0] == 32
                self.awake = True
        elif oid == 0xD01011A:
            assert self.awake and body == pack("<I", 1)
            self.scanned = True
        elif oid == 0xD010101:
            self.target = body
        elif oid == 0xD010115:
            assert self.joined and not body
            self.joined = False
        else:
            self.settings[oid] = unpack_from("<I", body)[0]

    def command(self, packet):
        kind, size, tag = unpack_from("<III", packet)
        assert size == len(packet) and tag
        value = b""
        if kind == 2:
            assert unpack_from("<III", packet, 12) == (1, 0, 4096)
            value = pack("<9I", 1, 0, 1, 0, 1, 4096, 0, 0, 0)
            self.started = True
        else:
            assert self.started and kind in (4, 5)
            oid, length, offset, handle = unpack_from("<4I", packet, 12)
            assert not handle and length == size - 28 and (not length or offset == 20)
            if kind == 4:
                data = self.query(oid)
                value = pack("<II", len(data), 16) + data
            else:
                self.set_value(oid, packet[28:])
        return pack("<4I", kind | 0x80000000, 16 + len(value), tag, 0) + value

    def unpack(self, packet):
        kind, size, offset, length = unpack_from("<4I", packet)
        assert self.joined and kind == 1 and size == length + 44 and offset == 36
        assert len(packet) == size + (size % 512 == 0)
        return packet[44:size]

    def pack(self, frame):
        assert self.joined
        return pack("<4I28x", 1, 44 + len(frame), 36, len(frame)) + frame
