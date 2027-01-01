#!/usr/bin/env python3
"""Exercise the complete Wi-Fi path over QEMU xHCI and USB redirection."""

import hashlib
import os
import select
import socket
import struct
import subprocess
import sys
import tempfile
import traceback
import threading
import time
from pathlib import Path
from struct import pack, unpack_from

root = Path(__file__).resolve().parents[2]
# USB identities, boot ROM replies and firmware capabilities for each run.
boards = {
    "rndis": (0x13B1, 0x0026, 4320, 1, 0, False),
    "43236b": (0x0A5C, 0xBD17, 43236, 3, 1, False),
    "43143": (0x0A5C, 0xBD1E, 43143, 0, 1, False),
    "43242a": (0x043E, 0x3101, 43242, 1, 1, True),
    "43569": (0x0A5C, 0xBD27, 43569, 0, 2, False),
    "4373": (0x04B4, 0xBD29, 0x4373, 2, 2, True),
}
if __name__ == "__main__" and len(sys.argv) == 1:
    for model in boards:
        subprocess.run([sys.executable, __file__, model], check=True)
    sys.exit(0)

# The desktop test imports this fixture for the composite device.
model = sys.argv[1] if __name__ == "__main__" else "4373"
vendor_id, product_id, chip, rev, scan_version, protected = boards[model]
fw = (
    b""
    if model == "rndis"
    else (root / f"avalanche/vendor/brcmfmac/brcmfmac{model}.bin").read_bytes()
)
key = b"fixture-password"
rsn = bytes.fromhex("30140100000fac040100000fac040100000fac020000")
device_class = (255, 0, 0)
hci = None
interfaces = [(0, 255, 2, 255)]
endpoints = [(0, 0, 64, 0, 0), (16, 0, 64, 0, 0), (2, 2, 512, 0, 0), (17, 2, 512, 0, 0)]
wlan = bytes(
    (9, 4, 0, 0, 2, 255, 2, 255, 0, 7, 5, 129, 2, 0, 2, 0, 7, 5, 2, 2, 0, 2, 0)
)
bt = b""
mac = bytes.fromhex("021020304050")
ap = bytes.fromhex("021122334455")
ssid = b"Avalanche-QEMU"


rndis = None
if model == "rndis":
    from rndis_fixture import RndisFixture

    rndis = RndisFixture(mac, ap, ssid)
    device_class = (2, 0, 0)
    interfaces, endpoints, wlan = rndis.interfaces, rndis.endpoints, rndis.descriptor
if model == "4373":
    # Synthetic combo exercises two functions on a single USB slot.
    from hci_fixture import HciFixture

    hci = HciFixture()
    device_class = (0xEF, 2, 1)
    interfaces.append((1, 0xE0, 1, 1))
    endpoints.extend(((19, 3, 16, 4, 1), (20, 2, 512, 0, 1), (4, 2, 512, 0, 1)))
    bt = bytes(
        (
            9,
            4,
            1,
            0,
            3,
            0xE0,
            1,
            1,
            0,
            7,
            5,
            131,
            3,
            16,
            0,
            4,
            7,
            5,
            132,
            2,
            0,
            2,
            0,
            7,
            5,
            4,
            2,
            0,
            2,
            0,
        )
    )
if hci and "--mediatek" in sys.argv:
    from hci_fixture import MediaTekFixture

    hci = MediaTekFixture()
    device_class = (0xE0, 1, 1)
    vendor_id, product_id = 0x0E8D, 0x0616
    interfaces = [(0, *device_class)]
    endpoints = [
        (ep, t, size, interval, 0)
        for ep, t, size, interval, owner in endpoints
        if owner == 1 or t == 0
    ]
    bt = bt[:2] + bytes([0]) + bt[3:]
    wlan = b""

dev = pack(
    "<BBHBBBBHHHBBBB",
    18,
    1,
    512,
    *device_class,
    64,
    vendor_id,
    product_id,
    256,
    0,
    0,
    0,
    1,
)
cfg = (
    pack("<BBH5B", 9, 2, 9 + len(wlan) + len(bt), len(interfaces), 1, 0, 128, 50)
    + wlan
    + bt
)
download = bytearray()
log = []
errors = []
running = False
response = None
pending = None
queued = []
device_enabled = threading.Event()


def event(kind, status, data=b"", flags=0):
    message = pack(
        "!HH5I6s16sBB", 2, flags, kind, status, 0, 0, len(data), ap, b"wlan0", 0, 0
    )
    vendor = pack(
        "!HHB3sH", 0x8001, 10 + len(message) + len(data), 0, b"\x00\x10\x18", 1
    )
    queued.append(mac + ap + b"\x88\x6c" + vendor + message + data)


