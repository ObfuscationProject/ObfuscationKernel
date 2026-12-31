"""The other end of the driver domain's cable: an IPv6 host that sends echo requests.

QEMU's dgram network carries one Ethernet frame per UDP datagram. The peer learns the
guest's address from its duplicate address detection, then asks for echoes of every size
class and compares each reply with its request, byte by byte.
"""
from __future__ import annotations

import socket
import struct
import threading
import time

MAC = bytes.fromhex("525400000002")
ADDRESS = socket.inet_pton(socket.AF_INET6, "fe80::2")
WINDOW = 4
RESEND = 1.0
# Payloads for the shortest frame, odd lengths and a full 1514-byte frame.
SIZES = (0, 1, 7, 64, 333, 1000, 1451, 1452)


def checksum(source: bytes, target: bytes, message: bytes) -> int:
    data = source + target + struct.pack(">II", len(message), 58) + message + bytes(len(message) % 2)
    total = sum(struct.unpack(f">{len(data) // 2}H", data))
    while total >> 16:
        total = (total & 0xffff) + (total >> 16)
    return ~total & 0xffff


def packet(mac: bytes, target: bytes, message: bytes, source: bytes = ADDRESS, source_mac: bytes = MAC) -> bytes:
    """One Ethernet frame. The two checksum bytes of the ICMPv6 message are filled in here."""
    message = message[:2] + struct.pack(">H", checksum(source, target, message[:2] + b"\0\0" + message[4:])) + message[4:]
    header = struct.pack(">IHBB", 6 << 28, len(message), 58, 255)
    return mac + source_mac + b"\x86\xdd" + header + source + target + message


def payload(number: int) -> bytes:
    return bytes((number * 31 + i * 7) & 255 for i in range(SIZES[number % len(SIZES)]))


class EchoPeer(threading.Thread):
    def __init__(self, link: socket.socket):
        super().__init__(daemon=True)
        self.link = link
        self.link.settimeout(0.05)
        self.guest: tuple[bytes, bytes] | None = None
        self.verified: set[int] = set()
        self.wrong = 0
        self.pending: dict[int, float] = {}
        self.next = 0
        self.stopping = threading.Event()

    def stop(self) -> None:
        self.stopping.set()
        self.join()

    def run(self) -> None:
        where = None
        while not self.stopping.is_set():
            try:
                frame, where = self.link.recvfrom(2048)
                answer = self.receive(frame)
                if answer:
                    self.link.sendto(answer, where)
            except (TimeoutError, ConnectionError):
                pass
            if where and self.guest:
                self.request(where)

    def request(self, where: tuple[str, int]) -> None:
        now = time.monotonic()
        while len(self.pending) < WINDOW:
            self.pending[self.next] = 0
            self.next += 1
        for number, sent in self.pending.items():
            if now - sent >= RESEND:
                message = struct.pack(">BBHHH", 128, 0, 0, 0x4f4b, number & 0xffff) + payload(number)
                self.link.sendto(packet(*self.guest, message), where)
                self.pending[number] = now

    def receive(self, frame: bytes) -> bytes | None:
        """The answer to a frame, if it needs one."""
        if len(frame) < 62 or frame[12:14] != b"\x86\xdd" or frame[20] != 58:
            return None
        source, target = frame[22:38], frame[38:54]
        message = frame[54:54 + struct.unpack(">H", frame[18:20])[0]]
        if checksum(source, target, message):
            self.wrong += 1
        elif message[0] == 135 and not any(source):
            self.guest = (frame[6:12], message[8:24])
        elif message[0] == 135 and message[8:24] == ADDRESS:
            # Solicited, override, with the target's link address.
            return packet(frame[6:12], source, b"\x88\0\0\0\x60\0\0\0" + ADDRESS + b"\x02\x01" + MAC)
        elif message[0] == 129:
            number = struct.unpack(">H", message[6:8])[0]
            if message[4:6] != b"OK" or message[8:] != payload(number) or frame[:6] != MAC or target != ADDRESS:
                self.wrong += 1
            elif number in self.pending:
                del self.pending[number]
                self.verified.add(number)
        return None
