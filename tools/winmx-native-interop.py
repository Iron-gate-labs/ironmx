#!/usr/bin/env python3
"""Exercise IronMX native chat against independent peers inside winmx-lab.sh."""
import argparse
from collections import deque
from contextlib import contextmanager
import queue
import re
import subprocess
import sys
import threading
import time


class Console:
    def __init__(self, command):
        self.process = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                        stderr=subprocess.STDOUT, text=True, bufsize=1)
        self.lines = queue.Queue()
        self.past = deque(maxlen=100)
        threading.Thread(target=self.collect, daemon=True).start()

    def collect(self):
        for line in self.process.stdout:
            self.lines.put(line.rstrip())
        self.lines.put(None)

    def send(self, line):
        self.process.stdin.write(line + "\n")
        self.process.stdin.flush()

    def expect(self, text):
        deadline = time.monotonic() + 8
        while time.monotonic() < deadline:
            try:
                line = self.lines.get(timeout=max(0, deadline - time.monotonic()))
            except queue.Empty:
                break
            if line is None:
                break
            self.past.append(line)
            if text in line:
                return line
        raise RuntimeError(f"Missing {text!r}. Output: {list(self.past)!r}")

    def close(self):
        if self.process.poll() is None:
            try:
                self.send("/quit")
            except BrokenPipeError:
                pass
            try:
                self.process.wait(timeout=3)
            except subprocess.TimeoutExpired:
                self.process.kill()
                self.process.wait()
        try:
            self.process.stdin.close()
        except BrokenPipeError:
            pass


@contextmanager
def console(*command):
    peer = Console(command)
    try:
        yield peer
    finally:
        peer.close()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("ironmx")
    parser.add_argument("wpnchatd")
    parser.add_argument("python2")
    parser.add_argument("smoke")
    parser.add_argument("winpy")
    args = parser.parse_args()
    # The driver is called inside the isolated lab. Use only loopback addresses.
    with open("room.conf", "w", encoding="ascii") as config:
        config.write("/setchannelname IronMXLab\n/topic IronMX interoperability lab\n")
    with console("stdbuf", "-oL", args.wpnchatd, "-p", "16699", "-c", "room.conf") as daemon:
        daemon.expect("Main loop")
        for version in ("331", "353"):
            for trial in range(2):
                with console(args.ironmx, "join-room", "--allow-unencrypted", "127.0.0.1",
                             "16699", "IronMXLab", "IronMX123_12345", version) as first:
                    first.expect("Joined native WinMX room")
                    first.expect("IronMX interoperability lab")
                    with console(args.ironmx, "join-room", "--allow-unencrypted", "127.0.0.1",
                                 "16699", "IronMXLab", "Second456_67890", version) as second:
                        second.expect("Joined native WinMX room")
                        second.expect("IronMX interoperability lab")
                        second.expect("IronMX123_12345")
                        first.send(f"IronMX to wpnchatd {version}-{trial}")
                        second.expect(f"IronMX123: IronMX to wpnchatd {version}-{trial}")
                        second.send(f"wpnchatd relay {version}-{trial}")
                        first.expect(f"Second456: wpnchatd relay {version}-{trial}")
                    first.expect("Second456_67890")
            print(f"PASS IronMX clients via wpnchatd {version}", flush=True)

    for version in ("3.31", "3.53"):
        with console(args.ironmx, "host-room", "--allow-unencrypted", "0", "IronMXLab",
                     "IronMX interoperability lab", "Native MOTD", "8") as host:
            line = host.expect("hosting on 127.0.0.1:")
            port = re.search(r":(\d+)$", line)[1]
            with subprocess.Popen([args.python2, args.smoke, args.winpy, port,
                                   "--generation", version, "--ironmx-host"]) as peer:
                try:
                    host.expect("Alice123_12345: Alice to Bob")
                    host.expect("Bob456_67890: Bob to Alice")
                    host.send("IronMX host reply")
                    if peer.wait(timeout=20):
                        raise RuntimeError("WinPy did not complete the room trial")
                finally:
                    if peer.poll() is None:
                        peer.kill()
            print(f"PASS WinPy via IronMX host {version}", flush=True)


if __name__ == "__main__":
    try:
        main()
    except (RuntimeError, subprocess.SubprocessError) as error:
        print(error, file=sys.stderr)
        sys.exit(1)
