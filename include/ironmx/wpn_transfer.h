#pragma once

#include "ironmx/data_port.h"
#include "ironmx/server_profiles.h"
#include "ironmx/share_library.h"

#include <atomic>
#include <filesystem>
#include <functional>

namespace ironmx {

// A source that is ready to exchange bytes. Either dial its negotiated address,
// or continue on a connection the peer opened to our data port.
struct WpnLink {
    std::int64_t sourceId = 0;
    std::optional<Endpoint> dial;
    std::optional<NativeSocket> socket;
    std::string localName;
    bool oneAtATime = false; // This peer failed when several requests were waiting.
};

struct WpnTransferLimits {
    unsigned incomingKiB = 0; // This download only. The global limit also applies.
    unsigned sources = 2;
    unsigned sourcesPerPeer = 1;
    // Polled for newly negotiated links. Without it, only stored loopback routes
    // are used. A stored address alone never authorizes an external connection.
    std::function<std::vector<WpnLink>()> links;
};

struct WpnTransferProgress {
    std::int64_t sourceId = 0;
    TransferState state = TransferState::Queued;
    std::uint64_t bytes = 0; // Moved by this source or upload in this run.
    std::uint64_t total = 0;
    std::uint64_t completed = 0; // Verified position of the whole download.
    std::string detail;
    bool askOneAtATime = false; // The source failed in a way that oneAtATime may avoid.
};

using WpnProgress = std::function<void(const WpnTransferProgress &)>;

// Blocking operations for worker threads.
bool runWpnGroup(const std::filesystem::path &profile, std::int64_t groupId,
                 WpnTransferLimits limits, const std::atomic<bool> &cancel, WpnProgress progress);

// Serve a request the data port already matched to this file. Takes the socket.
// Returns true when the peer read through to the end of the file.
bool serveWpnSocket(NativeSocket socket, SharedFile file, unsigned outgoingKiB,
                    const std::atomic<bool> &cancel, WpnProgress progress);
// Dial a downloader that asked for the file. External peers must be approved.
bool pushWpnFile(Endpoint peer, std::string uploader, SharedFile file, unsigned outgoingKiB,
                 const std::atomic<bool> &cancel, std::optional<Endpoint> approved = {},
                 WpnProgress progress = {});

// Loopback console helpers built on the same data port.
void serveWpnFile(Endpoint bind, std::string requester, SharedFile file, unsigned outgoingKiB,
                  const std::atomic<bool> &cancel, std::function<void(std::uint16_t)> listening,
                  WpnProgress progress = {});
bool receiveWpnPush(const std::filesystem::path &profile, std::int64_t groupId, Endpoint bind,
                    unsigned incomingKiB, const std::atomic<bool> &cancel, WpnProgress progress,
                    std::function<void(std::uint16_t)> listening);

} // namespace ironmx
