# Third-party source included in IronMX

The following upstream files contributed to [the cipher](src/winmx_cipher.cpp), [the UDP cipher](src/wpn_wire.cpp),
[secondary sessions](src/wpn_secondary.cpp), [cache decoding](src/wpn_cache.cpp), [file transfers](src/wpn_transfer.cpp)
and [legacy file identity](src/wpn_identity.cpp).
Each upstream file carries an explicit GPL version 2 or later grant. IronMX
distributes the combined work under GPL-3.0-or-later and retains the original
copyright and license notices in the adapted source.

| Upstream release and file | Copyright | Material adapted |
| --- | --- | --- |
| wpnchatd 0.0.4, `src/crypt.c` | Copyright (C) 2005 Ranma <ranma42@sourceforge.net> | Handshake block creation and validation and the TCP rolling cipher, adapted to bounded C++17 types. |
| wpnchatd 0.0.4, `src/crypttab.h` | Copyright (C) 2005 Ranma <ranma42@sourceforge.net> | The seven TCP substitution tables. |
| WinPy 0.1 PreAlpha, `Mxcrypt.py` | Copyright (c) 2008, by String | The chat-server, secondary-server and primary-server branches of `GetCryptKey`, the rounds of the UDP cipher, and the cache list decoder `DecryptFrontCode`. |
| WinPy 0.1 PreAlpha, `Mxtables.py` | Copyright (c) 2008, by String | The twelve `FCTable` cache substitution rows, and the UDP substitution tables: three rows as written, the fourth derived as their inverse. |
| WinPy 0.1 PreAlpha, `NodeList.py` | Copyright (c) 2008, by String | Reference for the passive TCP cache handshake and node-record layout. |
| WinPy 0.1 PreAlpha, `Chat.py` | Reference only, no source imported | ChatLoginPacket and ReceiveData for primary metadata and room acknowledgement handling. |
| WinPy 0.1 PreAlpha, `WPNP.py` | Copyright (c) 2008, by String | Secondary login, alternate-list-triggered status refresh, status and identity messages, and the keyword search, browse, and room-list packet layouts. |
| WinPy 0.1 PreAlpha, `Transfers.py` | Copyright (c) 2008, by String | Direct GET and incoming SEND data layout and exclusive range request/reply framing. The file and queue handling are IronMX implementations. |
| WinPy 0.1 PreAlpha, `Mxhash.py` | Copyright (c) 2008, by String | The sampled 16-byte file checksum and size suffix, adapted for C++17 publication and legacy identity checks. |

The [wpnchatd archive](https://archive.winmxworld.com/Ranma/WPNchatd/) and
[WinPy archive](https://sourceforge.net/projects/winpy/files/winpy/0.1-PreAlpha/)
were verified against the recorded [release SHA-256 values](docs/sprint-005a.md).
The unmodified files used for provenance have these SHA-256 values.

```text
f2109151b68552d60ea9bfa79ad4b2c5979f07bcaa03dcd375e0abcc5265e0da  wpnchatd/src/crypt.c
8ecb4a01eb46dd5f2deb5a1ec7f95f6bd9bc7baf2860c379d98cf57f6351ec5b  wpnchatd/src/crypttab.h
e32a87d1c33e80ef3b45a5b26e68f5105c6186cc8106fda2d4216bdafeb5e43f  WinPy/Mxcrypt.py
0aedb15401c6b49d0dc767521f1b1d64cc64851bc0bc169fac31b7eb4e997a9a  WinPy/Mxtables.py
142845822e808ec33de7b975a68b8d2f10c69b5ee6b83ae9d702853fde91a3ca  WinPy/NodeList.py
5adb4fe88253a80f8f95c6d0aa1507b057ed2e36095c160990544b601e753954  WinPy/WPNP.py
a53b8b13ee68b99227c86698b58557f95c8b5c9695d977837e60abfcada1df17  WinPy/Chat.py
fbd9e2fa39a82ad23160cc232aa628191c9c6db0caa8c0b8dd7ce3d93645b853  WinPy/Transfers.py
1f634e32509f2532720550ae2c793a73ae9095218f4f07d508fdac9ddb4bfc99  WinPy/Mxhash.py
```

The IronMX tree contains the adapted source and its CMake build scripts. Supply
the corresponding source for the exact revision alongside distributed binaries.
The original peer archives are separate test inputs.

## Primary connections

[The primary](src/wpn_primary.cpp), [its packets](src/wpn_wire.cpp) and
[the search index](src/wpn_index.cpp), and the part of [the channel host](src/winmx_chat.cpp) that works on the network, are written after the protocol specification of
[wpnp](https://github.com/M0Rf30/wpnp), which is offered under MIT or Apache-2.0. The packets in
[tests/wpn_primary.cpp](tests/wpn_primary.cpp) are taken from its test vectors as data. The UDP
substitution tables are adapted from WinPy (above); the same bytes are in its
`docs/spec/data/udp-cipher-tables.hex`. No source code of that program is included. How the specification
came about is in [primary-provenance.md](docs/primary-provenance.md). We use it under MIT:

> Copyright (c) 2026 Gianluca Boiano
>
> Permission is hereby granted, free of charge, to any person obtaining a copy
> of this software and associated documentation files (the "Software"), to deal
> in the Software without restriction, including without limitation the rights
> to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
> copies of the Software, and to permit persons to whom the Software is
> furnished to do so, subject to the following conditions:
>
> The above copyright notice and this permission notice shall be included in all
> copies or substantial portions of the Software.
>
> THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
> IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
> FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
> AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
> LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
> OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
> SOFTWARE.

## Linked libraries

IronMX links OpenSSL Crypto 3.0 or newer for whole-file SHA-256. OpenSSL 3.0
and newer ship under Apache-2.0. [OpenSSL license](https://openssl-library.org/source/license/index.html)

IronMX links the system [miniupnpc](https://github.com/miniupnp/miniupnp/tree/master/miniupnpc)
library under BSD-3-Clause to ask routers for a port with UPnP. No source is
bundled. PCP and NAT-PMP are written for IronMX after RFC 6887 and RFC 6886.

## Desktop community protection

The desktop links system [libcurl](https://curl.se/docs/copyright.html)
under the curl license for the explicit HTTPS snapshot request. No curl
source, Windows patch binary or WinMXWorld blocklist data is bundled.
The community URL is linked by the [Community Patch](https://patch.winmxconex.com/).

## OpenNap directory facts

Iron Gate Labs compiled data/opennap.wsx from the team's R07 endpoint
census and historical samples. The file records factual network names,
addresses, dates and provenance with independently written labels.
Sources include [Paul's June 2024 public WSX](https://archive.winmxworld.com/WSX_Files/Pauls%20PUBLIC%20202406.wsx),
the [WinMXWorld historical archive](https://archive.winmxworld.com/WSX_Files/OLD_WSX_FILES/)
and [sat.do's client guide](https://napster.sat.do/protocol).
The original lists, commentary and registration contacts are not bundled.
