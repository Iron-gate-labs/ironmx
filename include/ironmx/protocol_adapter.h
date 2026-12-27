#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace ironmx {

enum class ConnectionState { Offline, Connecting, Connected, Failed };
enum class ConnectionSecurity { Unknown, Unencrypted, Encrypted };
enum class EncryptionPolicy { RequireEncryption, AllowUnencrypted };

struct Endpoint {
    std::string host;
    std::uint16_t port = 0;
    EncryptionPolicy encryption = EncryptionPolicy::RequireEncryption;
    std::uint16_t udpPort = 0; // Optional advertised companion port, never a dial target.
};

struct SessionStatus {
    ConnectionState state = ConnectionState::Offline;
    ConnectionSecurity security = ConnectionSecurity::Unknown;
    std::string detail;
};

// Feature commands describe intent. Their bool result reports whether the
// command was queued locally; adapters report eventual results independently.
class SearchCapability {
public:
    virtual ~SearchCapability() = default;
    virtual bool search(const std::string &requestId, const std::string &query) = 0;
};

class ChatCapability {
public:
    virtual ~ChatCapability() = default;
    virtual bool sendMessage(const std::string &conversationId, const std::string &text) = 0;
};

class RoomsCapability {
public:
    virtual ~RoomsCapability() = default;
    virtual bool joinRoom(const std::string &roomId) = 0;
    virtual bool leaveRoom(const std::string &roomId) = 0;
};

class TransferCapability {
public:
    virtual ~TransferCapability() = default;
    virtual bool requestDownload(const std::string &sourceId, const std::string &destination) = 0;
    virtual bool acceptOffer(const std::string &offerId, const std::string &destination) = 0;
    virtual bool declineOffer(const std::string &offerId) = 0;
    virtual bool cancelTransfer(const std::string &transferId) = 0;
};

class SourceDiscoveryCapability {
public:
    virtual ~SourceDiscoveryCapability() = default;
    // Match a protocol-specific legacy identifier and expected byte count.
    // Returned sources are candidates, not proof of content equivalence.
    virtual bool findSources(const std::string &legacyHash, std::uint64_t size) = 0;
};

class DownloadQueueCapability {
public:
    virtual ~DownloadQueueCapability() = default;
    virtual bool startDownload(std::int64_t groupId) = 0;
    virtual void pauseDownload(std::int64_t groupId) = 0;
};

class SharingCapability {
public:
    virtual ~SharingCapability() = default;
    virtual bool publishFiles(const std::vector<std::string> &approvedFiles) = 0;
};

class ProtocolAdapter {
public:
    virtual ~ProtocolAdapter() = default;
    virtual std::string protocolId() const = 0;
    virtual SessionStatus status() const = 0;
    virtual void disconnect() = 0;

    // Borrowed interfaces stay valid for the lifetime of their adapter.
    // Null means unsupported. Commands also check current session readiness.
    virtual SearchCapability *search() { return nullptr; }
    virtual ChatCapability *chat() { return nullptr; }
    virtual RoomsCapability *rooms() { return nullptr; }
    virtual TransferCapability *transfers() { return nullptr; }
    virtual SharingCapability *sharing() { return nullptr; }
    virtual SourceDiscoveryCapability *sourceDiscovery() { return nullptr; }
    virtual DownloadQueueCapability *downloadQueue() { return nullptr; }
};

class ServerProtocolAdapter : public ProtocolAdapter {
public:
    // These commands follow an explicit user action. RequireEncryption must
    // fail closed if a verified encrypted transport cannot be established.
    virtual bool connectTo(const Endpoint &endpoint) = 0;
};

class WpnAdapter : public ProtocolAdapter {
public:
    std::string protocolId() const final { return std::string("wpn"); }
    virtual bool startNetwork(EncryptionPolicy encryption) = 0;
};

class OpenNapAdapter : public ServerProtocolAdapter {
public:
    std::string protocolId() const final { return std::string("opennap"); }
};

class IrcAdapter : public ServerProtocolAdapter {
public:
    std::string protocolId() const final { return std::string("irc"); }
};

class DirectConnectAdapter : public ServerProtocolAdapter {
public:
    std::string protocolId() const final { return std::string("direct-connect"); }
};

class SoulseekAdapter : public ServerProtocolAdapter {
public:
    std::string protocolId() const final { return std::string("soulseek"); }
};

class BitTorrentAdapter : public ProtocolAdapter {
public:
    std::string protocolId() const final { return std::string("bittorrent"); }
    virtual bool addTorrent(const std::string &metadataFileOrMagnet,
                            const std::string &destination, EncryptionPolicy encryption) = 0;
};

} // namespace ironmx
