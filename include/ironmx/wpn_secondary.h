#pragma once

#include "ironmx/data_port.h"
#include "ironmx/legacy_frame.h"
#include "ironmx/wpn_blocklist.h"
#include "ironmx/share_library.h"

#include <memory>
#include <vector>

namespace ironmx {

bool publicWpnDataRoute(const Endpoint &endpoint);

// Body of a 0x1771 search: its number, the slowest line, the kind of file, the words and
// an empty second text. Empty when the words are unusable.
std::string wpnKeywordSearchBody(std::uint32_t id, std::uint16_t fileType, std::string_view keywords);

struct SecondaryConfig {
    Endpoint endpoint;
    std::string nickname;
    std::uint16_t lineType = 0;
    std::uint16_t incomingPort = 0;
    unsigned reconnectAttempts = 0;
    std::vector<Endpoint> caches;
    std::optional<Endpoint> qualificationPeer;
    bool inspectCache = false;
    unsigned offerLimit = 0;
    bool community = false;
};

struct SecondaryStats {
    enum class State { Offline, Dialing, Handshake, LoggingIn, Online };
    State state = State::Offline;
    std::string diagnostic;
    std::string assignedName;
    std::uint64_t receivedBytes = 0;
    std::uint64_t sentBytes = 0;
    std::uint64_t receivedFrames = 0;
    std::uint64_t sentFrames = 0;
    std::uint64_t sessionId = 0;
    std::uint16_t incomingPort = 0;
    bool retryScheduled = false;
    std::string peer;
    std::string cacheSummary;
    std::optional<std::vector<Endpoint>> cacheInspection;
    std::vector<std::uint16_t> frameTypes;
    bool community = false;
    unsigned refreshes = 0, otherAddress = 0, otherName = 0;
    Endpoint primary;
    std::uint16_t lineType = 0;
};

struct SecondaryEvent {
    enum class Kind { SearchHit, BrowseEntry, BrowseEnd, BrowseError, Room, Notice, DownloadReady, DownloadQueued, DownloadFailed, UploadRequested, UploadReady, Whois, WhoisFailed, PrivateMessage, PrivateReceipt, UploadFailed };
    Kind kind;
    std::string user, peerId, path, legacyHash, text;
    std::uint32_t searchId = 0;
    std::uint64_t size = 0;
    std::uint32_t users = 0, capacity = 0;
    std::optional<std::uint16_t> queuePosition;
    std::optional<WinMxRoomEndpoint> localRoom;
    std::optional<Endpoint> dataEndpoint;
    std::string localUser;
    std::string metadata;
    bool incomingRequested = false; // The uploader cannot accept connections.
    bool enterQueue = false;        // An upload request that will wait for a slot.
    // Values the network supplied. Zero or -1 means it did not.
    int lineType = -1;
    std::uint32_t bitrate = 0, frequency = 0, seconds = 0;
};

class ShareIndex;

struct WpnShareRecord {
    std::string wireName, legacyHash;
    std::uint32_t size = 0;
    MediaInfo media = {};
};

std::optional<WinMxRoomEndpoint> communityRoom(const std::string &token,
    std::shared_ptr<const WpnBlocklist> rules, std::string nickname);
std::vector<WpnShareRecord> prepareWpnShares(const SharedIndex &index);
std::optional<std::vector<Endpoint>> parseWpnCaches(std::string_view list);

class WpnSecondary {
public:
    WpnSecondary();
    ~WpnSecondary();

    // Supply a manual endpoint or a list of loopback caches.
    bool connect(SecondaryConfig config);
    // Community login advertises only the port it is given. Publishing files is
    // a separate call. Recovery consumes only unused offers.
    bool connectCommunity(std::string nickname, std::uint16_t lineType, WpnBlocklist rules, std::uint16_t dataPort = 0);
    // Uses a connection to a primary user on this computer, see WpnPrimary::attach. Owns the
    // socket in any case.
    bool connectPrimary(NativeSocket socket, std::string nickname, std::uint16_t lineType, WpnBlocklist rules,
                        std::uint16_t dataPort = 0);
    // Upload slots reported to other users. Takes effect at login and on the next refresh.
    void setSlots(unsigned open, unsigned all);
    void setBlocklist(WpnBlocklist list);
    bool qualifyCaches(std::vector<Endpoint> caches, std::optional<Endpoint> peer, std::string nickname,
                       unsigned offerLimit = 0);
    bool qualify(Endpoint cache, std::optional<Endpoint> peer, std::string nickname);
    bool reconnect();
    void disconnect();
    SecondaryStats stats() const;
    std::vector<SecondaryEvent> drain();

    bool search(std::uint32_t id, std::string keywords, std::uint16_t fileType = 0);
    bool searchHash(std::uint32_t id, std::string networkHash, std::uint16_t fileType = 0);
    bool whois(std::string peerId, std::string user);
    bool sendPrivateMessage(std::string peerId, std::string user, std::string text, std::uint64_t sessionId = 0);
    bool stopSearch(std::uint32_t id);
    bool browse(std::string peerId, std::string user);
    bool stopBrowse(std::string peerId, std::string user);
    bool listRooms();
    bool requestDownload(std::string peerId, std::string user, std::string file, bool enterQueue);
    bool requestPush(std::string peerId, std::string user, std::string file, std::uint64_t sessionId = 0);
    // Announces these files, and withdraws the ones that are not among them. Only differences
    // to the last call are sent.
    bool publish(std::vector<WpnShareRecord> files, std::uint64_t sessionId);
    // The first files of a library, at most "limit". Everybody may ask for the other ones as
    // well. With a limit of zero nothing is announced, for a primary user who has the library
    // itself, see WpnPrimary::setLibrary. Null withdraws everything.
    bool publish(std::shared_ptr<const ShareIndex> library, std::size_t limit, std::uint64_t sessionId);
    bool confirmUpload(std::string peerId, std::string user, std::string file, std::uint64_t sessionId = 0);
    bool reportUploadQueue(std::string peerId, std::string user, std::string file, std::uint16_t position,
                           std::uint64_t sessionId = 0);
    enum class UploadRejection { NotShared = 1, Busy = 2 };
    bool rejectUpload(std::string peerId, std::string user, std::string file, std::uint16_t position,
                      UploadRejection reason, std::uint64_t sessionId = 0);

private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};

} // namespace ironmx
