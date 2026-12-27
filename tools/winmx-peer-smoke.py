#!/usr/bin/env python2
"""Exercise external WinPy chat against a lab-local wpnchatd instance."""
from __future__ import print_function

import argparse
import select
import sys
import time
from Queue import Empty, Queue


class ClientState(object):
    def __init__(self, nickname, port):
        self.out_queue = Queue()
        self.conns = {}
        self.conns_inprogress = {}
        self.config = dict(PrimaryIP="127.0.0.1", PrimaryPort=port,
                           Line=7, SharedFiles=0, FullName=nickname)


def wait_for(clients, expected):
    deadline = time.time() + 5
    while time.time() < deadline:
        sockets = {client.socket: client for client in clients
                   if client.socket.fileno() >= 0}
        writable = [sock for sock, client in sockets.items() if client.buffer]
        readable, writable, _ = select.select(list(sockets), writable, [], 0.1)
        for sock in writable:
            sockets[sock].flush()
        for sock in readable:
            sockets[sock].handle_event()
        for client in clients:
            while True:
                try:
                    event = client.server.out_queue.get_nowait()
                except Empty:
                    break
                print(client.server.config["FullName"], event.__class__.__name__, vars(event))
                if isinstance(event, Exception):
                    raise event
                if expected(client, event):
                    return
    raise RuntimeError("Expected peer event timed out")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("winpy", help="directory containing the external Chat.py")
    parser.add_argument("port", type=int)
    parser.add_argument("--generation", choices=("3.31", "3.53"), default="3.53")
    parser.add_argument("--ironmx-host", action="store_true",
                        help="expect full message nicknames and allow WinPy version announcements")
    parser.add_argument("--stock", action="store_true",
                        help="run WinPy without the lab compatibility adjustments")
    args = parser.parse_args()
    if not 1 <= args.port <= 65535:
        parser.error("port must be in 1-65535")
    sys.path.insert(0, args.winpy)
    import Chat
    from Chat import ChatConnection
    from Messages import ChatMessage, ChatTopic, ChatUserJoin, ChatUserLeave, JoinChat

    class EmptyPayload(list):
        def __nonzero__(self):
            return True

    class LabChatConnection(ChatConnection):
        def Write(self, data):
            # Stock WinPy always offers 3.53. Omit this offer for the 3.31 probe.
            if args.generation == "3.31" and data == [0xED, 0x13, 1, 0, 0x31]:
                return
            ChatConnection.Write(self, data)

        def SendChatMessage(self, message):
            if args.generation == "3.53":
                return ChatConnection.SendChatMessage(self, message)
            self.WriteWord(0x00C8)
            self.WriteWord(len(message) + 1)
            self.WriteString(message)

        def Read(self, count):
            # WinPy treats the result of recv(0) as a closed socket.
            if count == 0:
                return EmptyPayload()
            return ChatConnection.Read(self, count)

    # wpnchatd 0.0.4 disconnects clients that send the optional version frame.
    if args.stock and args.generation != "3.53":
        parser.error("stock WinPy only offers 3.53")
    if not (args.stock or args.ironmx_host):
        Chat.ChatVersionPacket = lambda *unused: None
    connection_class = ChatConnection if args.stock else LabChatConnection

    token = "IronMXLab_0100007F%04X" % args.port
    clients = []

    def join(nickname):
        client = connection_class(ClientState(nickname, args.port), token)
        if not args.stock:
            client.roomname = token
        clients.append(client)
        client.Connect()
        wait_for(clients, lambda peer, event:
                 peer is client and isinstance(event, JoinChat))
        wait_for(clients, lambda peer, event:
                 peer is client and isinstance(event, ChatTopic)
                 and event.topic == "IronMX interoperability lab")
        return client

    try:
        alice = join("Alice123_12345")
        bob = join("Bob456_67890")
        wait_for(clients, lambda peer, event:
                 peer is bob and isinstance(event, ChatUserJoin)
                 and event.name == "Alice123_12345")
        for sender, recipient, message in (
                (alice, bob, "Alice to Bob"), (bob, alice, "Bob to Alice")):
            sender.SendChatMessage(message)
            nickname = sender.server.config["FullName"]
            if not args.ironmx_host:
                nickname = nickname.split("_", 1)[0]
            wait_for(clients, lambda peer, event:
                     peer is recipient and isinstance(event, ChatMessage)
                     and event.nick == nickname
                     and event.text == message)
        if args.ironmx_host:
            wait_for(clients, lambda peer, event:
                     peer is alice and isinstance(event, ChatMessage)
                     and event.nick == "Room Host" and event.text == "IronMX host reply")
        bob.Close()
        clients.remove(bob)
        wait_for(clients, lambda peer, event:
                 peer is alice and isinstance(event, ChatUserLeave)
                 and event.name == "Bob456_67890")
        join("Bob456_67890")
        print("PASS %s: native joins, topic, roster, bidirectional messages and rejoin"
              % args.generation)
    finally:
        for client in clients:
            client.socket.close()


if __name__ == "__main__":
    main()
