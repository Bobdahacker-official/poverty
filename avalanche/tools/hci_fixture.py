"""USB-redir fixtures for composite Realtek and standalone MediaTek HCI."""

from collections import deque
from pathlib import Path
from struct import pack, unpack_from
from threading import Event


class HciFixture:
    START_INTERRUPT = 15
    STOP_INTERRUPT = 16
    INTERRUPT_STATUS = 17
    CONTROL = 100
    INTERRUPT = 103
    EVENT_ENDPOINT = 0x83
    EVENT_PACKET_BYTES = 16
    INTERFACE = 1
    REQUEST_TYPE = 0x21
    MODEL = "RTL8761BU"
    PEER = bytes.fromhex("665544332202")
    KEYBOARD = bytes.fromhex("775544332202")
    HANDLE = 0x20
    ROM_VERSION = 0
    FRAGMENT_BYTES = 252

    def _load_firmware(self):
        firmware_dir = Path(__file__).resolve().parents[1] / "vendor" / "rtl_bt"
        firmware = (firmware_dir / "rtl8761bu_fw.bin").read_bytes()
        config = (firmware_dir / "rtl8761bu_config.bin").read_bytes()
        assert firmware[:8] == b"Realtech" and firmware[-4:] == bytes.fromhex(
            "5104fd77"
        )
        count = unpack_from("<H", firmware, 12)[0]
        chips = unpack_from(f"<{count}H", firmware, 14)
        sizes = unpack_from(f"<{count}H", firmware, 14 + count * 2)
        starts = unpack_from(f"<{count}I", firmware, 14 + count * 4)
        index = chips.index(self.ROM_VERSION + 1)
        start, size = starts[index], sizes[index]
        assert size > 4 and start < start + size <= len(firmware) - 4
        self._patched_version = unpack_from("<H", firmware, 8)[0]
        self._expected_patch = (
            firmware[start : start + size - 4] + firmware[8:12] + config
        )

    def __init__(self):
        self._load_firmware()
        self._interrupts = None
        self._events = deque()
        self._fragment_index = 0
        self._received_patch = bytearray()
        self._initial_version_reads = 0
        self._rom_reads = 0
        self._final_version_reads = 0
        self._download_finished = False
        self._acl_in = None
        self._acl_data = deque()
        self._peer = self.PEER
        self._channels = {}
        self._configured = set()
        self._protocol = False
        self._mask = 0
        self.awaiting_passkey = False
        self.entered = Event()
        self.sent_shortcut = False
        self.inquiries = 0
        self.encrypted = False

    def _emit(self, send):
        if self._interrupts is not None:
            while self._events:
                event = self._events.popleft()
                for offset in range(0, len(event), self.EVENT_PACKET_BYTES):
                    packet = event[offset : offset + self.EVENT_PACKET_BYTES]
                    send(
                        self.INTERRUPT,
                        pack("<BBH", self.EVENT_ENDPOINT, 0, len(packet)) + packet,
                        self._interrupts,
                    )

        if self._acl_in is not None and self._acl_data:
            ident, size = self._acl_in
            self._acl_in = None
            data = self._acl_data.popleft()
            assert len(data) <= size
            send(101, pack("<BBHIH", 0x84, 0, len(data), 0, 0) + data, ident)

    def passkey_complete(self, send):
        if self.awaiting_passkey and self.entered.is_set():
            self.awaiting_passkey = False
            self._event(0x36, bytes(1) + self.KEYBOARD)
            self._event(6, pack("<BH", 0, self.HANDLE))
            self._emit(send)

    def _l2cap(self, cid, payload):
        self._acl_data.append(
            pack("<HHHH", self.HANDLE | 0x2000, len(payload) + 4, len(payload), cid)
            + payload
        )

    def _signal(self, code, ident, payload):
        self._l2cap(1, pack("<BBH", code, ident, len(payload)) + payload)

    def _acl_out(self, data):
        assert self.encrypted and self._peer == self.KEYBOARD
        handle, acl_size, length, cid = unpack_from("<HHHH", data)
        assert handle == self.HANDLE | 0x2000
        assert acl_size == len(data) - 4 and length == len(data) - 8
        self._event(0x13, pack("<BHH", 1, self.HANDLE, 1))
        payload = data[8:]
        if cid == 0x101:
            assert self._configured == {cid} and payload == bytes((0x70,))
            self._protocol = True
            self._l2cap(self._channels[cid], bytes(1))
            return
        assert cid == 1
        code, ident, size = unpack_from("<BBH", payload)
        assert ident and len(payload) == size + 4
        body = payload[4:]
        if code == 2:
            psm, host = unpack_from("<HH", body)
            assert host >= 0x40 and host not in self._channels.values()
            assert psm == (0x13 if self._protocol else 0x11)
            remote = 0x101 if psm == 0x11 else 0x102
            assert remote not in self._channels
            self._channels[remote] = host
            self._signal(3, ident, pack("<HHHH", remote, host, 0, 0))
            self._signal(4, remote & 255, pack("<HHBBH", host, 0, 1, 2, 48))
        elif code == 4:
            remote, flags, kind, width, mtu = unpack_from("<HHBBH", body)
            assert not flags and kind == 1 and width == 2 and mtu >= 48
            self._signal(5, ident, pack("<HHH", self._channels[remote], 0, 0))
        elif code == 5:
            remote, flags, result = unpack_from("<HHH", body)
            assert ident == remote & 255 and not flags and not result
            self._configured.add(remote)
            if remote == 0x102:
                assert self._protocol and not self.sent_shortcut
                host = self._channels[remote]
                # Left Ctrl + T followed by key up. Only the HID path can
                # generate the shortcut, without a QMP keyboard event.
                self._l2cap(host, bytes.fromhex("a1 01 01 00 17 00 00 00 00 00"))
                self._l2cap(host, bytes.fromhex("a1 01") + bytes(8))
                self.sent_shortcut = True
        elif code == 6:
            remote, host = unpack_from("<HH", body)
            assert remote == max(self._channels) and self._channels.pop(remote) == host
            self._signal(7, ident, body)
        else:
            raise AssertionError(f"Unexpected L2CAP signal {code}")

    def _complete(self, opcode, body=b"\x00"):
        self._events.append(pack("<BBBH", 0x0E, 3 + len(body), 1, opcode) + body)

    def _read_version(self, opcode, data):
        assert not data
        if self._download_finished:
            subversion = self._patched_version
            self._final_version_reads += 1
        else:
            assert not self._received_patch
            subversion = 0x8761
            self._initial_version_reads += 1
        self._complete(opcode, pack("<BBHBHH", 0, 10, 0x0B, 10, 0x005D, subversion))

    def _download_fragment(self, opcode, data):
        assert self._rom_reads == 1 and not self._download_finished
        assert 1 <= len(data) <= self.FRAGMENT_BYTES + 1
        index, fragment = data[0], data[1:]
        assert index & 0x7F == self._fragment_index
        assert bool(index & 0x80) == (len(fragment) < self.FRAGMENT_BYTES)
        offset = len(self._received_patch)
        assert fragment == self._expected_patch[offset : offset + len(fragment)]
        self._received_patch.extend(fragment)
        self._complete(opcode, bytes((0, index)))
        if index & 0x80:
            assert self._received_patch == self._expected_patch
            self._download_finished = True
        else:
            self._fragment_index = (
                1 if self._fragment_index == 0x7F else self._fragment_index + 1
            )

    def _status(self, opcode):
        self._events.append(pack("<BBBBH", 0x0F, 4, 0, 1, opcode))

    def _event(self, code, payload):
        self._events.append(bytes((code, len(payload))) + payload)

    def _command(self, data):
        opcode, length = unpack_from("<HB", data)
        parameters = data[3:]
        assert length == len(parameters)
        if opcode == 0x1001:  # Read Local Version Information
            self._read_version(opcode, parameters)
        elif opcode == 0xFC6D:  # Realtek Read ROM Version
            assert self._initial_version_reads == 1 and not parameters
            self._rom_reads += 1
            self._complete(opcode, bytes((0, self.ROM_VERSION)))
        elif opcode == 0xFC20:  # Realtek Download Firmware
            self._download_fragment(opcode, parameters)
        elif opcode in (0x0C03, 0x0C01, 0x0C45, 0x0402):
            # Reset, Set Event Mask, Write Inquiry Mode, Inquiry Cancel.
            lengths = {0x0C03: 0, 0x0C01: 8, 0x0C45: 1, 0x0402: 0}
            assert self._final_version_reads and length == lengths[opcode]
            if opcode == 0x0C01:
                self._mask = int.from_bytes(parameters, "little")
            self._complete(opcode)
        elif opcode == 0x0401:  # Inquiry
            assert self._final_version_reads and length == 5
            assert parameters[:3] == b"\x33\x8b\x9e"
            self.inquiries += 1
            self._status(opcode)
            # One ordinary Inquiry Result, split between USB interrupt packets.
            self._peer = self.PEER if self.inquiries == 1 else self.KEYBOARD
            cod = "040424" if self._peer == self.PEER else "c00500"
            result = self._peer + bytes.fromhex(f"01 0000 {cod} 3412")
            self._events.append(bytes((0x02, 1 + len(result), 1)) + result)
            self._events.append(b"\x01\x01\x00")
        elif opcode == 0x200B:
            assert length == 7 and parameters[0] == 0  # Passive LE scan
            self._complete(opcode)
        elif opcode == 0x200C:
            assert length == 2 and parameters[0] in (0, 1)
            self._complete(opcode)
            if parameters[0]:
                adv = bytes((5, 9)) + b"Leaf"
                report = bytes((2, 1, 0, 0)) + self.PEER
                self._event(0x3E, report + bytes((len(adv),)) + adv + pack("b", -46))
        elif opcode == 0x0C56:  # Simple Pairing mode
            assert parameters == bytes((1,))
            self._complete(opcode)
        elif opcode == 0x0405:  # Page using the scan's address and clock offset
            assert parameters[:6] == self._peer
            assert parameters[8:12] == bytes.fromhex("01003492")
            self._status(opcode)
            self._event(3, pack("<BH6sBB", 0, self.HANDLE, self._peer, 1, 0))
        elif opcode == 0x0411:
            assert parameters == pack("<H", self.HANDLE)
            self._status(opcode)
            self._event(0x31, self._peer)
        elif opcode == 0x042B:
            keyboard = self._peer == self.KEYBOARD
            assert parameters == self._peer + bytes((1, 0, 5 if keyboard else 4))
            self._complete(opcode, bytes(1) + self._peer)
            if keyboard:
                assert self._mask & (1 << (0x3B - 1))
                self.awaiting_passkey = True
                self._event(0x3B, self._peer + pack("<I", 4231))
            else:
                self._event(0x33, self.PEER + pack("<I", 123456))
        elif opcode == 0x042C:
            assert parameters == self.PEER
            self._complete(opcode, bytes(1) + self.PEER)
            self._event(6, pack("<BH", 0, self.HANDLE))
        elif opcode == 0x0413:
            assert parameters == pack("<HB", self.HANDLE, 1)
            self._status(opcode)
            self.encrypted = True
            self._event(8, pack("<BHB", 0, self.HANDLE, 1))
        elif opcode == 0x1005:
            assert self.encrypted and not parameters
            self._complete(opcode, pack("<BHBHH", 0, 1021, 0, 4, 0))
        elif opcode == 0x0406:
            assert parameters == pack("<HB", self.HANDLE, 0x13)
            self._status(opcode)
            self.encrypted = False
            self._event(5, pack("<BHB", 0, self.HANDLE, 0x16))
        else:
            raise AssertionError(f"Unexpected Bluetooth HCI command 0x{opcode:04x}")

    def handle(self, kind, ident, data, send):
        """Handle Bluetooth USB-redir messages. The Wi-Fi fixture owns the others."""
        if kind in (self.START_INTERRUPT, self.STOP_INTERRUPT):
            if data != bytes((self.EVENT_ENDPOINT,)):
                return False
            self._interrupts = ident if kind == self.START_INTERRUPT else None
            send(self.INTERRUPT_STATUS, bytes((0, self.EVENT_ENDPOINT)), ident)
        elif kind == 101 and data[0] in (4, 0x84):
            ep, status, size, stream, high = unpack_from("<BBHIH", data)
            assert self.encrypted and not (status or stream or high)
            if ep == 0x84:
                assert self._acl_in is None and size
                self._acl_in = (ident, size)
            else:
                assert len(data) == size + 10
                self._acl_out(data[10:])
                send(101, data[:10], ident)
        elif kind == 21 and self._acl_in and ident == self._acl_in[0]:
            self._acl_in = None
            send(101, pack("<BBHIH", 0x84, 1, 0, 0, 0), ident)
        elif kind == self.CONTROL:
            endpoint, request, request_type, status, value, index, size = unpack_from(
                "<4B3H", data
            )
            if request_type != self.REQUEST_TYPE or index != self.INTERFACE:
                return False
            assert endpoint == request == value == status == 0
            assert len(data) == 10 + size and size >= 3
            self._command(data[10:])
            send(self.CONTROL, data[:10], ident)
        else:
            return False
        self._emit(send)
        return True

    def check(self):
        """Assert that the driver uploaded the patch and queried its final version."""
        assert self._initial_version_reads == 1
        assert self._rom_reads == 1
        assert self._download_finished and self._received_patch == self._expected_patch
        assert self._final_version_reads >= 1


