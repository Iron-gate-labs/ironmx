#pragma once

#include "ironmx/opennap.h"
#include "ironmx/port_mapper.h"
#include "ironmx/settings.h"
#include "ironmx/share_index.h"
#include "ironmx/wpn_hub.h"
#include "ironmx/winmx_chat.h"
#include "ironmx/wpn_primary.h"
#include "ironmx/wpn_secondary.h"

#include <atomic>
#include <chrono>
#include <deque>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

// One person on one network. Two people with the same name on different
// networks are never treated as the same person.
struct Peer {
    std::int64_t server = 0;  // Zero is the WinMX Peer Network, otherwise an OpenNap profile.
    std::string name, id;     // id is the WinMX network address that messages and browsing need.
    bool winmx() const { return server == 0; }
    bool reachable() const { return server || !id.empty(); }
    std::string key() const;
    bool operator==(const Peer &other) const { return key() == other.key(); }
};

struct Hit {
    Peer peer;
    std::string path, hash;
    std::uint64_t size = 0;
    int line = -1;
    ironmx::MediaInfo media;
    std::string status;
};

struct Listing {
    std::int64_t server = 0;
    std::string token; // The full channel name.
    unsigned users = 0, capacity = 0;
    std::string topic;
    std::optional<ironmx::WinMxRoomEndpoint> local;
};

struct DownloadItem { std::int64_t server = 0; ironmx::WpnDownloadRow row; };
struct UploadItem { std::int64_t server = 0; ironmx::WpnUploadRow row; };

struct Contact {
    Peer peer;
    bool permanent = false;
    int online = -1; // -1 when not yet known.
    bool operator==(const Contact &o) const { return peer == o.peer; }
};

// Everything the pages show and do, without any windows. Main thread only.
class Client {
public:
    explicit Client(std::filesystem::path directory);
    ~Client();

    ironmx::Settings settings;
    const std::filesystem::path directory;

    void poll();       // Several times each second.
    void closePort() // Takes our entries off the router, before the program ends.
    {
        mapper.reset();
        if (releasing.valid())
            releasing.wait();
    }
    void reload();     // After settings changed.

    // WinMX Peer Network.
    enum class Link { Offline, Working, Online };
    void connectWinMx();
    void noteChat(const std::string &text) const { writeLog("chat-log.txt", {text}, 512 * 1024); } // Reasons and counts. No names, addresses or words.
    void disconnectWinMx(const std::string &reason = "by the user."); // The reason is for the log.
    // The emergency stop: every connection, every transfer, the incoming port and our entries on
    // the router. The caller closes the channels. Nothing starts again before the user connects.
    void stopAll();
    std::string stopText() const { return stopped; } // How far that got. Empty while things may run.
    // A channel hosted here, announced by our own primary connection.
    std::optional<ironmx::RoomSelf> roomSelf() const; // Nothing while it cannot be announced.
    void announceRoom(std::optional<ironmx::PrimaryRoom> room, ironmx::DataPort::Sessions calls = {});
    // Why a primary connection is not possible with these settings. Empty when it is.
    static std::string primaryProblem(const ironmx::WpnProfilePreferences &profile);
    // While this is a primary connection. Everything in it was counted.
    std::optional<ironmx::PrimaryStatus> primaryStatus() const;
    // Why the connection is a secondary one although the user asked for the other.
    std::string primaryTrouble() const { return primaryRefused; }
    bool primaryCutOff() const; // Nobody gets through to our UDP port.
    Link link() const;
    bool linkWanted() const { return wanted; }
    std::string linkText() const;
    std::string assignedName() const;
    std::uint64_t secondsOnline() const;
    ironmx::ResolvedRoom resolveRoom(const std::string &typed) const;

    // OpenNap and SlavaNap.
    struct Server {
        ironmx::ServerProfile profile;
        std::unique_ptr<ironmx::OpenNapSession> session;
        ironmx::ConnectionState state = ironmx::ConnectionState::Offline;
        std::string detail, statistics, version;
        std::deque<std::string> log;
        std::set<std::string> rooms; // Lower case names of joined channels.
    };
    std::map<std::int64_t, Server> &servers() { return naps; }
    void reloadServers();
    bool connectServer(std::int64_t id, const std::string &password);
    void disconnectServer(std::int64_t id);
    bool serverOnline(std::int64_t id) const;
    bool anyOnline() const;
    std::string networkName(std::int64_t server) const;

