#!/usr/bin/env python3
"""A WinMX data peer written only from WinMXWorld's file transport page.

serve PORT FILE     answer GET, one 8-byte range request at a time
  --rate KB         limit each connection
  --one-read        treat every recv() as one request, as a careless client would
  --refuse-queued   close when more than one request is waiting
fetch HOST:PORT FILE USER   download with one request in flight and compare
push HOST:PORT FILE USER    connect out as a firewalled uploader: SEND name "file" size
"""
import argparse, socket, struct, sys, threading, time

NAME = "bench\\file.bin"


def exact(sock, count):
    data = b""
    while len(data) < count:
        part = sock.recv(count - len(data))
        if not part:
            raise EOFError
        data += part
    return data


def answer(sock, data, args):
    sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    due = time.monotonic()
    sent = blocks = queued = 0
    try:
        while True:
            request = sock.recv(4096) if args.one_read else exact(sock, 8)
            if len(request) < 8:
                break
            if not args.one_read:
                sock.setblocking(False)
                try:
                    waiting = len(sock.recv(4096, socket.MSG_PEEK)) // 8
                except BlockingIOError:
                    waiting = 0
                sock.setblocking(True)
                queued = max(queued, waiting)
                if waiting and args.refuse_queued:
                    break
            begin, end = struct.unpack("<II", request[:8])
            begin, end = min(begin, len(data)), min(end, len(data))
            if args.rate:
                due = max(due, time.monotonic()) + (end - begin) / 1024 / args.rate
                time.sleep(max(0, due - time.monotonic()))
            sock.sendall(struct.pack("<II", begin, end) + data[begin:end])
            sent += end - begin
            blocks += 1
    except (EOFError, OSError):
        pass
    sock.close()
    print(f"peer sent={sent} blocks={blocks} most_waiting={queued}", flush=True)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("mode", choices=("serve", "fetch", "push"))
    parser.add_argument("address")
    parser.add_argument("file")
    parser.add_argument("user", nargs="?", default="Bench123_00000")
    parser.add_argument("--rate", type=float, default=0)
    parser.add_argument("--one-read", action="store_true")
    parser.add_argument("--refuse-queued", action="store_true")
    parser.add_argument("--no-size", action="store_true")
    args = parser.parse_args()
    data = open(args.file, "rb").read()
    if args.mode == "serve":
        listener = socket.socket()
        listener.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        listener.bind(("0.0.0.0", int(args.address)))
        listener.listen()

        def greet(sock):
            try:
                sock.sendall(b"1")
                text = b""
                while not text.endswith(b'" M'):
                    text += exact(sock, 1)
                sock.sendall(str(len(data)).encode())
            except (EOFError, OSError):
                return
            answer(sock, data, args)

        while True:
            threading.Thread(target=greet, args=(listener.accept()[0],), daemon=True).start()
    host, port = args.address.split(":")
    sock = socket.create_connection((host, int(port)), timeout=30)
    assert exact(sock, 1) == b"1"
    if args.mode == "push":
        size = "" if args.no_size else f" {len(data)}"
        sock.sendall(f'SEND{args.user} "{NAME}"{size}'.encode())
        assert exact(sock, 1) == b"M"
        answer(sock, data, args)
        return
    sock.sendall(f'GET{args.user} "{NAME}" M'.encode())
    assert exact(sock, len(str(len(data)))) == str(len(data)).encode()
    start, got = time.monotonic(), bytearray()
    while len(got) < len(data):
        head = struct.pack("<II", len(got), min(len(got) + 2040, len(data)))
        sock.sendall(head)
        assert exact(sock, 8) == head
        begin, end = struct.unpack("<II", head)
        got += exact(sock, end - begin)
    seconds = time.monotonic() - start
    print(f"fetched identical={bytes(got) == data} KBps={len(data) / seconds / 1024:.1f}", flush=True)


main()
