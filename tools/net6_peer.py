#!/usr/bin/env python3
"""Packet fixtures for the ObfuscationOS socket-netdev peer.

Feed Ethernet frames into Peer.reply before the normal peer dispatch.
None means fall through. Otherwise send each returned frame in order.
No network access or privileges are needed for the self-test.
"""
from ipaddress import ip_address
from struct import pack, unpack_from


def checksum(data):
    padded = data + bytes(len(data) % 2)
    total = sum(unpack_from(f"!{len(padded) // 2}H", padded))
    while total >> 16:
        total = (total & 65535) + (total >> 16)
    return total ^ 65535


def ip(text):
    return ip_address(text).packed


def pseudo(src, dst, protocol, payload):
    trailer = (pack("!BBH", 0, protocol, len(payload)) if len(src) == 4
               else pack("!I3xB", len(payload), protocol))
    return src + dst + trailer + payload


def udp(src, dst, sport, dport, data):
    head = pack("!HHH", sport, dport, len(data) + 8)
    check = checksum(pseudo(src, dst, 17, head + b"\0\0" + data))
    return head + pack("!H", check or 65535) + data


class Peer:
    def __init__(self, mac=bytes.fromhex("52550a000202"), gateway="10.0.2.2",
                 router="fe80::5055:aff:fe00:202", conflict=None):
        self.mac = mac
        self.gateway = ip(gateway)
        self.router = ip(router)
        self.conflict = ip(conflict) if conflict else None
        self.identifier = 0
        self.reports = set()

    def ethernet(self, dest, kind, data):
        return (dest + self.mac + pack("!H", kind) + data).ljust(60, b"\0")

    def ipv6(self, mac, destination, protocol, body, hops):
        if protocol == 58:
            check = checksum(pseudo(self.router, destination, 58, body))
            body = body[:2] + pack("!H", check) + body[4:]
        head = pack("!IHBB", 6 << 28, len(body), protocol, hops)
        return self.ethernet(mac, 0x86dd, head + self.router + destination + body)

    def ipv4(self, mac, dst, proto, payload, offset=0, more=False, ttl=64):
        flags = (8192 if more else 0) | (offset // 8)
        head = pack("!BBHHHBBH", 0x45, 0, len(payload)+20, self.identifier,
                    flags, ttl, proto, 0) + self.gateway + dst
        head = head[:10] + pack("!H", checksum(head)) + head[12:]
        return self.ethernet(mac, 0x800, head + payload)

    def advertisement(self, lifetime=600, malformed=False):
        data = pack("!BBHBBHII", 134, 0, 0, 64, 0, lifetime, 0, 0)
        data += bytes([1, 1]) + self.mac
        for subnet in (1, 2, 3):
            data += pack("!BBBBIII", 3, 4, 64, 192, lifetime, lifetime//2, 0)
            data += ip(f"2001:db8:{subnet}::")
        data += pack("!BBBBI", 24, 2, 64, 8, lifetime) + ip("2001:db8:5::")[:8]
        data += pack("!BBHI", 25, 2 if malformed else 3, 0, lifetime) + ip("2001:db8:5::53")
        return self.ipv6(bytes.fromhex("333300000001"), ip("ff02::1"), 58, data, 255)

    def mdns(self, v6=False):
        payload = bytes.fromhex("000000000001000000000000") + b"\x05astra\x05local\0\0\x01\0\x01"
        if v6:
            dst = ip("ff02::fb")
            body = udp(self.router, dst, 5353, 5353, payload)
            return self.ipv6(bytes.fromhex("3333000000fb"), dst, 17, body, 255)
        dst = ip("224.0.0.251")
        body = udp(self.gateway, dst, 5353, 5353, payload)
        return self.ipv4(bytes.fromhex("01005e0000fb"), dst, 17, body, ttl=255)

    def reply(self, frame):
        if not 42 <= len(frame) <= 1514:
            return None
        mac, packet = frame[6:12], frame[14:]
        kind = unpack_from("!H", frame, 12)[0]
        if kind == 0x806 and packet[14:18] == bytes(4) and packet[24:28] == self.conflict:
            claim = pack("!HHBBH", 1, 0x800, 6, 4, 1)
            claim += self.mac + self.conflict + bytes(6) + self.conflict
            return [self.ethernet(bytes([255])*6, kind, claim)]
        if kind == 0x86dd and len(packet) >= 48:
            src = packet[8:24]
            if packet[6] == 58 and packet[40] == 133:
                return [self.advertisement(malformed=True), self.advertisement()]
            if packet[6] == 0 and len(packet) >= 76 and packet[40] == 58 and packet[48] == 143:
                self.reports.add("MLDv2")
                return [self.mdns(True)]
            if packet[6] == 17 and unpack_from("!H", packet, 42)[0] == 46502:
                error = pack("!BBHI", 2, 0, 0, 1280) + packet[:1232]
                return [self.ipv6(mac, src, 58, error, 64)]
        if kind != 0x800:
            return None
        if packet[9] == 2 and len(packet) >= 40 and packet[24] == 34:
            self.reports.add("IGMPv3")
            return [self.mdns()]
        if packet[0] != 0x45 or packet[9] != 17 or unpack_from("!H", packet, 6)[0] & 0x3fff:
            return None
        src = packet[12:16]
        sport, port, length = unpack_from("!HHH", packet, 20)
        if not 8 <= length <= len(packet)-20:
            return None
        self.identifier = (self.identifier+1) & 65535
        if port == 46501:
            data = udp(self.gateway, src, port, sport, packet[28:20+length].ljust(1200, b"."))
            offsets = range(0, len(data), 552)
            return [self.ipv4(mac, src, 17, data[i:i+552], i, i+552 < len(data))
                    for i in reversed(offsets)]
        if port == 46502:
            error = pack("!BBHI", 3, 4, 0, 576) + packet[:min(548, 20+length)]
            error = error[:2] + pack("!H", checksum(error)) + error[4:]
            return [self.ipv4(mac, src, 1, error)]
        return None


if __name__ == "__main__":
    peer = Peer()
    ra = peer.advertisement()[14:]
    assert checksum(pseudo(ra[8:24], ra[24:40], 58, ra[40:])) == 0
    for v6 in (True, False):
        packet = peer.mdns(v6)[14:]
        start, offset = (8, 40) if v6 else (12, 20)
        assert checksum(pseudo(packet[start:(start+offset)//2], packet[(start+offset)//2:offset], 17, packet[offset:])) == 0
    for port in (46501, 46502):
        data = udp(peer.gateway, peer.gateway, 12345, port, b"test")
        frames = peer.reply(peer.ipv4(peer.mac, peer.gateway, 17, data))
        assert len(frames) == (3 if port == 46501 else 1)
        assert all(checksum(f[14:34]) == 0 for f in frames)
        if port == 46502:
            assert checksum(frames[0][34:]) == 0
    print("PASS net6 peer packet construction")