    // Search and browse.
    std::uint32_t search(const std::string &keywords, unsigned mode, std::int64_t network); // -1 is every network.
    void stopSearch(std::uint32_t id);
    bool browse(const Peer &peer);
    void stopBrowse(const Peer &peer);

    // Transfers.
    bool download(const Hit &hit, std::string &problem);
    bool addSource(std::int64_t group, const Hit &hit);
    enum class Known { No, Incomplete, Addable, Running, Complete };
    Known known(const Hit &hit) const;
    std::filesystem::path incomingFolder() const;
    std::vector<DownloadItem> downloads() const;
    std::vector<UploadItem> uploads() const;
    void retry(std::int64_t group);
    void removeSource(std::int64_t group, std::int64_t source) { hub.removeSource(group, source); }
    void retrySource(std::int64_t group, std::int64_t source, bool enterQueue);
    void cancel(std::int64_t group);
    bool clearDownload(std::int64_t group);
    bool deleteDownload(std::int64_t group);
    void clearCompleted();
    void loadIncomplete();
    void findSources(std::int64_t group);
    void setAutomatic(std::int64_t group, unsigned minutes, unsigned queue);
    void startUpload(const UploadItem &item);
    void cancelUpload(const UploadItem &item);
    void clearUpload(const UploadItem &item);
    void clearUploads(bool completeOnly);
    bool transferring() const;

    // Sharing. Nothing is offered until sharing is switched on.
    bool sharing() const { return offered; }
    void setSharing(bool enabled);
    void refreshShares();
    void announceAgain() { republish = true; }
    bool indexing() const { return indexer.valid(); }
    const ironmx::ShareIndex *shares() const { return library.get(); }
    std::uint64_t sharesVersion() const { return shareVersion; } // Goes up when the index has changed.
    std::string sharingText() const;   // What is in the index.
    std::string announcedText() const; // What the networks know of it.
    struct Announce { std::size_t winmx = ironmx::defaultAnnounced, opennap = ironmx::defaultAnnounced; };
    static Announce announceLimits(const ironmx::Settings &settings);
    static bool largeFiles(const ironmx::Settings &settings, std::int64_t server); // An OpenNap server that takes 4 GB and more.

    // People.
    std::vector<Contact> contacts() const { return hotlist; }
    void addContact(const Peer &peer, bool permanent);
    void removeContact(const Peer &peer);
    void whois(const Peer &peer);
    bool sendPrivate(const Peer &peer, const std::string &text);
    bool ignored(const Peer &peer) const;
    void setIgnored(const Peer &peer, bool value);
    struct Ignored { std::string scope, name; Peer peer; };
    std::vector<Ignored> ignoredUsers() const;
    void listRooms();
    bool canListRooms() const;

    std::shared_ptr<ironmx::DataPort> dataPort() const { return port; }
    std::string portProblem() const { return portTrouble; }
    // Reachable only after somebody on the Internet really connected.
    enum class Incoming { Reachable, Firewalled, Unverified };
    Incoming incomingTcp() const;
    Incoming incomingUdp() const;
    ironmx::PortMapper::Status forwarding() const { return mapper ? mapper->status() : ironmx::PortMapper::Status{}; }
    bool loopback() const { return loopbackPort != 0; }

    // Each has one listener.
    std::function<void(std::uint32_t, const Hit &)> onHit;
    std::function<void(std::uint32_t, const std::string &)> onSearchNote;
    std::function<void(const Hit &)> onBrowseHit;
    std::function<void(const Peer &, const std::string &)> onBrowseEnd;
    std::function<void(const Listing &)> onListing;
    std::function<void(const Peer &, const std::string &text, bool own)> onPrivate;
    std::function<void(const Peer &, const std::string &text)> onPrivateNote;
    std::function<void(const Peer &, const std::string &text, bool ok)> onWhois;
    std::function<void(std::int64_t, const ironmx::NapEvent &)> onRoomEvent;
    std::function<void(const std::string &)> onNotice;
    std::function<void()> onContacts, onShares, onIgnored, onNetworks;
    std::function<bool()> onPublicPrimary; // Asks before we join the public network as a primary user.

private:
    using Clock = std::chrono::steady_clock;
    struct NapDownload {
        std::int64_t server = 0;
        ironmx::WpnDownloadRow row;
        bool wantedAgain = false;
        Clock::time_point retryAt{};
    };
    struct NapUpload { ironmx::WpnUploadRow row; };

