#!/usr/bin/env python2
"""Run WinPy's external data peer with an in-memory synthetic file library."""
from __future__ import print_function

import argparse
from Queue import Queue, Empty
import select
import socket
import sys
import time


class Context(object):
    def __init__(self):
        self.lib_queue = Queue()
        self.out_queue = Queue()
        self.conns = {}
        self.conns_inprogress = {}
        self.downloads = {}
        self.uploads = {}


def ready(peer):
    readable, writable, _ = select.select([peer.socket], [peer.socket] if peer.buffer else [], [], 0.5)
    if writable:
        peer.flush()
    if readable:
        peer.handle_event()


def serve(args, transfers, content):
    # Fix the archived message constructor's undefined size variable.
    class GetBlock(object):
        def __init__(self, ID, name, start, end):
            self.start, self.end = start, end

    transfers.GetBlock = GetBlock

    class Offer(object):
        FileName = args.wire_name

    server = socket.socket()
    server.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    server.bind(("127.0.0.1", args.port))
    server.listen(1)
    server.settimeout(12)
    print("listening", server.getsockname()[1])
    sys.stdout.flush()
    sock, address = server.accept()
    server.close()
    context = Context()
    context.uploads[args.nick] = Offer()
    peer = transfers.PeerConnection(context, sock, address)
    # The archived GET handler forgets to save the selected filename.
    peer.filename = args.wire_name
    blocks = 0
    deadline = time.time() + 14
    while time.time() < deadline:
        try:
            ready(peer)
        except socket.error:
            break
        try:
            item = context.lib_queue.get_nowait()
        except Empty:
            continue
        if isinstance(item, GetBlock):
            item.start = min(item.start, len(content))
            item.end = min(item.end, len(content))
            item.buffer = content[item.start:item.end]
            peer.SendBlock(item)
            peer.flush()
            blocks += 1
            if args.drop_after and blocks >= args.drop_after:
                break
        elif isinstance(item, transfers.GetFileSize):
            item.size = str(len(content))
            peer.SendSize(item)
    peer.close()
    if blocks == 0:
        raise RuntimeError("WinPy did not send a file block")
    print("served", blocks, "blocks")


def receive(args, transfers, content):
    context = Context()
    peer = transfers.DownloadConnection(context, args.nick, args.wire_name,
                                        len(content), "127.0.0.1", args.port)
    peer.Connect()
    answer = ""
    deadline = time.time() + 12
    while len(answer) < len(content) and time.time() < deadline:
        ready(peer)
        try:
            item = context.lib_queue.get_nowait()
        except Empty:
            continue
        if item.start != len(answer):
            raise RuntimeError("Unexpected WinPy block position")
        answer += item.buffer[8:]
    peer.close()
    if answer != content:
        raise RuntimeError("WinPy received different bytes")
    print("received", len(answer), "bytes")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("winpy")
    parser.add_argument("mode", choices=("serve", "receive", "hash"))
    parser.add_argument("port", type=int)
    parser.add_argument("nick")
    parser.add_argument("wire_name")
    parser.add_argument("file")
    parser.add_argument("--drop-after", type=int, default=0)
    args = parser.parse_args()
    sys.path.insert(0, args.winpy)
    if args.mode == "hash":
        import Mxhash
        print(Mxhash.GetHashFromFile(args.file)[0])
        return
    import Transfers
    with open(args.file, "rb") as source:
        content = source.read()
    if args.mode == "serve":
        serve(args, Transfers, content)
    else:
        receive(args, Transfers, content)


if __name__ == "__main__":
    main()
