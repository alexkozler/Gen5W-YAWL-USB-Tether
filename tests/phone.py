#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-only
"""A pretend phone on the kernel's virtual USB port (vhci_hcd, USB/IP). It stays plugged in until it is stopped.

It checks every block that arrives, and passes the frames on to a TAP interface in its own network namespace.
Usage: phone.py ncm|ecm|rndis|apple|apple-ncm [vendor:product]
"""
import contextlib
import fcntl
import glob
import os
import select
import signal
import socket
import struct
import sys
import threading
import time

ADDRESS, CLIENT = "10.188.86.35", "10.188.86.115"
HOST_MAC, PHONE_MAC = bytes.fromhex("02aabbccdd01"), bytes.fromhex("02aabbccdd02")
VHCI = "/sys/devices/platform/vhci_hcd.0"
PACKET = 512
STALL, UNLINKED = -32, -104


def interface(number, alternate, endpoints, *kind):
    return bytes([9, 4, number, alternate, endpoints, *kind, 0])


def endpoint(address, kind, packet, interval=0):
    return struct.pack("<BBBBHB", 7, 5, address, kind, packet, interval)


BULK = endpoint(0x82, 2, PACKET) + endpoint(0x02, 2, PACKET)
UNION = bytes([5, 0x24, 6, 0, 1])
ETHERNET = bytes([13, 0x24, 0x0F, 1, 0, 0, 0, 0, 0xEA, 5, 0, 0, 0])


class Ecm:
    ids = 0x18D1, 0x4EEB
    interfaces = 2
    descriptors = (interface(0, 0, 1, 2, 6, 0) + UNION + ETHERNET + endpoint(0x81, 3, 16, 9) +
                   interface(1, 0, 0, 10, 0, 0) + interface(1, 1, 2, 10, 0, 0) + BULK)

    def control(self, kind, request, value, index, data):
        assert index == 0, "class request for the wrong interface"
        return b"" if (kind, request) == (0x21, 0x43) else None

    def wrap(self, frames):
        return frames.pop(0)

    def unwrap(self, block, zero_packet):
        assert len(block) % PACKET or zero_packet, "the end of the frame is not marked"
        return [block]


class Ncm(Ecm):
    ids = 0x18D1, 0x4EEC
    descriptors = (interface(0, 0, 1, 2, 13, 0) + UNION + ETHERNET + bytes([6, 0x24, 0x1A, 0, 1, 0x11]) +
                   endpoint(0x81, 3, 16, 9) +
                   interface(1, 0, 0, 10, 0, 1) + interface(1, 1, 2, 10, 0, 1) + BULK)
    sequence = 0

    def control(self, kind, request, value, index, data):
        if (kind, request) == (0xA1, 0x80):
            self.sequence = 0  # A new link.
            return struct.pack("<HHIHHHHIHHHH", 28, 1, 16384, 4, 0, 4, 0, 16384, 32, 2, 8, 0)
        if (kind, request) == (0x21, 0x86):
            assert struct.unpack("<I", data)[0] <= 16384
            return b""
        return super().control(kind, request, value, index, data)

    def wrap(self, frames):
        count = min(len(frames), 8)
        table = 12 + 8 + (count + 1) * 4
        entries, payload = b"", b""
        for frame in [frames.pop(0) for _ in range(count)]:
            payload += b"\0" * (-(table + len(payload)) % 4)
            entries += struct.pack("<HH", table + len(payload), len(frame))
            payload += frame
        header = struct.pack("<4sHHHH", b"NCMH", 12, 0, table + len(payload), 12)
        return header + struct.pack("<4sHH", b"NCM0", table - 12, 0) + entries + bytes(4) + payload

    def unwrap(self, block, zero_packet):
        magic, header, sequence, length, table = struct.unpack_from("<4sHHHH", block)
        assert (magic, header, length) == (b"NCMH", 12, len(block)) and length % PACKET, "NCM header"
        assert sequence == self.sequence, "NCM sequence"
        self.sequence = sequence + 1 & 0xFFFF
        magic, size, _, offset, frame, end = struct.unpack_from("<4sHHHHI", block, table)
        assert table % 8 == 0 and (magic, size, end) == (b"NCM0", 16, 0), "NCM table"
        assert (offset + 14) % 32 == 2 and offset + frame <= length, "NCM alignment"
        return [block[offset:offset + frame]]


