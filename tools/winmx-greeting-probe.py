#!/usr/bin/env python3
"""Collect the first WinMX chat client record without sending a cipher response."""
import argparse
import json
import socket
import time


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", type=int, default=16699)
    parser.add_argument("--version", required=True, choices=("3.53", "3.54-beta4"))
    parser.add_argument("--without-greeting", action="store_true")
    parser.add_argument("--timeout", type=float, default=10)
    args = parser.parse_args()

    with socket.socket() as listener:
        listener.bind(("127.0.0.1", args.port))
        listener.listen(1)
        listener.settimeout(args.timeout)
        print(f"Awaiting direct connect on 127.0.0.1:{listener.getsockname()[1]}", flush=True)
        conn, peer = listener.accept()
        with conn:
            if peer[0] != "127.0.0.1":
                raise RuntimeError("Unexpected non-loopback peer")
            conn.settimeout(2)
            start = time.monotonic()
            if not args.without_greeting:
                conn.sendall(b"1")
            received = bytearray()
            outcome = "observed"
            try:
                while len(received) < 16:
                    chunk = conn.recv(16 - len(received))
                    if not chunk:
                        outcome = "peer-closed"
                        break
                    received.extend(chunk)
            except TimeoutError:
                outcome = "read-timeout"
            print(json.dumps({
                "version": args.version,
                "greeting_hex": "" if args.without_greeting else "31",
                "client_bytes": len(received),
                "client_block_hex": received.hex(),
                "outcome": outcome,
                "elapsed_ms": round((time.monotonic() - start) * 1000),
            }, sort_keys=True), flush=True)


if __name__ == "__main__":
    main()