class MediaTekFixture(HciFixture):
    """Cold MT7922, including both patch sections and WMT protocol enable."""

    INTERFACE = 0
    REQUEST_TYPE = 0x20
    MODEL = "MT7922"

    def _load_firmware(self):
        path = Path(__file__).resolve().parents[1] / "vendor" / "mtk_bt"
        image = (path / "BT_RAM_CODE_MT7922_1_1_hdr.bin").read_bytes()
        self.sections = deque()
        for i in range(unpack_from("<I", image, 44)[0]):
            base = 96 + 64 * i
            start, length = unpack_from("<I8xI", image, base + 4)
            if length:
                self.sections.append(
                    (image[base + 12 : base + 64], image[start : start + length])
                )
        assert len(self.sections) == 2
        self.remaining = None
        self.reply = None
        self.reset_options = False
        self.chunks = 0

    def _read_version(self, opcode, data):
        assert self._download_finished and not data
        self._final_version_reads += 1
        self._complete(opcode, pack("<BBHBHH", 0, 11, 0x100, 11, 0x46, 0x7922))

    def wmt(self, data):
        assert self.reply is None
        opcode, length, direction, op, size, flag = unpack_from("<HBBBHB", data)
        assert opcode == 0xFC6F and direction == 1
        assert length == len(data) - 3 and size == len(data) - 7
        payload = data[8:]
        if op == 6:
            assert self.reset_options and flag == 0 and payload == bytes([1])
            self._download_finished = True
        elif flag == 0:
            assert op == 1 and self.remaining is None
            metadata, self.remaining = self.sections.popleft()
            assert payload == bytes(1) + metadata
            self.first = True
        else:
            assert op == 1 and self.remaining
            assert flag == (1 if self.first else 3 if len(self.remaining) <= 250 else 2)
            assert payload == self.remaining[:250]
            self.first = False
            self.remaining = self.remaining[250:] or None
            self.chunks += 1
        self.reply = bytes((0xE4, 5, 2, op, 1, 0, 0))

    def handle(self, kind, ident, data, send):
        if kind != self.CONTROL:
            return super().handle(kind, ident, data, send)
        ep, req, typ, status, value, index, size = unpack_from("<4B3H", data)
        address = (value << 16) | index
        result = b""
        if typ == 0xC0 and req == 0x63:
            assert size == 4
            result = pack("<I", {0x70010200: 0x7922, 0x80021004: 0}[address])
        elif typ == 0x20 and data[10:12] == b"\x6f\xfc":
            assert not (ep or req or value or index) and size == len(data) - 10
            self.wmt(data[10:])
        elif typ == 0xC0 and req == 1:
            assert self.reply and value == 48 and not index and size == 64
            result, self.reply = self.reply, None
        elif typ == 0x5E and req == 2:
            assert address == 0x74011890 and data[10:] == pack("<I", 0x10001)
            assert not self.sections and self.remaining is None and self.reply is None
            self.reset_options = True
        else:
            return super().handle(kind, ident, data, send)
        send(kind, data[:8] + pack("<H", len(result) if ep else size) + result, ident)
        return True

    def check(self):
        assert (
            self._download_finished and self._final_version_reads and self.chunks > 2000
        )