def scan(request):
    version, action, token = unpack_from("<IHH", request)
    assert version == scan_version and action == 1
    assert len(request) == (80 if version == 2 else 72)
    if version == 2:
        assert unpack_from("<HH", request, 8) == (2, 72)
    if model == "43242a":
        assert request[8:44] == pack("<I32s", len(ssid), ssid)
    bss = bytearray(128)
    if protected:
        struct.pack_into("<H2xI", bss, 116, 128, len(rsn))
        bss += rsn
    caps = 0x11 if protected else 1
    struct.pack_into("<2I6s2HB", bss, 0, 109, len(bss), ap, 100, caps, len(ssid))
    bss[19 : 19 + len(ssid)] = ssid
    struct.pack_into("<Hh", bss, 76, 0, -55)
    bss[88] = 6
    event(69, 8, pack("<IIHH", 12 + len(bss), 109, token, 1) + bss)
    event(69, 0, pack("<IIHH", 12, 109, token, 0))


def dhcp(request):
    options = request[240:]
    mode = options.find(b"\x35\x01")
    assert mode != -1
    typ = options[mode + 2]
    assert typ in (1, 3)
    log.append(("dhcp", typ))
    data = bytearray(240)
    data[:4] = bytes((2, 1, 6, 0))
    data[4:8] = request[4:8]
    data[16:20] = bytes((192, 168, 17, 7))
    data[28:34] = mac
    data[236:240] = bytes.fromhex("63825363")
    data += bytes(
        (
            53,
            1,
            2 if typ == 1 else 5,
            54,
            4,
            192,
            168,
            17,
            1,
            1,
            4,
            255,
            255,
            255,
            0,
            3,
            4,
            192,
            168,
            17,
            1,
            6,
            4,
            192,
            168,
            17,
            1,
            51,
            4,
            0,
            0,
            1,
            44,
            255,
        )
    )
    udp = pack("!4H", 67, 68, 8 + len(data), 0)
    header = bytearray(
        pack(
            "!BBHHHBBH4s4s",
            0x45,
            0,
            20 + len(udp) + len(data),
            0,
            0,
            64,
            17,
            0,
            bytes((192, 168, 17, 1)),
            b"\xff" * 4,
        )
    )
    struct.pack_into("!H", header, 10, checksum(header))
    queued.append(mac + ap + b"\x08\0" + header + udp + data)


def checksum(packet):
    words = unpack_from(f"!{len(packet) // 2}H", packet)
    total = sum(words)
    while total >> 16:
        total = (total & 65535) + (total >> 16)
    return ~total & 65535


def ethernet(packet):
    """Respond to DHCP, resolve one LAN peer, and echo the guest's ICMP payload."""
    assert packet[6:12] == mac
    ethertype = packet[12:14]
    payload = packet[14:]
    peer_ip, guest_ip = socket.inet_aton("192.168.17.9"), socket.inet_aton(
        "192.168.17.7"
    )
    header = mac + ap + ethertype
    if ethertype == bytes.fromhex("0806"):
        if payload[6:8] == pack("!H", 1) and payload[24:28] == peer_ip:
            assert payload[8:18] == mac + guest_ip
            queued.append(
                header + payload[:6] + pack("!H", 2) + ap + peer_ip + mac + guest_ip
            )
    elif ethertype == bytes.fromhex("0800"):
        assert payload[0] == 0x45 and checksum(payload[:20]) == 0
        if payload[9] == 17 and payload[20:24] == pack("!HH", 68, 67):
            dhcp(payload[28:])
        elif payload[9] == 1:
            assert packet[:6] == ap and payload[12:20] == guest_ip + peer_ip
            icmp = payload[20 : unpack_from("!H", payload, 2)[0]]
            assert icmp[0] == 8 and checksum(icmp) == 0
            icmp[:4] = bytes(4)
            struct.pack_into("!H", icmp, 2, checksum(icmp))
            # Swapping IPv4 addresses preserves the header checksum.
            queued.append(header + payload[:12] + peer_ip + guest_ip + icmp)