class Rndis:
    ids = 0x18D1, 0x4EE4
    interfaces = 2
    descriptors = (interface(0, 0, 1, 0xE0, 1, 3) + UNION + endpoint(0x81, 3, 8, 9) +
                   interface(1, 0, 2, 10, 0, 0) + BULK)
    reply = b""

    def control(self, kind, request, value, index, data):
        if (kind, request) == (0xA1, 1):
            return self.reply
        message, size, number = struct.unpack_from("<III", data)
        assert (kind, request, size) == (0x21, 0, len(data)), "RNDIS command"
        body = b""
        if message == 2:
            body = struct.pack("<IIIIIIIII", 1, 0, 1, 0, 1, 16384, 0, 0, 0)
        elif message == 4:
            assert struct.unpack_from("<I", data, 12)[0] == 0x01010102
            body = struct.pack("<II", 6, 16) + HOST_MAC
        else:
            assert message == 5 and struct.unpack_from("<II", data, 12) == (0x0001010E, 4)
        self.reply = struct.pack("<IIII", message | 0x80000000, 16 + len(body), number, 0) + body
        return b""

    def wrap(self, frames):
        block = b""
        while frames and len(block) < 8192:
            frame = frames.pop(0)
            padding = -len(frame) % 8
            block += struct.pack("<IIII", 1, 44 + len(frame) + padding, 36, len(frame)) + bytes(28 + padding)
            block = block[:len(block) - padding] + frame + bytes(padding)
        return block

    def unwrap(self, block, zero_packet):
        kind, message, offset, length = struct.unpack_from("<IIII", block)
        assert kind == 1 and message == 44 + length and offset == 36, "RNDIS header"
        assert len(block) - message == (message % PACKET == 0), "RNDIS padding"
        return [block[44:message]]


class RoleSwitch(Exception):
    """The iPhone becomes the USB host, for wired CarPlay. For the head unit it is unplugged."""


class Apple:
    ids = 0x05AC, 0x12A8
    interfaces = 1
    descriptors = interface(0, 0, 0, 255, 253, 1) + interface(0, 1, 2, 255, 253, 1) + BULK

    def control(self, kind, request, value, index, data):
        if (kind, request, value) == (0x40, 0x51, 1):
            raise RoleSwitch
        assert index == 2, "Apple request for the wrong interface"
        return {(0xC0, 0): HOST_MAC, (0xC0, 0x45): b"\4"}.get((kind, request))

    def wrap(self, frames):
        return b"\0\0" + frames.pop(0)

    def unwrap(self, block, zero_packet):
        return [block]


class AppleNcm(Apple):
    def control(self, kind, request, value, index, data):
        return b"" if (kind, request) == (0x41, 4) else super().control(kind, request, value, index, data)

    def wrap(self, frames):
        entries, payload = b"", b""
        for frame in [frames.pop(0) for _ in range(min(len(frames), 20))]:
            entries += struct.pack("<HH", 108 + len(payload), len(frame))
            payload += frame
        # The length fields of an iPhone do not follow the standard.
        return struct.pack("<4sHHHH4sHH", b"NCMH", 12, 0, 0, 12, b"NCM0", 0, 0) + entries.ljust(88, b"\0") + payload


