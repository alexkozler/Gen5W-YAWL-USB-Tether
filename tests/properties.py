# SPDX-License-Identifier: AGPL-3.0-only
"""Android's properties, as KitKat's init keeps them: a shared piece of memory to read, and a socket to set them."""
import ctypes
import mmap
import os
import socket
import struct
import threading

AREA = "/dev/__properties__"
SERVICE = "/dev/socket/property_service"
DATA, SIZE = 128, 128 * 1024
FUTEX = {"x86_64": 202, "i686": 240}[os.uname().machine]
lock = threading.Lock()
memory = None
places = {}  # Where each property is.


def build(names):
    data = bytearray(20)

    def add(content):
        data.extend(bytes(-len(data) % 4))
        data.extend(content)
        return len(data) - len(content)

    for name in names:
        part = 0
        for text in name.encode().split(b"."):
            link = part + 16  # The children.
            while at := struct.unpack_from("<I", data, link)[0]:
                other = bytes(data[at + 20:at + 20 + data[at]])
                if other == text:
                    break
                link = at + (8 if (len(text), text) < (len(other), other) else 12)
            else:
                at = add(struct.pack("<B19x", len(text)) + text + b"\0")
                struct.pack_into("<I", data, link, at)
            part = at
        places[name] = DATA + add(bytes(96) + name.encode() + b"\0")
        struct.pack_into("<I", data, part + 4, places[name] - DATA)
    return (struct.pack("<4I112x", len(data), 0, 0x504F5250, 0xFC6ED0AB) + data).ljust(SIZE, b"\0")


def changed(offset, value):
    word = ctypes.c_uint32.from_buffer(memory, offset)
    word.value = value
    ctypes.CDLL(None).syscall(FUTEX, ctypes.byref(word), 1, 0x7FFFFFFF, None, None, 0)


def put(name, value):
    with lock:
        at, text = places[name], value.encode()
        serial = struct.unpack_from("<I", memory, at)[0]
        struct.pack_into("<I", memory, at, serial | 1)
        memory[at + 4:at + 96] = text.ljust(92, b"\0")
        changed(at, len(text) << 24 | (serial + 2 & 0xFFFFFE))
        changed(4, struct.unpack_from("<I", memory, 4)[0] + 1)


def get(name):
    at = places[name]
    return memory[at + 4:at + 96].split(b"\0")[0].decode()


def serve(server):
    while True:
        client = server.accept()[0]
        with client:
            command, name, value = struct.unpack("<I32s92s", client.recv(128, socket.MSG_WAITALL))
            assert command == 1
            put(name.split(b"\0")[0].decode(), value.split(b"\0")[0].decode())


def start(values):
    global memory
    content = build(values)
    with open(AREA, "wb") as file:
        file.write(content)
    os.chmod(AREA, 0o444)
    with open(AREA, "r+b") as file:
        memory = mmap.mmap(file.fileno(), SIZE)
    os.makedirs(os.path.dirname(SERVICE), exist_ok=True)
    server = socket.socket(socket.AF_UNIX)
    server.bind(SERVICE)
    server.listen()
    threading.Thread(target=serve, args=(server,), daemon=True).start()
    for name, value in values.items():
        put(name, value)
