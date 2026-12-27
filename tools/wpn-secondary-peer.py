#!/usr/bin/env python2
"""Loopback secondary fixture using the external WinPy key and cipher engine."""
from __future__ import print_function

import argparse
import socket
import struct
import sys
import threading

from array import array


def pack(fmt, *values):
    return struct.pack("<" + fmt, *values)


def exact(sock, size):
    chunks = []
    while size:
        part = sock.recv(size)
        if not part:
            raise EOFError("connection closed before complete record")
        chunks.append(part)
        size -= len(part)
    return "".join(chunks)


def octets(values):
    return array("B", values).tostring()


def serve_cache(listener, crypto, primary_port, unavailable_port, rounds):
    # The published WinPy release omitted the inverse table used by its encoder.
    crypto.FrontCodeReverseTable = [list(map(row.index, range(256))) for row in crypto.FCTable]
    # The cache list contains an out-of-scope address and two local candidates.
    def record(ip, port, slots):
        return ip + pack("HHBBH", 0, port, 0, slots, 0)

    records = (record("\xc0\0\x02\x01", primary_port, 12) +
               record("\x7f\0\0\x01", unavailable_port, 8) +
               record("\x7f\0\0\x01", primary_port, 4) + "\0" * 84)
    for _ in range(rounds):
        peer, _ = listener.accept()
        try:
            key = crypto.CreateCryptKeyID(crypto.CryptKeyType["NodeList"])
            encrypted = crypto.EncryptFrontCode(map(ord, records))
            assert octets(crypto.DecryptFrontCode(encrypted)) == records
            data = octets(key + encrypted)
            peer.sendall("\x38" + data[:37])
            peer.sendall(data[37:])
        finally:
            peer.close()


