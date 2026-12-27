# Where the primary protocol comes from

Written 26 December 2026 (Sprint 029), for IronMX 0.14.0-alpha.7. See the status at the end.

## Answer

Everything IronMX does as a primary follows one published specification: the folder
`docs/spec` of [M0Rf30/wpnp][wpnp], by Gianluca Boiano, first published 13 to 15 December
2026 under MIT or Apache-2.0. We used commit `2f616857939943d2b3b736c90198ba62943ab3d3`.
It appeared after our own earlier searches (Sprint 028) had found no usable source.

**How that specification was made matters.** Its own `docs/CLEANROOM.md` says that its
authors worked from the programs WinMX 3.53 and 3.54 beta 4, the patch libraries,
disassembler output, public documents and live traffic. They wrote down facts in their
own words. A second group wrote the program from that text only. No WinMX code is in it.

## What we did and did not do

- We wrote our code from the text of the specification and its test vectors.
- We did not read the Rust source of wpnp while writing. Its built program served only
  as a separate partner in the tests.
- For this work nobody here opened, ran or disassembled WinMX, its patches or OurMX.
- Nothing was guessed. Where the specification says "unknown", IronMX does nothing.

## Sources

| Source | Licence | Used for |
| --- | --- | --- |
| [wpnp][wpnp] `docs/spec` 00 to 06 and vectors | MIT or Apache-2.0 | All of the primary: login between primaries, frames, UDP packets, topology, timers, limits |
| WinPy 0.1 `Mxcrypt.py`, `Mxtables.py` (2008) | GPL 2 or later | Adapted code (see THIRD_PARTY.md): the primary-server keys, the UDP tables and rounds, the cache code. The same values are in the specification |
| [WinMX/wpnp-crypto-go][go] | BSD-3-Clause | Second witness for the TCP cipher. No code used |
| [WinMXWorld protocol pages][world] | Public documentation | Secondary messages, as before |

The four UDP tables of WinPy, published 18 years earlier by somebody else, equal those of
the specification byte for byte. So do the primary key rules. The packet layouts have only
one source. Its interop report says they were checked against the original WinMX 3.54
beta 4 in a closed network. We have not repeated that.

Looked at and not used: OctoMX (another subject), gunslinger_wpnpatch (a Windows patch),
the 2005 "TCP Encryption" listing (no licence), OurMX (closed). The archive of
patchwinmx.com could not be reached.

## What is built on what

| Part of IronMX | Specification |
| --- | --- |
| Keys 0x50 and 0x51, UDP cipher | `01-crypto.md` |
| Finding primaries, answering a cache | `02-peer-cache.md` |
| Guests: login, shares, search, browse, whois, messages | `03-secondary.md`, `04-primary.md` |
| Links, duplicate rule, hops, neighbours | `04-primary.md` |
| Carrying transfer requests between primaries | `05-transfer.md` |
| Channel list between primaries, hosting a listed channel (keys 0x57 and 0x58) | `04-primary.md`, `06-chat.md` |
| Limits, budgets, fallback, reachability rules | Ours |

## Gaps

| Missing | What IronMX does |
| --- | --- |
| Meaning of UDP `n`, `s` to `z`, `^`, `~` | Ignores them |
| Effect of a rename notice (`H`) at the receiver | Sends it, ignores received ones |
| How a primary sees that a caller was invited | Nothing in the protocol. IronMX's own setting admits listed guests only |
| Two constants in the link answer (0x1940 and 1), region number | Sent as captured, ignored when received |
| Effect of the original's own limits on us (how often, how much) | Ours are lower, not compared |
| Behaviour on today's public network | Not tested for this release |

## Settled: the upload notice

WinPy 0.1 serves a file only after its primary sends "start upload" (`0x1FD6`). Our primary
sends that only when a downloader asks for a push. We checked who is right:

| Evidence | Says |
| --- | --- |
| [WinMXWorld, transfer management][transfer] (2009), text | Lists `0x1FD6`, gives no order |
| The [diagram][map] on that page | `1FD6` follows `1F4A`, and `1F4A` is sent "If Port 0000 Indicated" |
| Specification 05, with captured bytes of two original clients | A normal download is `1F41`, `1FB8`, `1F68`, `1FC2`. No `1FD6` |
| Test without IronMX: WinPy as guest of a wpnp primary | WinPy refuses to serve there too |

Our primary is right and unchanged. The error was in our own test relay, which always sent
the message. It now does so only in the test with WinPy. The desktop never depended on it.

## Specification files

They belong to the pinned commit above, which was still the newest one on 26 December 2026.
Any later version has to be compared with these values before it is used.

```text
ab3426e4bd06e31d371b43224609fb54074b8a6fe6e5a31c50d2d88ec95a51ed  00-conventions.md
e17eac56e40c19fbf528a244648c6889ab694507a6a8fb9b9435489cd4716dad  01-crypto.md
90bad0af42c9b39036bcb85ca2362d6f92d08fda31bb3d2b94d1542a1683d6bc  02-peer-cache.md
390417df98179e2458a641ee9dc107f40ca67d159d835d8fb62dad62c8b08059  03-secondary.md
1d7dbb0554e2d81069ec0f450cf7a65d838c3242b8ac78489cbf6f610c39bb48  04-primary.md
b99a389b093aabacb09043f7617c5aadf65fd7b19ee52bedcf87d6999b340d0b  05-transfer.md
c9b7c3d882ceb68d6912dee41493457b390b2f71ea47791934c6d65674ef85eb  06-chat.md
```

The data and test vectors IronMX takes from the same commit (`docs/spec/data` and `docs/spec/vectors`):

```text
2f9ec145593fbce4c28522a327a2251644e5a70f971096afb35e86099fbff523  data/udp-cipher-tables.hex
1d3c159f407f26deb49ae2b8f698f53de2433a80f8f2d45effba6533978ec3f9  vectors/primary.json
6f88e6ade0cd3f9f5e1f00a748ea2172b974f397622117d107cde23d60dcebbb  vectors/crypto.json
a0dd7ff9508a49cd2ceaac97703dec66ffe1e8b1adeba1f81320b4c7e8c49360  vectors/peer-cache.json
```

## Licence and attribution

Checked in the pinned copy:

- `LICENSE-MIT` and `LICENSE-APACHE` are both present and complete. `Cargo.toml` and every
  part of the program say `MIT OR Apache-2.0`. There is no separate licence for `docs/spec`,
  so the licence of the repository applies. There is no `NOTICE` file.
- The only copyright line is "Copyright (c) 2026 Gianluca Boiano".
- We use it under MIT, which is compatible with GPL-3.0-or-later. MIT asks for the
  copyright line and the licence text. Both are in [THIRD_PARTY.md](../THIRD_PARTY.md), which
  every package installs. The source files name the origin.

What this check cannot answer: a licence covers what its author may license. Whether facts
found by disassembly may be published and used this way is a legal question that differs by
country. Somebody independent has to look at it. We are not lawyers.

## Status

- The primary connection is experimental. It was written and tested in isolated networks on the basis above.
- **No independent legal review** of the specification's origin has been made yet.

The specification is published, with a free licence, and contains no code. But its facts
were partly found by disassembling WinMX, which we declined to do ourselves.
If that ever has to be undone, removing the module `wpn_primary` and its page returns IronMX to a
secondary client and touches nothing else.

[wpnp]: https://github.com/M0Rf30/wpnp
[go]: https://pkg.go.dev/github.com/WinMX/wpnp-crypto-go
[world]: https://www.winmxworld.com/tutorials/ourmx_wpn_protocol_secondary.html
[transfer]: https://www.winmxworld.com/tutorials/secondary_file_transfer_management.html
[map]: https://www.winmxworld.com/images/file_management_map.png
