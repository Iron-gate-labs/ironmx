#!/usr/bin/env python2
"""One WinMX user run by the unmodified WinPy client classes, for tests on loopback or in
an isolated network of its own.

Login, cipher, packet building and parsing, and the data sockets are WinPy's own.
This file supplies only its event loop and an in-memory library.
"""
from __future__ import print_function

import argparse
from Queue import Queue, Empty
import select
import socket
import sys
import time


class Node(object):
    UdpPort = 0

    def __init__(self, host, port):
        self.IP, self.TcpPort = host, port


class Server(object):
    ConnectedToWpnp = False
    available_slots = max_slots = 3

    def __init__(self, name, host, relay, port):
        self.nodes = [Node(host, relay)]
        self.config = {"BaseName": name, "Line": 8, "TcpPort": port, "SharedFiles": 0}
        self.conns, self.conns_inprogress = {}, {}
        self.downloads, self.uploads = {}, {}
        self.out_queue, self.lib_queue = Queue(), Queue()


class Shared(object):
    bitrate = time = 0


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("winpy")
    parser.add_argument("relay", type=int)
    parser.add_argument("mode", choices=("serve", "get"))
    parser.add_argument("wire_name", help="file to serve, or text to search for")
    parser.add_argument("file")
    parser.add_argument("--host", default="127.0.0.1", help="address of the primary")
    parser.add_argument("--seconds", type=float, default=20)
    args = parser.parse_args()
    sys.path.insert(0, args.winpy)
    import Messages
    import Mxhash
    import Transfers
    import WPNP

    class GetBlock(object):
        # The archived message constructor refers to an undefined size variable.
        def __init__(self, ID, name, start, end):
            self.ID, self.name, self.start, self.end = ID, name, start, end

    Transfers.GetBlock = GetBlock

    listener = socket.socket()
    listener.bind(("127.0.0.1" if args.host == "127.0.0.1" else "", 0))
    listener.listen(4)
    server = Server("WinPyUser", args.host, args.relay, listener.getsockname()[1])
    session = WPNP.WPNPConnection(server)
    session.Connect()
    content = open(args.file, "rb").read() if args.mode == "serve" else ""
    received, expected, started, sent = "", None, False, 0
    deadline = time.time() + args.seconds

    while time.time() < deadline:
        active = dict(server.conns_inprogress)
        active.update(server.conns)
        reads = [c.socket for c in active.values()] + [listener]
        writes = [c.socket for c in active.values() if c.buffer]
        readable, writable, _ = select.select(reads, writes, [], 0.05)
        if listener in readable:
            sock, address = listener.accept()
            peer = Transfers.PeerConnection(server, sock, address)
            peer.filename = args.wire_name  # The archived GET handler forgets to set it.
            server.conns[peer.fd] = peer
        for conn in active.values():
            if conn.socket in writable:
                conn.flush()
        for fd, conn in active.items():
            if conn.socket in readable and (fd in server.conns or fd in server.conns_inprogress):
                try:
                    conn.handle_event()
                except (socket.error, TypeError, ValueError):
                    if conn is session:
                        raise
                    conn.close()

        if server.ConnectedToWpnp and not started:
            started = True
            if args.mode == "serve":
                item = Shared()
                item.Filename, item.Size = args.wire_name, len(content)
                item.Hash = Mxhash.GetHashFromFile(args.file)[0]
                session.SendShare(item)
                print("sharing")
            else:
                class Query(object):
                    sid, mode, text = 7, "Any", args.wire_name
                session.DoSearch(Query())
            sys.stdout.flush()

        while True:
            try:
                message = server.out_queue.get_nowait()
            except Empty:
                break
            if isinstance(message, Messages.WPNPSearchResult) and expected is None:
                expected = message.Size
                ident = "".join("%02X" % byte for byte in reversed(message.Userid[:4]))
                ident += "".join("%02X" % byte for byte in reversed(message.Userid[4:]))

                class Request(object):
                    item = "%s;%s;%s;%s" % (ident, message.Username, message.Filename, message.Size)
                session.RequestFile(Request())
                print("requested", message.Username, message.Filename, message.Status)

        while True:
            try:
                item = server.lib_queue.get_nowait()
            except Empty:
                break
            peer = server.conns.get(getattr(item, "ID", None))
            if isinstance(item, GetBlock) and peer:
                item.start, item.end = min(item.start, len(content)), min(item.end, len(content))
                item.buffer = content[item.start:item.end]
                sent += len(item.buffer)
                peer.SendBlock(item)
            elif isinstance(item, Transfers.GetFileSize) and peer:
                item.size = str(len(content))
                peer.SendSize(item)
            elif isinstance(item, Transfers.WriteBlock):
                if item.start != len(received):
                    raise RuntimeError("Unexpected block position")
                received += item.buffer[8:]

        if expected is not None and len(received) >= expected:
            open(args.file, "wb").write(received)
            print("received", len(received))
            return
    if args.mode == "get":
        raise RuntimeError("Received %d of %s bytes" % (len(received), expected))
    print("sent", sent)


if __name__ == "__main__":
    main()
