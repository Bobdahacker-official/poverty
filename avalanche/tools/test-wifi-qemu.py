#!/usr/bin/env python3
"""Exercise the complete Wi-Fi path over QEMU xHCI and USB redirection."""

import os
import socket
import struct
import subprocess
import tempfile
import threading
import time
from pathlib import Path
from struct import pack, unpack_from

root = Path(__file__).resolve().parents[2]
fw = (root / "avalanche/vendor/brcmfmac/brcmfmac43236b.bin").read_bytes()
dev = pack("<BBHBBBBHHHBBBB", 18, 1, 512, 255, 0, 0, 64, 0xA5C, 0xBD17, 256, 0, 0, 0, 1)
cfg = bytes(
    (
        9,
        2,
        32,
        0,
        1,
        1,
        0,
        128,
        50,
        9,
        4,
        0,
        0,
        2,
        255,
        2,
        255,
        0,
        7,
        5,
        129,
        2,
        0,
        2,
        0,
        7,
        5,
        2,
        2,
        0,
        2,
        0,
    )
)
download = bytearray()
log = []
errors = []
running = False
response = None
pending = None
queued = []
device_enabled = threading.Event()
mac = bytes.fromhex("021020304050")
ap = bytes.fromhex("021122334455")
ssid = b"Avalanche-QEMU"


def event(kind, status, data=b"", flags=0):
    message = pack(
        "!HH5I6s16sBB", 2, flags, kind, status, 0, 0, len(data), ap, b"wlan0", 0, 0
    )
    vendor = pack(
        "!HHB3sH", 0x8001, 10 + len(message) + len(data), 0, b"\x00\x10\x18", 1
    )
    queued.append(b"\x20\0\0\0" + mac + ap + b"\x88\x6c" + vendor + message + data)


def scan(request):
    version, action, token = unpack_from("<IHH", request)
    assert version == 1 and action == 1
    bss = bytearray(128)
    struct.pack_into("<2I6s2HB", bss, 0, 109, len(bss), ap, 100, 1, len(ssid))
    bss[19 : 19 + len(ssid)] = ssid
    struct.pack_into("<Hh", bss, 76, 0, -55)
    bss[88] = 6
    event(69, 8, pack("<IIHH", 140, 109, token, 1) + bss)
    event(69, 0, pack("<IIHH", 12, 109, token, 0))


def dhcp(request):
    options = request[240:]
    mode = options.find(b"\x35\x01")
    assert mode != -1
    typ = options[mode + 2]
    assert typ in (1, 3)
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
    total = sum(unpack_from("!10H", header))
    while total >> 16:
        total = (total & 65535) + (total >> 16)
    struct.pack_into("!H", header, 10, (~total) & 65535)
    queued.append(b"\x20\0\0\0" + mac + ap + b"\x08\0" + header + udp + data)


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
        for ep, typ, size in ((0, 0, 64), (16, 0, 64), (2, 2, 512), (17, 2, 512)):
            types[ep], sizes[ep] = typ, size
        send(5, types + bytes(64) + pack("<32H", *sizes))
        send(
            4,
            pack("<I", 1)
            + bytes(32)
            + b"\xff"
            + bytes(31)
            + b"\x02"
            + bytes(31)
            + b"\xff"
            + bytes(31),
        )

    try:
        kind, size, _ = unpack_from("<III", receive(12))
        assert kind == 0
        receive(size)
        send(0, pack("<64sI", b"Avalanche Wi-Fi fixture", 0x72))
        assert device_enabled.wait(40), "Guest did not reach rescue shell"
        descriptors()
        send(1, pack("<4B3H", 2, 255, 0, 0, 0xA5C, 0xBD17, 256))
        while True:
            kind, size, ident = unpack_from("<IIQ", receive(16))
            data = receive(size)
            if kind in (6, 7):
                descriptors()
                send(8, bytes((0, data[0] if data else 1)), ident)
            elif kind == 100:
                ep, req, typ, _, value, index, n = unpack_from("<4B3H", data)
                result = b""
                log.append((typ, req, value, n))
                if typ == 0x80 and req == 6:
                    result = {
                        0x100: dev,
                        0x200: cfg,
                        0x600: bytes((10, 6, 0, 2, 255, 0, 0, 64, 1, 0)),
                    }.get(value, b"")
                elif typ == 0xC1:
                    if req == 5:
                        result = pack(
                            "<6I", 0xA123 if running else 43236, 3, 0, 0, 0, 0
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
                        result = bytes(8)
                    elif req == 8:
                        assert running
                        result = bytes(24)
                    else:
                        assert False, req
                elif typ == 0x21:
                    cmd, length, flags, _ = unpack_from("<4I", data, 10)
                    name = data[26:].split(b"\0", 1)[0]
                    log.append((cmd, name))
                    body = b""
                    if cmd == 98:
                        body = bytearray(48)
                        struct.pack_into("<I", body, 12, 3)
                        struct.pack_into("<I", body, 44, 43236)
                    elif cmd == 262:
                        body = (
                            bytes.fromhex("021020304050")
                            if name == b"cur_etheraddr"
                            else bytes(length)
                        )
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
                    elif cmd == 52:
                        event(16, 0)
                    response = pack("<4I", cmd, len(body), flags, 0) + body
                elif typ == 0xA1:
                    assert response is not None
                    result, response = response, None
                result = result[:n]
                send(
                    100,
                    pack(
                        "<4B3H",
                        ep,
                        req,
                        typ,
                        0,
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
                    if not running:
                        download.extend(body)
                    elif n > 278 and body[16:18] == b"\x08\0" and body[27] == 17:
                        dhcp(body[46:])
                    send(101, pack("<BBHIH", ep, 0, n, 0, 0), ident)
            elif kind not in (3, 21):
                raise AssertionError((kind, size))
            if pending and queued:
                dest, endpoint, max_size = pending
                payload = queued.pop(0)
                assert len(payload) < max_size
                send(
                    101, pack("<BBHIH", endpoint, 0, len(payload), 0, 0) + payload, dest
                )
                pending = None
    except (EOFError, BrokenPipeError, ConnectionResetError):
        pass
    except Exception as error:
        errors.append(error)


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
                    for _ in range(30):
                        result = rescue(b"wifi status")
                        if b"Broadcom BCM43236B" in result:
                            break
                        time.sleep(0.1)
                    assert b"Broadcom BCM43236B" in result, (result, log[-20:])
                    result = rescue(b"wifi init")
                    assert b"Broadcom Wi-Fi radio ready." in result, (result, log[-24:])
                    assert running and download == fw and (262, b"cur_etheraddr") in log
                    print(
                        "PASS xHCI hot-plug, full TRX download, and short BCDC responses"
                    )
                    assert b"Wi-Fi scan started." in rescue(b"wifi scan")
                    for _ in range(20):
                        result = rescue(b"wifi list")
                        if ssid in result:
                            break
                        time.sleep(0.1)
                    assert ssid in result, (result, log[-20:])
                    assert b"Wi-Fi association started." in rescue(b"wifi join 1")
                    for _ in range(30):
                        result = rescue(b"netdiag")
                        if b"IPv4 192.168.17.7 " in result:
                            break
                        time.sleep(0.2)
                    assert (
                        b"IPv4 192.168.17.7 " in result
                        and b"Broadcom USB Wi-Fi" in result
                    ), result
                    assert b"Wi-Fi disconnected." in rescue(b"wifi disconnect")
                    assert b"IPv4 0.0.0.0 " in rescue(b"netdiag")
                    print(
                        "PASS scan, association, Ethernet framing, DHCP and disconnect"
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
