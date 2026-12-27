#include "ironmx/legacy_frame.h"
#include "ironmx/opennap.h"
#include "ironmx/settings.h"
#include "ironmx/traffic.h"
#include "ironmx/wpn_secondary.h"

#include <algorithm>
#include <chrono>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <sstream>
#include <stdexcept>
#include <thread>

using namespace ironmx;
using namespace std::chrono_literals;
using Kind = NapEvent::Kind;

void require(bool condition, const char *label)
{
    if (!condition)
        throw std::runtime_error(label);
}

void codecs()
{
    std::istringstream labelled("Example-ISP   \t:192.0.2.4-192.0.2.8\r\nExample :192.0.2.9-192.0.2.9");
    const auto community = WpnBlocklist::read(labelled);
    require(community.size() == 1 && community.contains("192.0.2.9") &&
            !community.contains("192.0.2.3"), "Community Patch labelled intervals");
    std::istringstream cidr("127.0.0.1 # local\n192.0.2.0/25\n192.0.2.128 - 192.0.2.255\n");
    const auto blocked = WpnBlocklist::read(cidr);
    std::ostringstream cached;
    blocked.write(cached);
    std::istringstream reloaded(cached.str());
    require(blocked.size() == 2 && blocked.contains("localhost") && blocked.contains("192.0.2.129") &&
            !blocked.contains("192.0.3.0") && WpnBlocklist::read(reloaded).contains("192.0.2.255"),
            "WPN blocklist canonical intervals, membership and round trip");
    bool rejected = false;
    try {
        std::istringstream inverted("192.0.2.2-192.0.2.1");
        WpnBlocklist::read(inverted);
    } catch (const std::invalid_argument &) {
        rejected = true;
    }
    require(rejected, "Reversed WPN blocklist interval rejected");
    const auto publicRoute = [](const std::string &host, std::uint16_t port) {
        return publicWpnDataRoute({host, port, EncryptionPolicy::AllowUnencrypted});
    };
    require(!publicRoute("127.0.0.1", 6699) && !publicRoute("10.0.0.1", 6699) &&
            !publicRoute("169.254.169.254", 6699) && !publicRoute("example.com", 6699) &&
            !publicRoute("1.2.3.4", 443) && publicRoute("1.2.3.4", 6699), "WPN destination filters");
    // Storage only. Never dial the example peer.
    const auto profile = std::filesystem::temp_directory_path() /
        ("ironmx-route-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    if (!std::filesystem::create_directory(profile))
        throw std::runtime_error("Test profile already exists");
    {
        Settings state(profile);
        const auto directory = state.openNapDirectory();
        require(std::count_if(directory.begin(), directory.end(), [](const auto &p) {
            return !p.endpoint.host.empty() && !p.autoConnect && p.endpoint.encryption == EncryptionPolicy::RequireEncryption;
        }) == 394, "R07 candidates are initially offline");
        require(directory.size() == 680 && state.servers().empty(), "Historical names are separate from profiles");
        std::istringstream replacement("N: Test\nA: Example.org:8888\nN: Alias\nA: example.org.:8888\n");
        require(state.replaceOpenNapDirectory(replacement) == 1, "Directory endpoint deduplication");
        state.restoreOpenNapDirectory();
        require(state.openNapDirectory().size() == directory.size(), "Bundled directory restored");
        auto route = state.saveWpnRoute({"1.2.3.4", 6699, EncryptionPolicy::AllowUnencrypted}, "test1");
        require(state.servers().empty() && state.wpnRoute(route)->endpoint.host == "1.2.3.4",
                "WPN route round trip outside server manager");
        FileIdentity source{"wpn", route, "peer", "sample", std::string(32, 'a') + "04000000"};
        TransferGroup group;
        group.size = 4;
        group.destination = (profile / "sample").string();
        const auto id = state.queueTransfer(group, source);
        const auto row = state.transferQueue().at(0).sources.at(0).id;
        state.updateWpnSource(id, row, TransferState::Paused, {2, 4}, ByteRange{0, 2});
        source.serverId = state.saveWpnRoute({"1.2.3.4", 6700, EncryptionPolicy::AllowUnencrypted}, "test2");
        require(!state.renewWpnRoute(row, source, 3) && state.renewWpnRoute(row, source, 4),
                "Renew only an exact source");
        source.peer = "different";
        require(!state.renewWpnRoute(row, source, 4) && state.transferQueue().at(0).group.completed.at(0).end == 2,
                "Keep ranges and reject a substituted peer");
    }
    std::filesystem::remove_all(profile);
    const std::string secondary("\xe9\x03\x0f\x00" "Gumdrop609\x00\x08\x00\x4a\x09", 19);
    require(encodeFrame(LegacyWire::Wpn, 0x03e9, std::string_view(secondary).substr(4)) == secondary,
            "WPN secondary worked vector");
    require(encodeFrame(LegacyWire::Wpn, 0x0066, "") == std::string("\x66\x00\x00\x00", 4),
            "WPN chat acceptance");
    require(encodeFrame(LegacyWire::Wpn, 0x13ed, "1") == std::string("\xed\x13\x01\x00\x31", 5),
            "WPN chat 3.53 offer");
    require(encodeFrame(LegacyWire::Wpn, 0x0068, "") == std::string("\x68\x00\x00\x00", 4),
            "WPN chat 3.53 response");
    const auto nap = encodeFrame(LegacyWire::OpenNap, 200, "hello");
    require(nap == std::string("\x05\x00\xc8\x00" "hello", 9), "OpenNap byte order");
    require(!decodeHeader(LegacyWire::OpenNap, {1, 8, 0, 0}), "OpenNap receive cap");
    require(!encodeFrame(LegacyWire::OpenNap, 870, std::string(2049, 'x')), "OpenNap transmit cap");

    std::istringstream wsx("# comment\r\nN: Lab\r\nX: keep-me\r\nX-IronMX-Status: Unverified\r\nA: localhost\r\n"
                           "A: 127.0.0.1:4242\r\nN: Invalid\r\nA: localhost:99999\r\n");
    const auto parsed = readWsx(wsx);
    require(parsed.profiles.size() == 2 && parsed.skipped == 1 &&
            parsed.profiles[0].endpoint.port == 8888 && parsed.profiles[1].endpoint.port == 4242,
            "WSX groups and validated/default port");
    std::ostringstream exported;
    writeWsx(exported, parsed.profiles);
    std::istringstream roundTrip(exported.str());
    const auto again = readWsx(roundTrip);
    require(again.profiles.size() == 2 && again.profiles[0].wsxExtra == "X: keep-me\nX-IronMX-Status: Unverified\n" &&
            directoryDetails(again.profiles[0]).status == "Unverified" &&
            again.profiles[1].endpoint.encryption == EncryptionPolicy::RequireEncryption &&
            !again.profiles[1].autoConnect, "WSX round trip and consent defaults");
    const std::string directory = "N: Archive\nX-IronMX-Status: Historical\n"
                                  "X-IronMX-Source: https://example.invalid/archive\n";
    std::istringstream catalogue(directory), ordinary(directory);
    const auto archive = readWsx(catalogue, true);
    require(archive.profiles.size() == 1 && archive.profiles[0].endpoint.host.empty() &&
            directoryDetails(archive.profiles[0]).source == "https://example.invalid/archive" &&
            readWsx(ordinary).profiles.empty(), "Historical directory records cannot become ordinary WSX servers");

}

class Inbox {
public:
    explicit Inbox(OpenNapSession &source) : session(source) {}

    NapEvent wait(Kind kind, const char *label,
                  const std::function<bool(const NapEvent &)> &matches = [](const auto &) { return true; })
    {
        const auto until = std::chrono::steady_clock::now() + 5s;
        while (std::chrono::steady_clock::now() < until) {
            auto items = session.drainEvents();
            events.insert(events.end(), std::make_move_iterator(items.begin()), std::make_move_iterator(items.end()));
            auto entry = std::find_if(events.begin(), events.end(), [&](const auto &event) {
                return event.kind == kind && matches(event);
            });
            if (entry != events.end()) {
                auto event = std::move(*entry);
                events.erase(entry);
                return event;
            }
            std::this_thread::sleep_for(10ms);
        }
        for (const auto &event : events)
            std::cerr << "Pending " << static_cast<int>(event.kind) << ": " << event.target << ' ' << event.peer
                      << ' ' << event.message << ' ' << event.status.detail << '\n';
        throw std::runtime_error(label);
    }

private:
    OpenNapSession &session;
    std::vector<NapEvent> events;
};

void local(unsigned port, const std::filesystem::path &directory, const std::filesystem::path &original)
{
    Settings state(directory);
    ServerProfile entry;
    entry.endpoint = {"127.0.0.1", static_cast<std::uint16_t>(port)};
    entry.username = "iron";
    entry.network = "Loopback 0.44";
    const auto id = state.saveServer(entry);
    require(id > 0 && state.saveServer(entry) == 0, "SQLite duplicate profile");
    entry.endpoint.encryption = EncryptionPolicy::AllowUnencrypted;
    entry.autoConnect = true;
    entry.reconnectAttempts = 1;
    entry.id = id;
    require(state.saveServer(entry) == id && state.servers().at(0).autoConnect, "Profile preferences");
    state.saveWatch(id, "fixture", true);
    require(state.watches(id) == std::vector<std::string>{"fixture"}, "Persistent watch");
    auto unwanted = entry;
    unwanted.id = 0;
    unwanted.username = "unwanted";
    const auto unwantedId = state.saveServer(unwanted);
    state.saveWatch(unwantedId, "gone", true);
    require(state.removeServer(unwantedId) && state.servers().size() == 1 && state.watches(unwantedId).empty() &&
            state.watches(id).size() == 1, "Removing a server takes its hotlist and leaves the others");

    OpenNapSession iron(id, directory), guest;
    Inbox ironEvents(iron), guestEvents(guest);
    NapConnectOptions options;
    options.username = "iron";
    options.password = "labpass";
    options.loopbackOnly = true;
    options.watches = state.watches(id);

    auto blocked = entry.endpoint;
    blocked.encryption = EncryptionPolicy::RequireEncryption;
    require(!iron.connectTo(blocked, options), "Encryption is mandatory by default");
    auto bad = options;
    bad.password = "wrong";
    require(iron.connectTo(entry.endpoint, bad), "Attempt wrong password");
    ironEvents.wait(Kind::State, "Wrong password must be rejected",
        [](const auto &event) { return event.status.state == ConnectionState::Failed; });

    require(iron.connectTo(entry.endpoint, options), "Connect iron");
    require(ironEvents.wait(Kind::State, "Login acknowledgment",
        [](const auto &event) { return event.status.state == ConnectionState::Connected; }).status.security ==
        ConnectionSecurity::Unencrypted, "Legacy session security");
    ironEvents.wait(Kind::Version, "Server version MOTD", [](const auto &e) { return e.message == "opennap 0.44"; });
    ironEvents.wait(Kind::Motd, "Server MOTD", [](const auto &e) { return e.message.find("Loopback") != e.message.npos; });
    ironEvents.wait(Kind::Statistics, "Server statistics");
    ironEvents.wait(Kind::Presence, "Hotlist signon", [](const auto &e) { return e.target == "fixture" && e.flag; });
    require(!iron.search("bad", "bad \"quotes\""), "Reject unsupported quote escaping");
    require(iron.search({"keyword", "ironmxfixture", false, 100}), "Send search");
    const auto hit = ironEvents.wait(Kind::SearchHit, "Keyword result").hit.value();
    require(hit.identity.serverId == id && hit.identity.peer == "fixture" &&
            hit.size == std::filesystem::file_size(original), "Search identity and size");
    ironEvents.wait(Kind::SearchDone, "Search terminator");
    require(iron.browse("fixture"), "Send browse");
    const auto browsed = ironEvents.wait(Kind::BrowseHit, "Browse result").hit.value();
    require(browsed.identity.remotePath == hit.identity.remotePath && browsed.size == hit.size, "Browse identity");
    ironEvents.wait(Kind::BrowseDone, "Browse terminator");

    options.username = "other";
    options.watches.clear();
    require(guest.connectTo(entry.endpoint, options), "Second simultaneous session");
    guestEvents.wait(Kind::State, "Second session login",
        [](const auto &event) { return event.status.state == ConnectionState::Connected; });

    require(iron.listChannels(), "Channel list request");
    ironEvents.wait(Kind::Channel, "Channel catalogue entry");
    ironEvents.wait(Kind::ChannelsDone, "Channel catalogue terminator");
    require(iron.joinRoom("Lobby") && guest.joinRoom("Lobby"), "Join room");
    ironEvents.wait(Kind::Joined, "First join acknowledgement");
    guestEvents.wait(Kind::Joined, "Second join acknowledgement");
    ironEvents.wait(Kind::UserJoined, "User list and presence",
        [](const auto &event) { return event.peer == "other"; });
    require(guest.sendMessage("Lobby", "hello from other"), "Send public chat");
    ironEvents.wait(Kind::PublicMessage, "Relayed public chat", [](const auto &e) { return e.message == "hello from other"; });
    require(iron.sendPrivate("other", "private hello"), "Send private message");
    guestEvents.wait(Kind::PrivateMessage, "Relayed private message", [](const auto &e) { return e.message == "private hello"; });
    require(guest.leaveRoom("Lobby"), "Leave room");
    guestEvents.wait(Kind::Parted, "Part acknowledgment");
    ironEvents.wait(Kind::UserLeft, "Part presence event");

    TransferGroup group;
    group.size = hit.size;
    group.destination = (directory / "received.bin").u8string();
    const auto transfer = state.queueTransfer(group, hit.identity);
    require(iron.startDownload(transfer), "Start direct transfer");
    const auto partial = ironEvents.wait(Kind::Transfer, "Interrupted transfer pauses",
        [](const auto &e) { return e.transferState == TransferState::Paused; });
    require(partial.count > 4096 && partial.count < hit.size, "Partial file checkpoint");
    require(state.transferQueue().front().group.completed.front().end == partial.count, "Persist completed byte range");
    iron.disconnect();
    ironEvents.wait(Kind::State, "Explicit disconnect", [](const auto &e) { return e.status.state == ConnectionState::Offline; });
    options.username = "iron";
    require(iron.connectTo(entry.endpoint, options), "Reconnect explicitly");
    ironEvents.wait(Kind::State, "Reconnect acknowledged",
        [](const auto &event) { return event.status.state == ConnectionState::Connected; });
    require(iron.startDownload(transfer), "Resume from durable state");
    ironEvents.wait(Kind::Transfer, "Resume completes",
        [](const auto &e) { return e.transferState == TransferState::Complete; });
    std::ifstream received(group.destination, std::ios::binary), expected(original, std::ios::binary);
    require(std::equal(std::istreambuf_iterator<char>(received), {}, std::istreambuf_iterator<char>(expected), {}),
            "Synthetic file is byte-identical after resume");
    group.destination = (directory / "mismatch.bin").u8string();
    const auto badTransfer = state.queueTransfer(group, hit.identity);
    require(iron.startDownload(badTransfer), "Start second transfer");
    ironEvents.wait(Kind::Transfer, "Second transfer paused",
        [](const auto &e) { return e.transferState == TransferState::Paused; });
    require(iron.startDownload(badTransfer), "Resume mismatching source");
    ironEvents.wait(Kind::Transfer, "Overlap mismatch detected",
        [](const auto &e) { return e.transferState == TransferState::Mismatch; });
    require(!std::filesystem::exists(group.destination), "Mismatch must not publish a file");

    group.destination = (directory / "future.bin").u8string();
    group.integritySha256 = std::string(64, 'a');
    const auto verifiedGroup = state.queueTransfer(group, hit.identity);
    require(state.addVerifiedTransferSource(verifiedGroup, hit.identity, std::string(64, 'b'), 0, 4096) == 0,
            "Legacy identity match cannot group files");
    auto alternative = hit.identity;
    alternative.peer = "validated-peer";
    require(state.addVerifiedTransferSource(verifiedGroup, alternative, group.integritySha256, 0, 4096) > 0 &&
            state.transferQueue().back().sources.size() == 2 &&
            state.transferQueue().back().sources.back().end == 4096, "Persist group sources and exclusive bound");

    // IronMX publishes two explicit snapshots, exercising both directions
    // through the unmodified upstream server with separate login sessions.
    iron.disconnect();
    ironEvents.wait(Kind::State, "Disconnect before changing publication mode",
        [](const auto &e) { return e.status.state == ConnectionState::Offline; });

    auto receiverProfile = entry;
    receiverProfile.id = 0;
    receiverProfile.username = "receiver";
    const auto receiverId = state.saveServer(receiverProfile);
    OpenNapSession receiver(receiverId, directory);
    Inbox receiverEvents(receiver);
    NapConnectOptions receiverOptions = options;
    receiverOptions.username = "receiver";
    TransferPreferences single;
    single.downloads = 1;
    receiver.setTransferPreferences(single);
    receiver.setDataPort(std::make_shared<DataPort>(0, true));
    require(receiver.connectTo(entry.endpoint, receiverOptions), "Start independent receiver");
    receiverEvents.wait(Kind::State, "Receiver login",
        [](const auto &e) { return e.status.state == ConnectionState::Connected; });

    const auto shareRoot = directory / "explicit-share";
    std::filesystem::create_directory(shareRoot);
    const auto shareFile = shareRoot / "ironmxshare example.mp3";
    {
        std::ofstream file(shareFile, std::ios::binary);
        file << "12345678" << std::string(80000, 'X');
    }
    state.setSharedFolder(shareRoot, true);
    const auto indexed = indexSharedFolders(state.sharedFolders());
    require(indexed.files.size() == 1, "Only explicit directory is indexed");
    const auto receiveOwn = [&](bool direct) {
        require(iron.connectTo(entry.endpoint, options), "Connect uploader");
        ironEvents.wait(Kind::State, "Uploader login",
            [](const auto &e) { return e.status.state == ConnectionState::Connected; });
        iron.setDataPort(direct ? std::make_shared<DataPort>(0, true) : nullptr);
        require(iron.publishLibrary(indexed.files), "Explicitly publish snapshot");
        ironEvents.wait(Kind::Notice, "Publication event",
            [](const auto &e) { return e.message.find("Sharing 1 files") != e.message.npos; });
        std::this_thread::sleep_for(250ms);
        require(receiver.browse("iron"), "Browse the IronMX upload index");
        const auto published = receiverEvents.wait(Kind::BrowseHit, "IronMX published result").hit.value();
        receiverEvents.wait(Kind::BrowseDone, "Published browse terminator");
        require(published.size == std::filesystem::file_size(shareFile), "Advertised file size");
        TransferGroup target;
        target.size = published.size;
        target.destination = (directory / (direct ? "iron-direct.bin" : "iron-push.bin")).u8string();
        const auto groupId = state.queueTransfer(target, published.identity);
        if (direct) {
            require(receiver.startDownload(groupId), "Begin the cancellable direct download");
            receiverEvents.wait(Kind::Transfer, "Download started before cancellation",
                [groupId](const auto &e) { return e.groupId == groupId && e.transferState == TransferState::Receiving; });
            receiver.cancelDownload(groupId);
            receiverEvents.wait(Kind::Transfer, "Direct download cancellation",
                [groupId](const auto &e) { return e.groupId == groupId && e.transferState == TransferState::Cancelled; });
            ironEvents.wait(Kind::Upload, "Cancelled receiver closed uploader's data socket",
                [](const auto &e) { return e.transferState == TransferState::Failed; });
        }
        const auto start = std::chrono::steady_clock::now();
        require(receiver.startDownload(groupId),
                "Request data from published peer");
        auto queuedId = std::int64_t{0};
        if (direct) {
            auto queued = target;
            queued.destination = (directory / "iron-queued.bin").u8string();
            queuedId = state.queueTransfer(queued, published.identity);
            require(receiver.startDownload(queuedId), "Queue a second download behind the active source");
            receiverEvents.wait(Kind::Transfer, "Second download waits in queue",
                [queuedId](const auto &e) { return e.groupId == queuedId && e.transferState == TransferState::Queued; });
        }
        receiverEvents.wait(Kind::Transfer, "IronMX direct or push data completed",
            [groupId](const auto &e) { return e.groupId == groupId && e.transferState == TransferState::Complete; });
        receiverEvents.wait(Kind::Transfer, "Live transfer rate measured",
            [groupId](const auto &e) { return e.groupId == groupId && e.bytesPerSecond > 0 &&
                                             e.transferState == TransferState::Receiving; });
        ironEvents.wait(Kind::Upload, "IronMX upload completed",
            [](const auto &e) { return e.transferState == TransferState::Complete; });
        if (queuedId)
            receiverEvents.wait(Kind::Transfer, "Second download promoted and completed",
                [queuedId](const auto &e) { return e.groupId == queuedId && e.transferState == TransferState::Complete; });
        require(std::chrono::steady_clock::now() - start >= 750ms, "Combined payload rate cap was applied");
        std::ifstream actual(target.destination, std::ios::binary), expectedShare(shareFile, std::ios::binary);
        require(std::equal(std::istreambuf_iterator<char>(actual), {}, std::istreambuf_iterator<char>(expectedShare), {}),
                "Uploaded payload is byte-identical");
        require(iron.unpublishLibrary(), "Withdraw advertised files");
        ironEvents.wait(Kind::Notice, "Withdrawal event",
            [](const auto &e) { return e.message.find("Library unpublished") != e.message.npos; });
        iron.disconnect();
        ironEvents.wait(Kind::State, "Uploader disconnected",
            [](const auto &e) { return e.status.state == ConnectionState::Offline; });
    };
    setTrafficLimits(128, 128);
    receiveOwn(true);
    receiveOwn(false);
    setTrafficLimits(0, 0);
    receiver.disconnect();
    require(sharedFileUnchanged(indexed.files.front()), "Indexed file remains available");
    {
        std::ofstream changed(shareFile, std::ios::app);
        changed << "changed";
    }
    require(!sharedFileUnchanged(indexed.files.front()), "A changed indexed file is revoked until refresh");

    iron.disconnect();
    guest.disconnect();
    ironEvents.wait(Kind::State, "Iron disconnected", [](const auto &e) { return e.status.state == ConnectionState::Offline; });
    guestEvents.wait(Kind::State, "Guest disconnected", [](const auto &e) { return e.status.state == ConnectionState::Offline; });
    std::cout << "OpenNap 0.44 loopback: authentication, MOTD, stats, hotlist, search, browse, channels, "
                 "chat, PM, direct and push upload/download, cancellation/retry, queue, bandwidth, byte-identical resume "
                 "and mismatch rejection passed\n";
}

int main(int argc, char **argv)
{
    try {
        codecs();
        if (argc == 4)
            local(std::stoul(argv[1]), std::filesystem::u8path(argv[2]), std::filesystem::u8path(argv[3]));
        return 0;
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