    ironmx::WpnSecondary session; // Our own, also when we are a primary user ourselves.
    std::unique_ptr<ironmx::WpnPrimary> primary;
    std::string primaryRefused;
    Clock::time_point linkedAt{}, logNext{}, oddNext{};
    std::set<std::pair<bool, std::int64_t>> finished; // Transfers already in the log. True is an upload.
    bool agreed = false, warned = false; // To a public primary connection, for this connection only.
    ironmx::WpnHub hub;
    ironmx::TransferPreferences preferences;
    std::shared_ptr<ironmx::DataPort> port;
    std::string portTrouble;
    std::uint16_t loopbackPort = 0;
    std::unique_ptr<ironmx::PortMapper> mapper; // Exists once the user allowed it.
    std::future<bool> releasing;                // Its entries are being taken off the router.
    std::string stopped;
    void resume(); // The user wants to connect again.
    ironmx::WpnProfilePreferences incoming;     // As last saved.
    std::string forwardingSeen;
    std::uint16_t given = 0, announced = 0;     // To the networks, and at the WinMX login.
    Clock::time_point settleUntil{}, differsSince{};

    bool wanted = false, wasOnline = false;
    unsigned failures = 0;
    std::string trouble;
    std::uint64_t sessionId = 0;
    Clock::time_point onlineSince{}, retryAt{};
    std::future<ironmx::WpnBlocklist> loading;
    std::atomic_bool cancelLoading{false};
    std::shared_ptr<const ironmx::WpnBlocklist> rules;
    std::vector<Listing> listed;

    std::map<std::int64_t, Server> naps;
    std::map<std::int64_t, NapDownload> napDownloads;
    std::map<std::pair<std::int64_t, std::uint64_t>, NapUpload> napUploads;

    std::uint32_t nextSearch = 0;
    std::set<std::uint32_t> searches;
    std::deque<Peer> browses; // The front one is running on WinMX.
    Clock::time_point browseSince{};

    bool offered = false, republish = false;
    std::shared_ptr<ironmx::ShareIndex> library; // Null when it could not be opened.
    ironmx::ShareIndex::Progress reading;
    std::atomic<bool> indexChanged{false};
    std::uint64_t shareVersion = 0;
    Clock::time_point shareShown{};
    std::future<bool> indexer;
    bool indexAgain = false;
    Announce announce;
    std::size_t announcedOnWinMx() const;

    std::vector<Contact> hotlist;
    std::set<std::string> asked; // Whois requests a person made.
    std::size_t presenceAt = 0;
    Clock::time_point presenceNext{};
    std::set<std::string> refusedNames;

    void openPort();
    void forwardPorts();
    void announcePort();
    bool settling() const; // The router has not answered yet.
    void login();
    void enter(ironmx::WpnBlocklist list);
    bool startPrimary(const ironmx::WpnProfilePreferences &profile, const ironmx::WpnBlocklist &list);
    void watchPrimary();
    void noteTransfers(bool first);
    bool keepsLog() const;
    void writeLog(const char *name, const std::vector<std::string> &lines, std::uintmax_t most) const;
    void stopPrimary(const std::string &reason);
    void logPrimary(const std::string &extra = {});
    void writePrimaryLog(const std::vector<std::string> &lines) const;
    void tally(); // Tests compare what a primary and a secondary connection find.
    struct Tally { Clock::time_point at; bool primary = false; std::size_t files = 0; std::set<std::string> users, primaries; };
    std::map<std::uint32_t, Tally> tallies;
    std::optional<Clock::time_point> listAsked;
    void fail(const std::string &text);
    void online();
    void offline();
    void nextBrowse();
    void handle(const ironmx::SecondaryEvent &event);
    void handle(Server &server, const ironmx::NapEvent &event);
    void publish();
    void loadContacts();
    void saveContacts();
    void loadIgnored();
    void note(const std::string &text) { if (onNotice) onNotice(text); }
};

ironmx::TransferPhase phaseOf(ironmx::TransferState state);
std::string leafName(const std::string &path); // After the last separator, as wire bytes.
bool hasDigits(const std::string &name);       // Ends in the three digits that WinMX names have.
std::string randomDigits();
bool roomToken(const std::string &text);       // Name_ followed by twelve hexadecimal digits.
std::string roomStem(const std::string &token);
