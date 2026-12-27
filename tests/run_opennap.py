#!/usr/bin/env python3
"""Run the integration driver against a separately supplied OpenNap 0.44."""
import contextlib
import hashlib
import pathlib
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time


def exact(sock, size):
    data = bytearray()
    while len(data) < size:
        chunk = sock.recv(size - len(data))
        if not chunk:
            raise EOFError
        data.extend(chunk)
    return bytes(data)


def send(sock, kind, payload):
    data = payload.encode("ascii")
    sock.sendall(struct.pack("<HH", len(data), kind) + data)


def receive(sock):
    size, kind = struct.unpack("<HH", exact(sock, 4))
    return kind, exact(sock, size).decode("ascii")


def wait_for(sock, expected, needle=None):
    while True:
        kind, data = receive(sock)
        if kind == 0:
            raise RuntimeError(data)
        if kind == expected and (needle is None or needle in data):
            return data


def listener():
    sock = socket.socket()
    sock.bind(("127.0.0.1", 0))
    return sock


def peer_data(sock, payload, offsets):
    for attempt in range(4):
        peer, _ = sock.accept()
        with peer:
            peer.settimeout(8)
            peer.sendall(b"1")
            if exact(peer, 3) != b"GET":
                raise ValueError("Expected GET")
            expected_offset = 0 if attempt % 2 == 0 else len(payload) // 2 - 4096
            request_size = len('iron "lab\\ironmxfixture example.mp3" ') + len(str(expected_offset))
            first = exact(peer, request_size).decode("ascii")
            user, path, offset = first.split('"')
            if user.strip() != "iron" or path != "lab\\ironmxfixture example.mp3":
                raise ValueError(first)
            offset = int(offset)
            offsets.append(offset)
            end = len(payload) // 2 if attempt % 2 == 0 else len(payload)
            content = payload[offset:end]
            if attempt == 3:
                content = bytes([content[0] ^ 0xff]) + content[1:]
            peer.sendall(str(len(payload)).encode() + content)


def run(server, client, root):
    config = root / "server"
    config.mkdir()
    (config / "users").touch()
    (config / "config").write_text("server_name localhost\nstat_server_host localhost\n")
    (config / "motd").write_text("Loopback OpenNap test\n")
    (config / "channels").write_text('Lobby 200 Leech "Loopback lobby"\n')
    payload = b"12345678" + bytes(range(256)) * 200
    original = root / "synthetic.bin"
    original.write_bytes(payload)
    with (root / "upstream.log").open("w+") as log, listener() as data_sock:
        data_sock.listen()
        data_sock.settimeout(12)
        # The server cannot report a port it chose itself, and a free port can be
        # taken by a test running in parallel before the server binds it.
        for _ in range(5):
            with listener() as available:
                port = available.getsockname()[1]
            daemon = subprocess.Popen([server, "-r", "-l", "127.0.0.1", "-p", str(port), "-c", str(config)],
                                      stdout=log, stderr=subprocess.STDOUT)
            with contextlib.suppress(subprocess.TimeoutExpired):
                daemon.wait(timeout=0.5)
                continue
            break
        try:
            for _ in range(80):
                try:
                    control = socket.create_connection(("127.0.0.1", port), timeout=0.25)
                    break
                except OSError:
                    if daemon.poll() is not None:
                        raise
                    time.sleep(0.05)
            else:
                raise TimeoutError("OpenNap did not start")
            with control:
                control.settimeout(8)
                send(control, 6, 'iron labpass 0 "Synthetic test" 0 iron@example.invalid')
                wait_for(control, 3)
            with socket.create_connection(("127.0.0.1", port), timeout=8) as publisher:
                send(publisher, 6,
                     f'fixture fixturepass {data_sock.getsockname()[1]} "Synthetic test" 7 f@example.invalid')
                wait_for(publisher, 3)
                digest = hashlib.md5(payload, usedforsecurity=False).hexdigest()
                send(publisher, 100, f'"lab\\ironmxfixture example.mp3" {digest}-{len(payload)} {len(payload)} 128 44100 60')
                wait_for(publisher, 214)
                offsets = []
                failures = []

                def guarded(action):
                    try:
                        action()
                    except (OSError, ValueError, EOFError, RuntimeError) as error:
                        failures.append(error)

                def control_transfer():
                    for _ in range(4):
                        request = wait_for(publisher, 607)
                        send(publisher, 608, request[:request.rfind('"') + 1])

                threads = [
                    threading.Thread(target=guarded, args=(control_transfer,), daemon=True),
                    threading.Thread(target=guarded, args=(lambda: peer_data(data_sock, payload, offsets),), daemon=True),
                ]
                for thread in threads:
                    thread.start()
                subprocess.run([client, str(port), str(root / "profile"), str(original)],
                               check=True, timeout=40)
                for thread in threads:
                    thread.join(timeout=2)
                if failures:
                    raise failures[0]
                if offsets != [0, len(payload) // 2 - 4096] * 2:
                    raise ValueError(f"Expected resume with overlap, got {offsets}")
                print(f"Fixture peer observed offsets {offsets}")
        except Exception:
            log.seek(0)
            print(log.read(), file=sys.stderr)
            raise
        finally:
            if daemon.poll() is None:
                daemon.terminate()
            with contextlib.suppress(subprocess.TimeoutExpired):
                daemon.wait(timeout=3)
            if daemon.poll() is None:
                daemon.kill()
                daemon.wait()


if __name__ == "__main__":
    if len(sys.argv) != 3:
        raise SystemExit("Usage: run_opennap.py /path/to/upstream/opennap /path/to/ironmx-opennap-test")
    with tempfile.TemporaryDirectory(prefix="ironmx-opennap-test-") as temp:
        run(str(pathlib.Path(sys.argv[1]).resolve()), str(pathlib.Path(sys.argv[2]).resolve()), pathlib.Path(temp))
