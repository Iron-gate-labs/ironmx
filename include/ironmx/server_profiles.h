#pragma once

#include "ironmx/protocol_adapter.h"

#include <iosfwd>
#include <optional>
#include <string>
#include <vector>

namespace ironmx {

struct ServerProfile {
    std::int64_t id = 0;
    Endpoint endpoint;
    std::string network;
    std::string username;
    bool autoConnect = false;
    unsigned reconnectAttempts = 0;
    std::string wsxType;
    std::string wsxExtra;
};

struct WsxImport {
    std::vector<ServerProfile> profiles;
    unsigned skipped = 0;
};

struct ServerDirectoryDetails {
    std::string description, website, verifiedDate, status, requirements, aliases, source;
};

ServerDirectoryDetails directoryDetails(const ServerProfile &profile);
WsxImport readWsx(std::istream &input, bool directoryArchive = false);
void writeWsx(std::ostream &output, const std::vector<ServerProfile> &profiles);

struct ByteRange {
    std::uint64_t begin = 0;
    std::uint64_t end = 0; // Exclusive.
};

struct FileIdentity {
    std::string protocol;
    std::int64_t serverId = 0;
    std::string peer;
    std::string remotePath;
    std::string legacyHash;
};

struct TransferGroup {
    std::int64_t id = 0;
    std::string destination;
    std::uint64_t size = 0;
    std::string integritySha256;
    std::vector<ByteRange> completed;
    bool wpnPushOnly = false;
    std::string approvedLegacyWpnHash; // Explicit opt-in, never a cryptographic digest.
};

enum class TransferState { Queued, Connecting, Receiving, Paused, Complete, Failed, Mismatch, Cancelled, Sending };

struct TransferSource {
    std::int64_t id = 0;
    std::int64_t groupId = 0;
    FileIdentity identity;
    std::uint64_t offset = 0;
    std::optional<std::uint64_t> end;
    TransferState state = TransferState::Queued;
};

struct TransferEntry {
    TransferGroup group;
    std::vector<TransferSource> sources;
};

} // namespace ironmx
