"""USB-redir fixture for the RTL8761BU function of a composite device."""

from collections import deque
from pathlib import Path
from struct import pack, unpack_from


class HciFixture:
    START_INTERRUPT = 15
    STOP_INTERRUPT = 16
    INTERRUPT_STATUS = 17
    CONTROL = 100
    INTERRUPT = 103
    EVENT_ENDPOINT = 0x83
    EVENT_PACKET_BYTES = 16
    INTERFACE = 1
    PEER = bytes.fromhex("665544332202")
    HANDLE = 0x20
    ROM_VERSION = 0
    FRAGMENT_BYTES = 252

    def __init__(self):
        firmware_dir = Path(__file__).resolve().parents[1] / "vendor" / "rtl_bt"
        firmware = (firmware_dir / "rtl8761bu_fw.bin").read_bytes()
        config = (firmware_dir / "rtl8761bu_config.bin").read_bytes()
        assert firmware[:8] == b"Realtech" and firmware[-4:] == bytes.fromhex("5104fd77")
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
        self._interrupts = None
        self._events = deque()
        self._fragment_index = 0
        self._received_patch = bytearray()
        self._initial_version_reads = 0
        self._rom_reads = 0
        self._final_version_reads = 0
        self._download_finished = False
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
            self._complete(opcode)
        elif opcode == 0x0401:  # Inquiry
            assert self._final_version_reads and length == 5
            assert parameters[:3] == b"\x33\x8b\x9e"
            self.inquiries += 1
            self._status(opcode)
            # One ordinary Inquiry Result, split between USB interrupt packets.
            result = self.PEER + bytes.fromhex("01 0000 040424 3412")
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
            assert parameters[:6] == self.PEER
            assert parameters[8:12] == bytes.fromhex("01003492")
            self._status(opcode)
            self._event(3, pack("<BH6sBB", 0, self.HANDLE, self.PEER, 1, 0))
        elif opcode == 0x0411:
            assert parameters == pack("<H", self.HANDLE)
            self._status(opcode)
            self._event(0x31, self.PEER)
        elif opcode == 0x042B:
            assert parameters[:6] == self.PEER and parameters[6] == 1
            self._complete(opcode, bytes(1) + self.PEER)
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
        elif kind == 101 and data[0] == 0x84:
            # The ACL IN pipe stays pending while the Bluetooth link is idle.
            assert self.encrypted
        elif kind == self.CONTROL:
            endpoint, request, request_type, status, value, index, size = unpack_from(
                "<4B3H", data
            )
            if request_type != 0x21 or index != self.INTERFACE:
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