def serve(conn):
    global running, response, pending

    def receive(size):
        result = bytearray()
        while len(result) < size:
            data = conn.recv(size - len(result))
            if not data:
                raise EOFError
            result += data
        return result

    def send(kind, payload, ident=0):
        conn.sendall(
            pack("<IIQ" if kind else "<III", kind, len(payload), ident) + payload
        )

    def descriptors():
        types, sizes = bytearray([255] * 32), [0] * 32
        intervals, owners = bytearray(32), bytearray(32)
        for ep, typ, size, interval, owner in endpoints:
            types[ep], sizes[ep] = typ, size
            intervals[ep], owners[ep] = interval, owner
        send(5, types + intervals + owners + pack("<32H", *sizes))
        fields = b"".join(pack("32s", bytes(col)) for col in zip(*interfaces))
        send(4, pack("<I", len(interfaces)) + fields)

    pmk_installed = False
    recovery = model == "43236b"
    errors_to_inject = [4, None] if recovery else []  # STALL followed by timeout.
    unanswered_control = {}
    reconnect = False
    try:
        kind, size, _ = unpack_from("<III", receive(12))
        assert kind == 0
        receive(size)
        send(0, pack("<64sI", b"Avalanche Wi-Fi fixture", 0x72))
        assert device_enabled.wait(40), "Guest did not reach rescue shell"
        descriptors()
        send(1, pack("<4B3H", 2, *device_class, vendor_id, product_id, 256))
        while True:
            if hci and hci.awaiting_passkey:
                hci.passkey_complete(send)
                if not select.select([conn], [], [], 0.05)[0]:
                    continue
            kind, size, ident = unpack_from("<IIQ", receive(16))
            data = receive(size)
            if hci and hci.handle(kind, ident, data, send):
                continue
            if kind in (6, 7):
                descriptors()
                send(8, bytes((0, data[0] if data else 1)), ident)
            elif kind == 100:
                ep, req, typ, _, value, index, n = unpack_from("<4B3H", data)
                status = 0
                result = b""
                log.append((typ, req, value, n))
                if typ == 0x80 and req == 6:
                    result = {
                        0x100: (
                            dev[:10] + pack("<H", 0x0BDC) + dev[12:]
                            if recovery and running
                            else dev
                        ),
                        0x200: cfg,
                        0x600: bytes((10, 6, 0, 2, *device_class, 64, 1, 0)),
                    }.get(value, b"")
                elif typ == 0xC1:
                    if req == 5:
                        if errors_to_inject:
                            status = errors_to_inject.pop(0)
                            if status is not None:
                                send(
                                    100,
                                    pack(
                                        "<4B3H", ep, req, typ, status, value, index, 0
                                    ),
                                    ident,
                                )
                            else:
                                unanswered_control[ident] = (ep, req, typ, value, index)
                            continue
                        result = pack(
                            "<6I", 0xA123 if running else chip, rev, 0, 0, 0, 0
                        )
                    elif req == 3:
                        download.clear()
                        result = bytes(8)
                    elif req == 0:
                        result = pack(
                            "<II", 4 if len(download) == len(fw) else 1, len(download)
                        )
                    elif req == 2:
                        assert download == fw
                        running = True
                        reconnect = recovery
                        result = bytes(8)
                    elif req == 8:
                        assert running
                        if model == "43569":
                            status = 4  # USB STALL on optional RESETCFG
                        else:
                            result = bytes(24)
                    else:
                        assert False, req
                elif rndis and typ == 0x21:
                    assert req == 0 and index == 0 and response is None
                    response = rndis.command(data[10:])
                elif typ == 0x21:
                    assert index == 0
                    cmd, length, flags, _ = unpack_from("<4I", data, 10)
                    name = data[26:].split(b"\0", 1)[0] if cmd in (262, 263) else b""
                    log.append((cmd, name))
                    body = b""
                    if cmd == 98:
                        body = bytearray(48)
                        struct.pack_into("<I", body, 12, rev)
                        struct.pack_into("<I", body, 44, chip)
                    elif cmd == 262:
                        if name == b"cur_etheraddr":
                            body = mac
                        elif name == b"scan_ver":
                            body = pack("<I", scan_version)
                        elif name == b"event_msgs":
                            body = bytes(16 if model == "43236b" else 25)
                        else:
                            raise AssertionError(name)
                    elif cmd == 268:
                        assert protected and length == 132
                        pmk_installed = any(data[26:])
                        if pmk_installed:
                            expected = hashlib.pbkdf2_hmac("sha1", key, ssid, 4096, 32)
                            assert data[26:] == pack("<HH128s", 32, 0, expected)
                    elif cmd == 263 and name == b"escan":
                        scan(data[27 + len(name) :])
                    elif cmd == 263 and name == b"join":
                        request = data[27 + len(name) :]
                        assert unpack_from("<I", request)[0] == len(ssid)
                        assert (
                            request[4 : 4 + len(ssid)] == ssid and request[56:62] == ap
                        )
                        event(16, 0, flags=1)
                        event(0, 0)
                        assert pmk_installed == protected
                        if protected:
                            event(46, 6)
                    elif cmd == 52:
                        event(16, 0)
                    response = pack("<4I", cmd, len(body), flags, 0) + body
                elif typ == 0xA1:
                    assert response is not None
                    result, response = response, None
                if reconnect:
                    reconnect = False
                    send(2, b"")
                    time.sleep(0.15)
                    descriptors()
                    send(1, pack("<4B3H", 2, *device_class, vendor_id, 0x0BDC, 256))
                    continue
                result = result[:n]
                send(
                    100,
                    pack(
                        "<4B3H",
                        ep,
                        req,
                        typ,
                        status,
                        value,
                        index,
                        len(result) if ep & 128 else n,
                    )
                    + result,
                    ident,
                )
            elif kind == 101:
                ep, _, n, stream, high = unpack_from("<BBHIH", data)
                if ep & 128:
                    pending = (ident, ep, n)
                else:
                    assert len(data[10:]) == n
                    body = data[10:]
                    if rndis:
                        ethernet(rndis.unpack(body))
                    elif not running:
                        download.extend(body)
                    elif n:
                        assert body[:4] == bytes.fromhex("20000000")
                        ethernet(body[4:])
                    send(101, pack("<BBHIH", ep, 0, n, 0, 0), ident)
            elif kind == 21 and ident in unanswered_control:
                # Complete cancellation before QEMU reuses the TRB address.
                ep, req, typ, value, index = unanswered_control.pop(ident)
                send(100, pack("<4B3H", ep, req, typ, 1, value, index, 0), ident)
            elif kind not in (3, 21):
                raise AssertionError((kind, size))
            if pending and queued:
                dest, endpoint, max_size = pending
                payload = queued.pop(0)
                if rndis:
                    payload = rndis.pack(payload)
                else:
                    payload = bytes.fromhex("20000000") + payload
                assert len(payload) < max_size
                send(
                    101, pack("<BBHIH", endpoint, 0, len(payload), 0, 0) + payload, dest
                )
                pending = None
    except (EOFError, BrokenPipeError, ConnectionResetError):
        pass
    except Exception:
        errors.append(traceback.format_exc())


