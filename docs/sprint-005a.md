# Independent WinMX chat peers (interoperability record, Sprint 005A)

A stock wpnchatd 0.0.4 server accepted two simultaneous direct-address WinPy
chat sessions with the lab driver. Separate 3.31 and 3.53 runs completed the
native greeting and key exchange, entered the room, received its configured
topic, returned the first client's nickname in the second client's roster, and
delivered distinct messages in both directions over the rolling cipher. The
remaining client saw the second client leave, and that nickname could rejoin.
Evidence applies to these releases and the driver adjustments below.

## Releases

| Peer | Release license evidence | Dependencies and capabilities |
| --- | --- | --- |
| wpnchatd 0.0.4 | GPLv2 text in `COPYING`. The server and cipher source headers grant GPL version 2 or later. | C toolchain and POSIX sockets on Linux. 3.31 and 3.53 direct room hosting, roster, topics, MOTD, roles and moderation. The stock daemon built and ran locally. [Release archive](https://archive.winmxworld.com/Ranma/WPNchatd/) |
| WPN Gaim plugin 0.1.3 | GPLv2 text in `COPYING` and GPLv2 project listing. The chat plugin sources examined have no explicit later-version grant. | Gaim >=1.2 and <2.0, GLib >=2.0. The source includes 3.31/3.53 room entry, messages, topics, MOTD, ranks, roster and departure handling. [Project](https://sourceforge.net/projects/wpn-gaim-prpl/) · [Release archive](https://archive.winmxworld.com/Ranma/) |
| WinPy 0.1 PreAlpha | GPLv2 text in `COPYING`. Chat, connection and cipher sources explicitly grant GPL version 2 or later. | Python 2. The chat engine uses standard-library sockets and runs without the desktop's Tk/Tix and SQLite dependencies. The stock engine offers 3.53 and understands some older room frames. The driver explicitly selects 3.31 for that trial. [Release archive](https://sourceforge.net/projects/winpy/files/winpy/0.1-PreAlpha/) |

Archive SHA-256 values:

```text
73cbf20785c301b56f66fc75aeba3236a7b33d1f20933e0ddf87d6c1f36238cd  wpnchatd-0.0.4.tar.bz2
9d04f821341eaab7968f36153c0a136900ddae80f844d748bbaa8541c724e01f  wpn-gaim-prpl-0.1.3.tbz
1ae088de4c04aa92baa1bee9adddfebfe93b9842384a5829d755dc3d1dd18134  WinPy-0.1-PreAlpha.zip
```

## Reproduction

Unpack the releases into a separate private directory. Build wpnchatd there
with `CFLAGS='-O2 -std=gnu89 -fcommon' ./configure` and `make`. Use Python
2.7 with socket support. Python 2.7.18 built locally using
`CFLAGS='-O2 -std=gnu11 -fcommon' ./configure --without-ensurepip` and `make`.
Place that build in `Python-2.7.18` and copy
`tools/winmx-peer-smoke.py` into the private directory as `smoke.py`.

```sh
tools/winmx-lab.sh /path/to/private-peer-lab sh -ec '
  printf "/setchannelname IronMXLab\n/topic IronMX interoperability lab\n" > room.conf
  ./wpnchatd-0.0.4/src/wpnchatd -p 16699 -c room.conf > daemon.log 2>&1 &
  server=$!
  trap "kill $server" EXIT
  sleep 1
  ./Python-2.7.18/python smoke.py /lab/WinPy 16699 --generation 3.31
  ./Python-2.7.18/python smoke.py /lab/WinPy 16699 --generation 3.53
'
```

The driver runs the stock WinPy handshake and cipher. At runtime it supplies
the complete room token, handles empty payloads without treating them as socket
EOF, and suppresses the optional client version packet rejected by wpnchatd.
The 3.31 run also omits the 3.53 offer and sends text using the 3.31 packet.
There are no changes to the external release trees. `--stock` reproduces the
WinPy pairing without those adjustments.

The Gaim plugin configure step requires the historical Gaim SDK. Building
archived Gaim 1.5.0 reached its required GTK 2 development dependency, which
is unavailable in the current environment. The plugin was not run.
[Archived Gaim source](https://old-releases.ubuntu.com/ubuntu/pool/main/g/gaim/gaim_1.5.0.orig.tar.gz)

## IronMX integration status

The explicit GPL version 2 or later grants make the wpnchatd and WinPy cipher
files candidates for a future GPL-compatible reuse decision, subject to source
provenance and a licensing decision. The experiments use
standalone peer code outside IronMX. The supplied clean-room specification
still lacks the complete key-block and rolling-state algorithm and vectors
needed for an independently authored IronMX transport. IronMX's fixture chat
and the original WinMX clients remain separate from the verified peer runs.
