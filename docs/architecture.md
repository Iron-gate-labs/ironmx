# IronMX architecture

## Core and frontends

`libironmx.a` is C++17, standalone Asio, SQLite and the standard library. The desktop owns workspace navigation, presentation, fixture data and platform profile discovery. The headless program accepts an explicit profile directory and runs without GUI libraries. Linux desktop packaging installs the executable, desktop entry and icon. Windows, macOS and BSD remain portability targets.

Each OpenNap session owns one Asio worker. Its internal `TcpStream` contract separates protocol handling from byte transport. An owner-thread UI submits commands and drains typed events with a timer. Connection attempts, partial frames, replies and data sockets have deadlines. Cancellation invalidates the old transport and closes the data socket. Retries must be explicitly configured, use bounded exponential delay and stop on authentication rejection or protocol errors. Only loopback-restricted sessions may retry automatically.

OpenNap frames are little-endian length followed by type. Payloads are capped at 2048 bytes. WPN uses type followed by length and has its own codec and documented vectors. Search, browse and hash lookup share one outstanding result lane because the server does not echo a client request ID. A timed-out untagged request forces a clean disconnect. Optional server statistics lack a request ID and their absence does not disconnect the session. Server capabilities start unknown and become supported on observed responses. OpenNap and SlavaNap version announcements gate their documented any-media query extension.

## Profiles and consent

Server profiles are keyed by normalized hostname, port and case-insensitive account. SQLite holds preferences, profile settings, watched nicknames and transfer state. Existing Sprint 001 preferences remain readable. Imported WSX entries retain unknown lines within a network group and keep the default encryption requirement. A password is supplied at connection time and is absent from SQLite, WSX and logs. Server messages and chat transcripts remain in memory. The only automatic connection offer is for an explicitly enabled loopback profile and still asks for credentials and consent.

`RequireEncryption` rejects OpenNap before dialing. A successful legacy connection reports `Unencrypted`. The app opens an OpenNap data listener only for explicit loopback direct publication or a requested push download. It does not share folders automatically, accept unsolicited incoming file data, discover WPN caches or implement primary mechanisms. The core retains independent contracts for the deferred protocols. WinMX 3.31 and 3.53 chat have separate post-handshake contracts.

## Transfer model

The queue stores a transfer group, its destination and whole-file integrity identifier separately from each source's protocol, profile, peer, remote path and legacy identifier. Source rows carry state, offset and optional exclusive end. Completed byte ranges have their own table. The active OpenNap writer commits a contiguous prefix and uses one direct source. Adding another source through the storage contract requires a matching independently verified SHA-256 supplied by the caller. OpenNap's legacy identifier and size can suggest candidates without authorizing grouping. The sprint does not compute or verify the group SHA-256 during OpenNap execution.

OpenNap data connects only to IPv4 loopback when the control session itself is loopback. Explicitly published snapshots are admission sources for direct and push uploads. Upload tickets are bounded and paired with server offers. A single worker-owned upload and download slot per profile share a process-wide payload pacer. Resume requests an offset slightly before the persisted prefix and compares the trailing overlap before appending. Size, identifier, overlap and excess-byte checks detect several mismatch cases. A legacy transfer still lacks cryptographic payload authentication. A completed staging file is published with a same-filesystem hard link, which prevents replacing an existing destination. The current executor requires hard-link support and can leave a staging lock after process termination. A process crash between publication and SQLite commit may require an operator to reconcile the queue with the completed destination.

Segmented scheduling, cross-network content identification and WinMX automation remain future work. Staging uses portable filesystem APIs and assumes a private destination directory. No Testament source or Iron Gate Core dependency entered the build.

## WinMX frame fixture

Sprint 003 adds a separate worker-backed host and client for the published post-handshake room messages. It uses the existing WPN frame codec, a 4 KiB room body cap, bounded per-peer send queues, join and incomplete-frame deadlines, and loopback-only sockets. The fixture has no transparent fallback from a native connection. The desktop keeps OpenNap and fixture rooms under different network tabs and uses separate SQLite scopes for local ignores and optional history.

## Primary connections

`WpnPrimary` is a separate engine with its own thread, UDP socket and limits. The user's own searches, shares and messages stay in the unchanged `WpnSecondary`, which logs in to the local engine over a private loopback socket like any other guest. Removing the engine leaves the secondary as it was. Connections from outside arrive through the shared `DataPort`, which tells transfers from logins by the first bytes. `TestNetwork` limits a whole process to reserved addresses. Without it the engine refuses to start, unless the build option `IRONMX_PUBLIC_PRIMARY` is set. A listed channel has no port of its own: the engine recognises its callers by their key and hands them to the channel host. See [provenance](primary-provenance.md).