def session(sock, crypto, room_port, operations, desktop, transfers, sprint, published, alpha, drop):
    sock.settimeout(12)
    sock.sendall("\x31")
    block = map(ord, exact(sock, 16))
    assert crypto.GetCryptKeyType(block) == crypto.CryptKeyType["SecondaryClient"]
    key = crypto.CreateCryptKeyID(crypto.CryptKeyType["SecondaryServer"])
    keys = crypto.GetCryptKey(key)[::-1]  # Reverse the WinPy client directions.
    sock.sendall(octets(key[:6]))
    sock.sendall(octets(key[6:]))

    def frame(kind, payload):
        data = pack("HH", kind, len(payload)) + payload
        encoded = octets(crypto.EncryptMXTcp(map(ord, data), keys))
        sock.sendall(encoded[:2])
        sock.sendall(encoded[2:])

    def read(count):
        return octets(crypto.DecryptMXTcp(map(ord, exact(sock, count)), keys))

    def expect(kind, body):
        actual = packet()
        assert actual == (kind, body), repr((actual, kind, body))

    def packet():
        received, length = struct.unpack("<HH", read(4))
        return received, read(length)

    expect(0x03e9, "IronMX123\0" + pack("HH", 0 if desktop else 8, 16840 if sprint else 0))
    frame(0x03a1, "")
    frame(0x0460, pack("H", 41))
    expect(0x0384, "9000 (0 of 0 available)")
    expect(0x038d, "IronMX123_00041\0")
    if drop:
        return
    if operations:
        expect(0x1771, pack("IBBBB", 1, 0, 0, 0, 0) + "sample\0\0\0")
        identity = "\x7f\0\0\x01" + pack("H", 16699)
        content_hash = "0123456789abcdefghij"
        frame(0x177a, pack("I", 1) + identity + "\0" * 5 + "example\\sample.txt\0" +
              content_hash + pack("I", 42) + "\0" * 6 + "Peer123_00042\0Ready\0")
        if not desktop:
            frame(0x177a, pack("I", 1) + identity)
        expect(0x1b59, "WinMX 0100007F413B\0Peer123_00042\0")
        frame(0x1bbc, "WinMX 0100007F413B\0Peer123_00042\0example\\sample.txt\0" + content_hash +
              pack("IBBHII", 42, 11, 0x4d, 128, 44100, 12))
        frame(0x1bc6, "")
        if not desktop:
            expect(0x1b5a, "WinMX 0100007F413B\0Peer123_00042\0")
            expect(0x1775, pack("I", 1))
        expect(0x238d, "\0\0")
        frame(0x238e, pack("II", 2, 8) + ("FixtureRoom_0100007F%04X\0Loopback fixture\0" % room_port))
        frame(0x238e, pack("II", 1, 8) + "ExternalRoom_010200C0413B\0Synthetic external entry\0")
    if transfers and operations:
        request = "WinMX 0100007F413B\0Peer123_00042\0example\\sample.txt\0"
        expect(0x1f41, request + "\1")
        frame(0x1fcc, request + pack("HH", 3, 0))
        frame(0x1fc2, "IronMX123_00041\0" + request + "\x7f\0\0\x01" + pack("H", 16801))
        expect(0x1f4a, request)
        frame(0x1fb8, request + pack("HB", 8, 0))
        expect(0x1f68, request)
        frame(0x1fd6, "IronMX123_00041\0" + request + "\x7f\0\0\x01" + pack("H", 16802))
    if sprint and operations:
        network_hash = "AF463CDE83F49887E9E684961DA18213".decode("hex")
        expect(0x1772, pack("IHH", 12, 0, 0) + network_hash)
        expect(0x1775, pack("I", 12))
        share_hash, share_size = published
        expect(0x0fa1, "shared\\sample.dat\0" + share_hash.decode("hex") + pack("I", share_size))
        expect(0x0fa2, "shared\\sample.dat\0")
        expect(0x1389, "WinMX 0100007F413B\0Peer123_00042\0")
        frame(0x138a, "WinMX 0100007F413B\0Peer123_00042\0" + pack("HIH", 8, 17, 2) + "Ready\0")
    if alpha and operations:
        address = "WinMX 0100007F413B\0Peer123_00042\0"
        expect(0x13ec, address + "Hello alpha\0")
        send = frame
        send(0x13ed, address + "SENT\0")
        message_id = "\x00a\xffb\x00c\x01d\x00e\x02f"
        incoming = message_id + address + "Reply from fixture\0"
        send(0x13f6, incoming)
        send(0x13f6, incoming)
        file_request = address + "example\\sample.txt\0"
        responses = [packet() for unused in range(4)]
        expected = [
            (0x144f, address + message_id + "SENT\0"),
            (0x144f, address + message_id + "SENT\0"),
            (0x1f5e, file_request + pack("HH", 3, 0)),
            (0x1f54, file_request + pack("HBB", 2, 2, 0)),
        ]
        assert sorted(responses) == sorted(expected), repr(responses)
        send(0x1fae, file_request)
    assert not sock.recv(1), "Expected a graceful socket close"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("winpy")
    parser.add_argument("port", type=int)
    parser.add_argument("--room-port", type=int, default=16699)
    parser.add_argument("--sessions", type=int, default=2)
    parser.add_argument("--desktop", action="store_true")
    parser.add_argument("--transfers", action="store_true")
    parser.add_argument("--publish-file")
    parser.add_argument("--alpha", action="store_true")
    parser.add_argument("--retry-test", action="store_true")
    parser.add_argument("--cache-port", type=int)
    parser.add_argument("--unavailable-port", type=int, default=16778)
    args = parser.parse_args()
    sys.path.insert(0, args.winpy)
    import Mxcrypt
    import Mxhash
    published = Mxhash.GetHashFromFile(args.publish_file) if args.publish_file else None

    server = socket.socket()
    server.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    server.bind(("127.0.0.1", args.port))
    server.listen(1)
    server.settimeout(15)
    cache = cache_worker = None
    if args.cache_port:
        cache = socket.socket()
        cache.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        cache.bind(("127.0.0.1", args.cache_port))
        cache.listen(1)
        cache.settimeout(15)
        cache_worker = threading.Thread(target=serve_cache,
            args=(cache, Mxcrypt, args.port, args.unavailable_port, args.sessions))
        cache_worker.daemon = True
        cache_worker.start()
    print("fixture listening")
    sys.stdout.flush()
    try:
        for index in range(args.sessions):
            sock, _ = server.accept()
            try:
                session(sock, Mxcrypt, args.room_port, operations=index == 0 and not args.retry_test, desktop=args.desktop, transfers=args.transfers,
                        sprint=bool(args.publish_file), published=published, alpha=args.alpha, drop=args.retry_test and index == 0)
            finally:
                sock.close()
    finally:
        server.close()
        if cache:
            cache.close()
            cache_worker.join()
    print("PASS loopback fixture using WinPy cipher")


if __name__ == "__main__":
    main()
