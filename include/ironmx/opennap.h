#pragma once

#include "ironmx/data_port.h"
#include "ironmx/server_profiles.h"
#include "ironmx/share_library.h"

#include <chrono>
#include <filesystem>
#include <memory>
#include <optional>

namespace ironmx {

class ShareIndex;

enum class NapFeature { Statistics, Search, Browse, Channels, Presence, HashSources, DirectDownload, SlavaSearchMetadata };
enum class FeatureSupport { Unknown, Supported, Unsupported };

struct NapSearch {
    std::string id;
    std::string keywords;
    bool anyMedia = false;
    unsigned limit = 100;
    bool slavaMetadata = false;
};

struct NapHit {
    std::string requestId;
    FileIdentity identity;
    std::uint64_t size = 0;
    std::string remoteQueue;
    std::string clientSoftware;
    MediaInfo media;
    int lineType = -1;
};

struct NapEvent {
    enum class Kind {
        State, Notice, Motd, Version, Statistics, ResultsStarted, SearchHit, SearchDone, BrowseHit, BrowseDone,
        Channel, ChannelsDone, Joined, Parted, Topic, UserJoined, UserLeft, UsersDone,
        PublicMessage, PrivateMessage, Presence, WatchAccepted, WatchRejected,
        HashSource, HashSourcesDone, Transfer, Upload, Whois, Action
    };
    explicit NapEvent(Kind type, std::string subject = {}, std::string sender = {}, std::string text = {})
        : kind(type), target(std::move(subject)), peer(std::move(sender)), message(std::move(text)) {}

    Kind kind;
    std::string target;
    std::string peer;
    std::string message;
    std::optional<NapHit> hit;
    std::uint64_t count = 0;
    std::uint64_t files = 0;
    std::uint64_t gigabytes = 0;
    std::uint64_t totalBytes = 0;
    std::uint64_t bytesPerSecond = 0;
    std::uint64_t transferId = 0;
    bool flag = false;
    SessionStatus status;
    std::int64_t groupId = 0;
    int lineType = -1;
    TransferState transferState = TransferState::Queued;
};

struct NapConnectOptions {
    std::string username;
    std::string password;
    unsigned reconnectAttempts = 0;
    bool loopbackOnly = false;
    std::chrono::milliseconds timeout = std::chrono::seconds(12);
    std::vector<std::string> watches;
    unsigned lineType = 0;
};

// A session owns one network worker. Methods and event draining are called
// from the owning thread. Events carry no references into the worker.
class OpenNapSession final : public OpenNapAdapter, public SearchCapability,
                             public ChatCapability, public RoomsCapability,
                             public SourceDiscoveryCapability, public DownloadQueueCapability {
public:
    explicit OpenNapSession(std::int64_t profileId = 0, std::filesystem::path profileDirectory = {});
    ~OpenNapSession() override;
    bool connectTo(const Endpoint &endpoint) override;
    bool connectTo(const Endpoint &endpoint, NapConnectOptions options);
    void disconnect() override;
    SessionStatus status() const override;
    std::vector<NapEvent> drainEvents();
    FeatureSupport support(NapFeature feature) const;

    SearchCapability *search() override { return this; }
    ChatCapability *chat() override { return this; }
    RoomsCapability *rooms() override { return this; }
    SourceDiscoveryCapability *sourceDiscovery() override { return this; }
    DownloadQueueCapability *downloadQueue() override { return this; }
    bool search(const std::string &id, const std::string &query) override;
    bool search(const NapSearch &request);
    bool browse(const std::string &peer);
    bool listChannels();
    bool requestStatistics();
    bool joinRoom(const std::string &room) override;
    bool leaveRoom(const std::string &room) override;
    bool sendMessage(const std::string &room, const std::string &message) override;
    bool sendPrivate(const std::string &peer, const std::string &message);
    bool watch(const std::string &peer, bool enabled);
    bool findSources(const std::string &legacyHash, std::uint64_t size) override;
    bool startDownload(std::int64_t groupId) override;
    // Skip the direct attempt. startDownload() already falls back to this.
    bool startPushDownload(std::int64_t groupId);
    void cancelDownload(std::int64_t groupId);
    // Announces these files, at most maxAnnounced, and withdraws the others. Files larger than
    // "largest" stay out, because the server would show them with a wrong size.
    bool publishLibrary(std::vector<SharedFile> files, std::uint64_t largest = openNapSizeLimit);
    bool publishLibrary(std::shared_ptr<const ShareIndex> library, std::size_t limit, std::uint64_t largest = openNapSizeLimit);
    std::size_t announcedFiles() const; // What the server has, or will have shortly.
    bool unpublishLibrary();
    void cancelUpload(std::uint64_t transferId = 0);
    void startUpload(std::uint64_t transferId); // Ahead of the queue.
    void setTransferPreferences(const TransferPreferences &preferences);
    // Set before connecting. Null means that nobody can connect to us.
    void setDataPort(std::shared_ptr<DataPort> port);
    void setRules(std::shared_ptr<const WpnBlocklist> rules);
    void setRefused(std::vector<std::string> users);
    bool whois(const std::string &peer);
    bool sendAction(const std::string &room, const std::string &message);
    void pauseDownload(std::int64_t groupId = 0) override;
    static bool validToken(const std::string &value);

private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};

} // namespace ironmx
