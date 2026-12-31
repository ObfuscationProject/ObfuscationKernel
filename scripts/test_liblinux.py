#!/usr/bin/env python3
"""Run the MIT block and network loops with model PCI/DMA/IRQ and the native supervisor. No VM."""
import argparse
import os
from pathlib import Path
import socket
import struct
import subprocess
import sys
import tempfile
import time

import domain_peer
import qemu_test

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import build_domain  # noqa: E402


def peer_checks():
    """A guest in miniature: address detection, neighbour discovery, good echoes and a spoiled one."""
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as near, socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as far:
        near.bind(("127.0.0.1", 0))
        far.bind(("127.0.0.1", 0))
        far.settimeout(5)
        far.connect(near.getsockname())
        peer = domain_peer.EchoPeer(near)
        mac, address = bytes.fromhex("525400123456"), socket.inet_pton(socket.AF_INET6, "fe80::1")

        def send(message, source=address):
            far.send(domain_peer.packet(domain_peer.MAC, domain_peer.ADDRESS, message, source, mac))

        peer.start()
        try:
            send(bytes([135]) + bytes(7) + address, bytes(16))
            requests = {}
            while len(requests) < 40:
                frame = far.recv(2048)
                message = frame[54:]
                assert frame[:12] == mac + domain_peer.MAC and frame[38:54] == address
                assert not domain_peer.checksum(frame[22:38], address, message)
                requests[message[6:8]] = len(frame)
                send(b"\x81" + message[1:])
            assert max(requests.values()) == 1514
            send(bytes([135]) + bytes(7) + domain_peer.ADDRESS)
            while (frame := far.recv(2048))[54] == 128:
                message = frame[54:]
            assert frame[54] == 136 and frame[-6:] == domain_peer.MAC
            assert len(peer.verified) >= 39 and not peer.wrong
            send(b"\x81" + message[1:] + b"x")
            deadline = time.monotonic() + 5
            while not peer.wrong and time.monotonic() < deadline:
                time.sleep(0.01)
            assert peer.wrong == 1
        finally:
            peer.stop()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cxx", default=os.environ.get("CXX", "g++"))
    parser.add_argument("--sanitize", action="store_true")
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[1]
    cc = os.environ.get("CC", "gcc")
    peer_checks()
    with tempfile.TemporaryDirectory(prefix="liblinux-") as tmp:
        out = Path(tmp)
        flags = ["-O2", "-Wall", "-Wextra", "-Werror", "-Wpedantic", "-Iinclude", "-Isrc", "-I", tmp]
        if args.sanitize:
            flags += ["-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-fno-sanitize-recover=all"]
        subprocess.run([sys.executable, "-B", "tools/build_domain.py", tmp, cc, "ld"], check=True, cwd=root)
        subprocess.run([cc, "-std=c11", "-DLL_HOST", *flags, "-c", "tests/fixtures/liblinux/block.c",
                        "-o", out / "model.o"], check=True, cwd=root)
        subprocess.run([cc, "-std=c11", "-DLL_HOST", *flags, "-c", "tests/fixtures/liblinux/net.c",
                        "-o", out / "net_model.o"], check=True, cwd=root)
        subprocess.run([cc, "-std=c11", "-DLL_HOST", *flags, "-c", "tests/fixtures/liblinux/pci.c",
                        "-o", out / "pci_model.o"], check=True, cwd=root)
        subprocess.run([args.cxx, "-std=c++23", *flags, "-pthread", "-no-pie", "-fno-exceptions",
                        "tests/host/liblinux_tests.cpp", "tests/host/liblinux_net_tests.cpp",
                        "tests/host/liblinux_pci_tests.cpp", "tests/host/liblinux_graphics_tests.cpp", out / "net_model.o", out / "pci_model.o",
                        "src/domain/image.cpp", "src/domain/boot.cpp", "src/memory/memory.cpp",
                        "src/memory/module_memory.cpp", "src/memory/slab.cpp", out / "model.o",
                        "-o", out / "model"], check=True, cwd=root)
        subprocess.run([out / "model"], check=True, cwd=root)
        disk = out / "scratch"
        qemu_test.create_virtual_disk(disk)
        command = qemu_test.qemu_command("x86_64", Path("unused"), Path("kernel"), "none", True, disk)
        qemu_test.domain_disk(command, disk)
        assert "virtio-blk-pci,disable-legacy=on,addr=0x6,drive=fixture" in command
        assert not any("fsdisk" in arg for arg in command)
        with disk.open("rb") as handle:
            assert handle.read(512) == bytes((i ^ 0xa5) & 255 for i in range(512))
        assert not qemu_test.domain_passed("x86_64", "OK_TEST_PASS\n")
        passed = ("OK_LIBLINUX admission=checked\nOK_LIBLINUX spin=retired\nOK_LIBLINUX guard=retired\n"
                  "OK_LIBLINUX dma_timeout=reset\nOK_LIBLINUX block=pass reads=2 irq=2 timer=1 stop=clean charged=0\n")
        assert not qemu_test.domain_passed("x86_64", passed)
        pci = ("OK_LIBLINUX pci=00:07.0 id=1234:11e8 dma=unprotected\nOK_LIBLINUX pci_end=timeout calls=10\n"
               "OK_LIBLINUX pci_spin=retired\nOK_LIBLINUX pci_end=fault calls=10\nOK_LIBLINUX pci_guard=retired\n"
               "OK_LIBLINUX pci_end=fault calls=21 text=\"failed: stopped during a transfer\"\n"
               "OK_LIBLINUX pci_dma=retired\n"
               "OK_LIBLINUX pci_end=stopped calls=39 text=\"line=2 transfers=3 messages=1\"\n"
               "OK_LIBLINUX pci=pass charged=0\n")
        network = ("OK_LIBLINUX net_end=timeout calls=12\nOK_LIBLINUX net_spin=retired\n"
                   "OK_LIBLINUX net_end=fault calls=12\nOK_LIBLINUX net_guard=retired\n"
                   "OK_LIBLINUX net=attached\n"
                   "OK_LIBLINUX net=live tx=1 irq=1 timer=1 echoes=128\n")
        live = network[network.index("OK_LIBLINUX net=attached"):]
        network = pci + network
        qemu_test.domain_network("x86_64", command, 9)
        assert any("virtio-net-pci,disable-legacy=on,addr=0x8,romfile=" in arg for arg in command)
        arm = qemu_test.qemu_command("aarch64", Path("unused"), Path("kernel"), "none", False, disk)
        qemu_test.domain_network("aarch64", arm, 9)
        assert "virtio-mmio.force-legacy=false" in arm and any("virtio-net-device," in arg for arg in arm)
        assert qemu_test.domain_passed("aarch64", network)
        assert not qemu_test.domain_passed("aarch64", network.replace("irq=1", "irq=0"))
        assert not qemu_test.domain_passed("aarch64", network.replace("net_end=fault", "net_end=timeout"))
        assert not qemu_test.domain_passed("aarch64", network + "OK_LIBLINUX net_end=device calls=90\n")
        # A package brings its own manifest, and the runner plugs in the card that it names.
        match = struct.pack("<8I", 0x10d28086, 0xffffffff, 0, 0, 0x10d38086, 0xffffffff, 0, 0)
        head = struct.pack("<16I", 0x58454c4c, 1, 4, 183, 4096, 12, 2, 65536, 1024, 0, 10000000, 4, 256, 1, 0, 0) + match
        package = out / "card.okdrv"
        package.write_bytes(head + b"\x7fELF image")
        assert build_domain.package(package.read_bytes()) == (b"\x7fELF image", head)
        card = qemu_test.domain_card(package)
        assert card == ("8086:10d3", "e1000e") and qemu_test.domain_card(None) is None
        qemu_test.domain_network("aarch64", arm, 9, card)
        assert arm[-3].startswith("e1000e,addr=0x8,romfile=,netdev=domain")
        live = "OK_LIBLINUX pci=00:08.0 id=8086:10d3 dma=unprotected\n" + live
        assert qemu_test.domain_passed("aarch64", pci + live, card)
        assert not qemu_test.domain_passed("aarch64", network, card)
        assert not qemu_test.domain_passed("aarch64", pci + live)
        gpu = ("1af4:1050", "virtio-gpu-pci")
        qemu_test.domain_network("aarch64", arm, 0, gpu)
        assert "virtio-gpu-pci,addr=0x8,romfile=" in arm and arm[-1].startswith("edu,")
        screen = ("OK_LIBLINUX pci=00:08.0 id=1af4:1050 dma=unprotected\nOK_LIBLINUX node=dri/renderD128\n"
                  "OK_LIBLINUX node=dri/card0\nOK_LIBLINUX graphics=attached\nOK_LIBLINUX screen=offered\n"
                  "OK_LIBLINUX graphics=live driver=virtio_gpu\n")
        assert qemu_test.domain_passed("aarch64", pci + screen, gpu)
        assert not qemu_test.domain_passed("aarch64", pci + screen.replace("live", "failed"), gpu)
        passed += network
        assert qemu_test.domain_passed("x86_64", passed)
        assert not qemu_test.domain_passed("x86_64", passed.replace("irq=2", "irq=1"))
        assert qemu_test.domain_passed("ppc", "OK_LIBLINUX refused=unsupported-architecture\n")


if __name__ == "__main__":
    main()
