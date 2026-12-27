"""Independent raw 3.31 and 3.53 peers for the headless fixture host."""
import re
import select
import socket
import struct
import subprocess
import sys


def exact(connection, size):
    data = bytearray()
    while len(data) < size:
        packet = connection.recv(size - len(data))
        if not packet:
            raise EOFError
        data.extend(packet)
    return bytes(data)


def send(connection, kind, payload=b""):
    connection.sendall(struct.pack("<HH", kind, len(payload)) + payload)


def wait(connection, kind):
    while True:
        received, size = struct.unpack("<HH", exact(connection, 4))
        if size > 4096:
            raise ValueError("oversized fixture payload")
        payload = exact(connection, size)
        if received == kind:
            return payload


def run(binary):
    host = subprocess.Popen(
        [binary, "host-room-fixture", "--allow-unencrypted", "0", "Fixture",
         "Independent topic", "Independent MOTD", "2"],
        stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True,
    )
    try:
        if not select.select([host.stdout], [], [], 4)[0]:
            raise TimeoutError("fixture host did not report its port")
        port = int(re.search(r"127\.0\.0\.1:(\d+)", host.stdout.readline()).group(1))
        with socket.create_connection(("127.0.0.1", port), timeout=3) as old:
            send(old, 0x0064, b"Fixture\0" + bytes(12) + b"RawOld\0")
            assert wait(old, 0x0066) == b""
            assert wait(old, 0x012c) == b"Independent topic\0"
            assert wait(old, 0x0078) == b"Independent MOTD\0"
            assert wait(old, 0x006f) == b"RawOld\0" + bytes(12)
            with socket.create_connection(("127.0.0.1", port), timeout=3) as new:
                send(new, 0x13ed, b"1")
                send(new, 0x0064, b"Fixture\0" + bytes(12) + b"RawNew\0")
                assert wait(new, 0x0066) == b""
                assert wait(new, 0x0068) == b""
                assert wait(new, 0x0072) == b"RawOld\0" + bytes(13)
                assert wait(old, 0x006e) == b"RawNew\0" + bytes(12)
                send(new, 0x00c8, b"raw message\0\xff")
                assert wait(old, 0x00c9)[2:] == b"RawNew\0raw message\0"
                assert wait(new, 0x00d2) == b"RawNew: raw message\0"
                send(old, 0x00c8, b"from old peer\0\0")
                assert wait(new, 0x00d2) == b"RawOld: from old peer\0"
                host.stdin.write("/topic Edited by operator\n/motd Current MOTD\n")
                host.stdin.flush()
                for connection in (old, new):
                    assert wait(connection, 0x012c) == b"Edited by operator\0"
                    assert wait(connection, 0x0078) == b"Current MOTD\0"
                send(old, 0x00ca, b"waves\0")
                assert wait(new, 0x00cb) == b"RawOld\0waves\0"
                host.stdin.write("/kick RawNew\n")
                host.stdin.flush()
                try:
                    wait(new, 0x0073)
                    raise AssertionError("kicked peer stayed connected")
                except EOFError:
                    pass
        print("Independent raw peers verified headless 3.31/3.53 frame exchange")
    finally:
        if host.poll() is None:
            host.stdin.write("/quit\n")
            host.stdin.flush()
            host.wait(timeout=4)


def run_client(binary):
    with socket.socket() as listener:
        listener.bind(("127.0.0.1", 0))
        listener.listen()
        listener.settimeout(4)
        port = listener.getsockname()[1]
        client = subprocess.Popen(
            [binary, "join-room-fixture", "--allow-unencrypted", "127.0.0.1",
             str(port), "Fixture", "Client", "353"],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, bufsize=0,
        )
        try:
            peer, _ = listener.accept()
            with peer:
                peer.settimeout(3)
                assert wait(peer, 0x13ed) == b"1"
                assert wait(peer, 0x0064) == b"Fixture\0" + bytes(12) + b"Client\0"
                send(peer, 0x0066)
                send(peer, 0x0068)
                send(peer, 0x0072, b"Independent\0" + bytes(12) + bytes([7]))
                send(peer, 0x00d2, b"Independent: raw server text\0")
                send(peer, 0x0190, b"Another fixture room\0")
                while True:
                    if not select.select([client.stdout], [], [], 4)[0]:
                        raise TimeoutError("fixture client did not report redirect")
                    line = client.stdout.readline()
                    if b"Another fixture room" in line:
                        break
                    if not line:
                        raise EOFError
                assert not select.select([listener], [], [], .15)[0], "redirect caused an automatic connection"
            print("Independent peer verified 3.53 client negotiation and redirect notification")
        finally:
            if client.poll() is None:
                client.stdin.write(b"/quit\n")
                client.stdin.flush()
                client.wait(timeout=4)


if __name__ == "__main__":
    run(sys.argv[1])
    run_client(sys.argv[1])
