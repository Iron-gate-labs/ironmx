# IronMX

IronMX is a native Linux client for the WinMX Peer Network, OpenNap and SlavaNap. Its windows and way of working follow WinMX 3.53. It is an independent Iron Gate Labs program with no WinMX code or artwork. The desktop uses wxWidgets, and the same C++17 core is available as a headless program.

Current version: 0.14.0-alpha.7. [Install and first use](docs/internal-alpha.md) · [Interface notes](docs/classic-mx.md) · [Chat colours](docs/chat-colours.md)

## Build

You need CMake 3.27+, a C++17 compiler, SQLite 3.24+, OpenSSL 3.0+, standalone Asio, libcurl, CA certificates, miniupnpc (or `-DIRONMX_UPNP=OFF`) and wxWidgets 3.2+ (core and base, wxGTK 3 on Linux; the Arch package needs 3.4). Set `ASIO_INCLUDE_DIR` if the Asio headers are somewhere else.

```sh
cmake --fresh -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure
./build/ironmx
```

`build/ironmx-demo-network` is a small WinMX network on 127.0.0.1 for looking at the desktop with people, files and transfers in it. See the start of `tests/demo_network.cpp`.

## Headless

```sh
cmake -S . -B build-headless -DIRONMX_BUILD_DESKTOP=OFF
cmake --build build-headless --parallel
app=./build-headless/ironmx-headless
profile=./build-headless/profile
"$app" --state-dir "$profile" status
"$app" --state-dir "$profile" add-server 127.0.0.1 8888 "Local lab" iron
"$app" --state-dir "$profile" console 1 --allow-unencrypted --loopback
```

Use an independent loopback server and its test credentials. Console input starts with a password line. Supply it through a protected pipe or disable terminal echo before typing it. Wait for `state connected` before issuing commands. Commands include `stats`, `search WORDS`, `search-any WORDS`, `browse NICK`, `channels`, `join ROOM`, `say ROOM MESSAGE`, `pm NICK MESSAGE`, `watch NICK`, `part ROOM`, `sources HASH SIZE`, `resume GROUP_ID`, `pause`, and `quit`. Run `--help` for the transfer commands and for noninteractive server profile, WSX, preferences and queue commands.

The default desktop profile is typically `~/.IronMX` on Linux. Both entry points can use the same SQLite preferences, server profiles, hotlist and transfer queue. The headless build has no wxWidgets, Qt or display dependency.

## Headless WinMX session

```sh
./build-headless/ironmx-headless wpn-secondary --allow-unencrypted 127.0.0.1 16777 IronMX123 8
```

After login, use `stats`, `search ID KEYWORDS`, `stop ID`, `browse PEER_ID USER`,
`stop-browse PEER_ID USER`, `rooms`, `disconnect`, `reconnect` or `quit`.

## Headless WinMX primary

The primary connection is experimental. With `--test-network` it stays inside a private test network of
reserved addresses. Release builds (CMake option `IRONMX_PUBLIC_PRIMARY`, on by default) also let a user choose
a primary connection to the public network, with low limits, and the desktop asks each time.
This starts two primaries on one computer that find each other:

```sh
printf 'network 127.0.0.0/8\nnode 127.0.0.1 6699 6257\nnode 127.0.0.2 6699 6257\n' > net.txt
./build-headless/ironmx-headless wpn-primary --test-network net.txt First111 bind=127.0.0.1
./build-headless/ironmx-headless wpn-primary --test-network net.txt Second222 bind=127.0.0.2
```

Use two terminals. `status` shows links, guests and counters, and the commands of the
secondary session work too. `room=NAME` hosts a listed channel, and `guest=ADDRESS` admits only
listed guests.

## Headless WinMX chat

Rooms use the WinMX 3.31 or 3.53 cipher, which is not modern security. Names end in three digits, an underscore and five digits, such as `Morgan123_12345`.

```sh
./build-headless/ironmx-headless host-room --allow-unencrypted 6699 \
  IronMXLab "Local chat" "Welcome" 16
./build-headless/ironmx-headless join-room --allow-unencrypted 127.0.0.1 6699 \
  IronMXLab Morgan123_12345 353
```

Use separate terminals and keep stdin open. Enter a message on either side or
`/quit` to exit.

## WinMX chat frame fixture

For a headless host and client, open two terminals and keep stdin open. The host prints the actual port. A fixture client accepts messages, `/nick NAME` and `/quit`. The host accepts `/kick`, `/mute`, `/unmute`, `/ban`, `/unban` with a nickname, and `/quit`.

```sh
./build-headless/ironmx-headless host-room-fixture --allow-unencrypted 6699 \
  "IronMX Lab" "Local chat" "Welcome" 16
./build-headless/ironmx-headless join-room-fixture --allow-unencrypted 127.0.0.1 6699 \
  "IronMX Lab" Morgan 353
```

The fixture exchanges application frames without a WinMX transport handshake. Original WinMX clients cannot join it.

## Scope and license

IronMX supports the WinMX Peer Network, OpenNap and SlavaNap, and no other network. It joins WinMX as a secondary user; the primary connection is experimental (see above). [Architecture](docs/architecture.md) · [Origin of the primary protocol](docs/primary-provenance.md)

IronMX is licensed under [GPL-3.0-or-later](LICENSE). See [third-party source attribution](THIRD_PARTY.md).