class Phone:
    def __init__(self, protocol):
        self.protocol = protocol
        self.waiting, self.frames = [], []
        self.usb, port = socket.socketpair()
        self.tap = os.open("/dev/net/tun", os.O_RDWR | os.O_NONBLOCK)
        fcntl.ioctl(self.tap, 0x400454CA, struct.pack("16sH22x", b"usb0", 0x1002))  # TUNSETIFF: TAP, no header.
        os.system(f"ip link set usb0 address {PHONE_MAC.hex(':')} up; ip addr add {ADDRESS}/24 dev usb0")
        with open(f"{VHCI}/attach", "w") as attach:
            attach.write(f"0 {port.fileno()} 1 3")  # High speed.
        port.close()
        threading.Thread(target=self.configure, daemon=True).start()
        threading.Thread(target=serve_dhcp, daemon=True).start()

    def configure(self):
        # The kernel's own tethering drivers are kept off with drivers_autoprobe=0. Then this has to be asked for too.
        while not (device := glob.glob(f"{VHCI}/usb*/*-1/idVendor")):
            time.sleep(0.01)
        with contextlib.suppress(OSError), open("/sys/bus/usb/drivers/usb/bind", "w") as bind:  # Unplugged meanwhile.
            bind.write(device[0].split("/")[-2])

    def descriptor(self, kind, index):
        if kind == 1:
            return struct.pack("<BBHBBBBHHHBBBB", 18, 1, 0x0200, 0, 0, 0, 64, *self.protocol.ids, 1, 0, 0, 0, 1)
        if kind == 2:
            body = self.protocol.descriptors
            return struct.pack("<BBHBBBBB", 9, 2, 9 + len(body), self.protocol.interfaces, 1, 0, 0xC0, 0) + body
        if kind == 3:
            text = b"\x09\x04" if index == 0 else HOST_MAC.hex().upper().encode("utf-16-le")
            return bytes([2 + len(text), 3]) + text
        return None

    def answer(self, sequence, status, data=b"", length=None):
        self.usb.sendall(struct.pack(">IIIIIiIIIi8x", 3, sequence, 0, 0, 0, status, len(data) if length is None else length,
                                     0, 0, 0) + data)

    def control(self, sequence, setup, data):
        kind, request, value, index, length = struct.unpack("<BBHHH", setup)
        if kind == 0x80 and request == 6:
            reply = self.descriptor(value >> 8, value & 0xFF)
        elif not kind & 0x60:
            reply = b""  # Set configuration, set interface.
        else:
            reply = self.protocol.control(kind, request, value, index, data)
        if reply is None:
            self.answer(sequence, STALL)
        elif kind & 0x80:
            self.answer(sequence, 0, reply[:length])
        else:
            self.answer(sequence, 0, length=len(data))

    def from_usb(self):
        header = self.usb.recv(48, socket.MSG_WAITALL)
        if len(header) < 48:
            sys.exit("The USB port has gone")
        command, sequence, _, incoming, number = struct.unpack_from(">IIIII", header)
        if command == 2:
            other = struct.unpack_from(">I", header, 20)[0]
            found = other in self.waiting
            if found:
                self.waiting.remove(other)
            self.usb.sendall(struct.pack(">IIIIIi24x", 4, sequence, 0, 0, 0, UNLINKED if found else 0))
            return
        flags, length = struct.unpack_from(">II", header, 20)
        data = b"" if incoming or not length else self.usb.recv(length, socket.MSG_WAITALL)
        if number == 0:
            self.control(sequence, header[40:48], data)
        elif not incoming:
            self.answer(sequence, 0, length=length)
            for frame in self.protocol.unwrap(data, bool(flags & 0x40)):
                os.write(self.tap, frame)
        elif number == 2:
            self.waiting.append(sequence)

    def run(self):
        with contextlib.suppress(RoleSwitch):
            self.serve()
        self.usb.close()
        signal.pause()

    def serve(self):
        while True:
            ready = select.select([self.usb, self.tap] if len(self.frames) < 64 else [self.usb], [], [])[0]
            if self.usb in ready:
                self.from_usb()
            if self.tap in ready:
                self.frames.append(os.read(self.tap, 2048))
            while self.waiting and self.frames:
                self.answer(self.waiting.pop(0), 0, self.protocol.wrap(self.frames))


def serve_dhcp():
    server = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    server.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
    server.setsockopt(socket.SOL_SOCKET, socket.SO_BINDTODEVICE, b"usb0")
    server.bind(("", 67))
    phone = socket.inet_aton(ADDRESS)
    while True:
        request = server.recv(1500)
        kind = request[request.index(b"\x35\x01", 240) + 2]
        if kind not in (1, 3):
            continue
        reply = (b"\2" + request[1:8] + bytes(8) + socket.inet_aton(CLIENT) + phone + request[24:236] +
                 b"\x63\x82\x53\x63" + bytes([53, 1, 2 if kind == 1 else 5, 54, 4]) + phone +
                 b"\x33\4\0\0\x0e\x10\1\4\xff\xff\xff\0\3\4" + phone + b"\6\4" + phone + b"\xff")
        server.sendto(reply, ("255.255.255.255", 68))


if __name__ == "__main__":
    chosen = {"ncm": Ncm, "ecm": Ecm, "rndis": Rndis, "apple": Apple, "apple-ncm": AppleNcm}[sys.argv[1]]()
    if sys.argv[2:]:
        chosen.ids = [int(number, 16) for number in sys.argv[2].split(":")]
    Phone(chosen).run()