def main():
    with tempfile.TemporaryDirectory(prefix="av-wlan-") as tmp:
        path = Path(tmp)
        with socket.socket(socket.AF_UNIX) as listener:
            listener.bind(str(path / "usb"))
            listener.listen()
            listener.settimeout(15)
            cmd = [
                os.environ.get("QEMU", "qemu-system-x86_64"),
                "-machine",
                "pc",
                "-m",
                "256",
                "-display",
                "none",
                "-nic",
                "none",
                "-monitor",
                "none",
                "-serial",
                f"unix:{path}/serial,server=on,wait=off",
                "-boot",
                "d",
                "-cdrom",
                str(root / "avalanche/build/avalanche.iso"),
                "-no-reboot",
                "-device",
                "qemu-xhci,id=xhci",
                "-chardev",
                f"socket,id=redir,path={path}/usb",
                "-device",
                "usb-redir,chardev=redir,bus=xhci.0",
            ]
            if protected:
                (path / "fixturekey").write_bytes(key)
                subprocess.run(
                    [
                        sys.executable,
                        root / "avalanche/tools/mkdisk.py",
                        path / "av.img",
                        path / "fixturekey",
                    ],
                    check=True,
                    stdout=subprocess.DEVNULL,
                )
                cmd.extend(("-drive", f"file={path}/av.img,format=raw,if=ide"))
            for name, flag in (("QEMU_BIOS", "-bios"), ("QEMU_DATA", "-L")):
                if os.environ.get(name):
                    cmd.extend((flag, os.environ[name]))
            machine = subprocess.Popen(cmd, stderr=subprocess.PIPE)
            try:
                conn, _ = listener.accept()
                with conn, socket.socket(socket.AF_UNIX) as serial:
                    threading.Thread(target=serve, args=(conn,), daemon=True).start()
                    for _ in range(150):
                        if (path / "serial").exists():
                            break
                        time.sleep(0.1)
                    serial.connect(str(path / "serial"))
                    serial.settimeout(0.2)
                    output = bytearray()

                    def prompt():
                        end = time.monotonic() + 30
                        while time.monotonic() < end:
                            assert not errors, errors
                            assert machine.poll() is None
                            try:
                                output.extend(serial.recv(8192))
                            except TimeoutError:
                                continue
                            if b"avalanche> " in output:
                                i = output.index(b"avalanche> ") + len(b"avalanche> ")
                                result = bytes(output[:i])
                                del output[:i]
                                return result
                        raise AssertionError((bytes(output), log[-20:]))

                    def rescue(command):
                        serial.sendall(command + b"\r")
                        return prompt()

                    prompt()
                    device_enabled.set()
                    expected_model = b"WUSB54GSC" if rndis else model.upper().encode()
                    for _ in range(30):
                        result = rescue(b"wifi status")
                        if expected_model in result:
                            break
                        time.sleep(0.1)
                    assert expected_model in result, (result, log[-20:])
                    if hci:
                        hci.check()
                        print(
                            "PASS composite Bluetooth HCI and RTL8761BU firmware upload"
                        )
                    if model == "43236b":
                        stalled = rescue(b"wifi init")
                        assert b"operation failed" in stalled, stalled
                        timeout = rescue(b"wifi init")
                        assert b"operation failed" in timeout, timeout
                    result = rescue(b"wifi init")
                    assert b"Wi-Fi radio ready." in result, (result, log[-24:])
                    if model == "43236b":
                        print("PASS EP0 stall, timeout recovery and USB re-enumeration")
                    if rndis:
                        assert rndis.started and rndis.awake
                        print("PASS WUSB54GSC xHCI class control and radio wake")
                    else:
                        assert (
                            running
                            and download == fw
                            and (262, b"cur_etheraddr") in log
                        )
                        print(
                            f"PASS {model} xHCI hot-plug, full TRX download and short BCDC responses"
                        )
                    scan_cmd = b"wifi scan" + (
                        b" " + ssid if model == "43242a" else b""
                    )
                    assert b"Wi-Fi scan started." in rescue(scan_cmd)
                    for _ in range(70 if rndis else 20):
                        result = rescue(b"wifi list")
                        if ssid in result:
                            break
                        time.sleep(0.1)
                    assert ssid in result, (result, log[-20:])
                    if rndis:
                        assert (
                            b"25  " in result and b"channel 6  -52 dBm  open" in result
                        )
                    join = b"wifi join 1" + (b" /fixturekey" if protected else b"")
                    result = rescue(join)
                    assert b"Wi-Fi association started." in result, (result, log[-12:])
                    for _ in range(30):
                        result = rescue(b"netdiag")
                        if b"IPv4 192.168.17.7 " in result:
                            break
                        time.sleep(0.2)
                    assert (
                        b"IPv4 192.168.17.7 " in result and expected_model in result
                    ), result
                    reply = rescue(b"ping 192.168.17.9")
                    assert b"Reply in " in reply, reply
                    if model == "43242a":
                        result = rescue(b"wifi save")
                        assert b"Wi-Fi profile saved." in result, result
                    assert b"Wi-Fi disconnected." in rescue(b"wifi disconnect")
                    assert b"IPv4 0.0.0.0 " in rescue(b"netdiag")
                    if model == "43242a":
                        start = len(log)
                        result = rescue(b"wifi reconnect")
                        assert b"Autojoin enabled" in result, result
                        for _ in range(30):
                            result = rescue(b"netdiag")
                            if b"IPv4 192.168.17.7 " in result:
                                break
                            time.sleep(0.2)
                        assert b"IPv4 192.168.17.7 " in result, (result, log[-20:])
                        for item in (
                            (263, b"escan"),
                            (268, b""),
                            (263, b"join"),
                            ("dhcp", 1),
                            ("dhcp", 3),
                        ):
                            start = log.index(item, start) + 1
                        assert b"Reply in " in rescue(b"ping 192.168.17.9")
                        assert b"Wi-Fi profile removed." in rescue(b"wifi forget")
                        assert b"Wi-Fi disconnected." in rescue(b"wifi disconnect")
                        print(
                            "PASS saved directed WPA2 profile, reconnect and fresh DHCP"
                        )
                    protocol = "RNDIS" if rndis else f"escan v{scan_version}"
                    print(
                        f"PASS {protocol}, {'WPA2' if protected else 'open'} "
                        "association, DHCP, ARP, ICMP echo and disconnect"
                    )
            finally:
                machine.terminate()
                try:
                    _, stderr = machine.communicate(timeout=10)
                except subprocess.TimeoutExpired:
                    machine.kill()
                    _, stderr = machine.communicate()
                if machine.returncode not in (0, -15):
                    raise AssertionError(stderr.decode(errors="replace"))


if __name__ == "__main__":
    main()
