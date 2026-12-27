#include "nap_console.h"
#include "ironmx/traffic.h"
#include "ironmx/opennap.h"
#include "ironmx/nap_probe.h"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string_view>
#include <thread>

namespace {

using namespace ironmx;

std::int64_t idFrom(std::string_view input)
{
    std::int64_t id = 0;
    const auto parsed = std::from_chars(input.data(), input.data() + input.size(), id);
    if (parsed.ec != std::errc{} || parsed.ptr != input.data() + input.size() || id < 1)
        throw std::invalid_argument("Expected a positive numeric ID or port");
    return id;
}

std::string rest(std::istream &input)
{
    std::string value;
    std::getline(input >> std::ws, value);
    return value;
}

void printEvent(const NapEvent &event)
{
    using Kind = NapEvent::Kind;
    std::ostringstream line;
    switch (event.kind) {
    case Kind::State: {
        const char *names[] = {"offline", "connecting", "connected", "failed"};
        line << "state " << names[static_cast<int>(event.status.state)] << ' '
             << (event.status.security == ConnectionSecurity::Unencrypted ? "unencrypted " : "")
             << event.status.detail;
        break;
    }
    case Kind::Statistics: line << "stats " << event.count << ' ' << event.files << ' ' << event.gigabytes; break;
    case Kind::Channel: line << "channel " << event.target << ' ' << event.count << ' ' << event.message; break;
    case Kind::Transfer:
        line << "transfer " << event.groupId << ' ' << event.count << '/' << event.totalBytes
             << " B " << event.bytesPerSecond << " B/s " << event.message;
        break;
    case Kind::Upload:
        line << "upload " << event.transferId << ' ' << event.peer << ' ' << event.target << ' '
             << event.count << '/' << event.totalBytes << " B " << event.bytesPerSecond
             << " B/s state " << static_cast<int>(event.transferState);
        break;
    default:
        if (event.hit) {
            const auto &hit = *event.hit;
            const auto &source = hit.identity;
            line << (event.kind == Kind::BrowseHit ? "browse-hit" :
                     event.kind == Kind::HashSource ? "hash-source" : "search-hit")
                 << ' ' << source.peer << ' ' << hit.size << ' ' << source.legacyHash << ' ' << source.remotePath;
            if (!hit.remoteQueue.empty())
                line << " [queue " << hit.remoteQueue << ']';
            if (!hit.clientSoftware.empty())
                line << " [client " << hit.clientSoftware << ']';
        } else {
            const char *label = "event";
            switch (event.kind) {
            case Kind::Motd: label = "motd"; break;
            case Kind::Notice: label = "notice"; break;
            case Kind::Version: label = "version"; break;
            case Kind::Joined: label = "joined"; break;
            case Kind::Parted: label = "parted"; break;
            case Kind::Topic: label = "topic"; break;
            case Kind::UserJoined: label = "user"; break;
            case Kind::UserLeft: label = "user-left"; break;
            case Kind::UsersDone: label = "users-done"; break;
            case Kind::Presence: label = event.flag ? "online" : "offline"; break;
            case Kind::PrivateMessage: label = event.flag ? "private-submitted" : "private"; break;
            case Kind::PublicMessage: label = "chat"; break;
            case Kind::SearchDone: label = "search-done"; break;
            case Kind::BrowseDone: label = "browse-done"; break;
            case Kind::ChannelsDone: label = "channels-done"; break;
            case Kind::HashSourcesDone: label = "hash-sources-done"; break;
            default: break;
            }
            line << label << ' ' << event.target << ' ' << event.peer << ' ' << event.message;
        }
    }
    std::cout << (line.str() + '\n') << std::flush;
}

int console(Settings &settings, const std::filesystem::path &path, int argc, char **argv)
{
    if (argc < 6 || std::string_view(argv[5]) != "--allow-unencrypted" ||
        (argc > 6 && (argc != 7 || std::string_view(argv[6]) != "--loopback")))
        throw std::invalid_argument("Use console ID --allow-unencrypted [--loopback]");
    const auto id = idFrom(argv[4]);
    const auto profiles = settings.servers();
    const auto profile = std::find_if(profiles.begin(), profiles.end(),
        [id](const auto &entry) { return entry.id == id; });
    if (profile == profiles.end())
        throw std::invalid_argument("Server profile not found");
    if (!profile->wsxType.empty() && profile->wsxType != "NORMAL" && profile->wsxType != "normal")
        throw std::invalid_argument("This WSX type has no verified direct connection behavior");
    auto endpoint = profile->endpoint;
    endpoint.encryption = EncryptionPolicy::AllowUnencrypted;

    NapConnectOptions options;
    options.username = profile->username;
    options.reconnectAttempts = profile->reconnectAttempts;
    options.loopbackOnly = argc == 7;
    options.watches = settings.watches(id);
    // Password input is the first line; callers should supply it from a
    // protected pipe or disable terminal echo before interactive entry.
    std::cerr << "Legacy unencrypted OpenNap. Enter password on stdin (terminal echo may be enabled).\n";
    if (!std::getline(std::cin, options.password))
        return 2;
    OpenNapSession session(id, path);
    const auto preferences = settings.transferPreferences();
    session.setTransferPreferences(preferences);
    setTrafficLimits(preferences.downKiB, preferences.upKiB);
    if (!session.connectTo(endpoint, std::move(options))) {
        for (const auto &event : session.drainEvents())
            printEvent(event);
        return 2;
    }

    std::atomic<bool> done{false};
    std::thread printer([&] {
        do {
            for (const auto &event : session.drainEvents())
                printEvent(event);
            std::this_thread::sleep_for(std::chrono::milliseconds(25));
        } while (!done);
    });
    try {
        std::string history;
        unsigned searchId = 0;
        while (std::getline(std::cin, history)) {
            std::istringstream line(history);
            std::string command, target;
            line >> command;
            if (command == "quit")
                break;
            bool accepted = false;
            if (command == "search" || command == "search-any" || command == "search-slava")
                accepted = session.search({std::to_string(++searchId), rest(line),
                                           command == "search-any", 100, command == "search-slava"});
            else if (command == "channels")
                accepted = session.listChannels();
            else if (command == "sources") {
                std::uint64_t size = 0;
                if (line >> target >> size)
                    accepted = session.findSources(target, size);
            } else if (command == "stats")
                accepted = session.requestStatistics();
            else if (command == "publish") {
                line >> target;
                if ((target == "direct" || target == "push") && argc == 7) {
                    auto index = indexSharedFolderRules(settings.sharedFolderRules());
                    index.files.resize(std::min(index.files.size(), maxAnnounced));
                    std::cerr << "Explicit loopback publication requested for " << index.files.size() << " files\n";
                    session.setDataPort(target == "direct" ? std::make_shared<DataPort>(0, true) : nullptr);
                    accepted = session.publishLibrary(index.files);
                }
            } else if (command == "unpublish")
                accepted = session.unpublishLibrary();
            else if (command == "cancel-upload") {
                line >> target;
                session.cancelUpload(target.empty() ? 0 : idFrom(target));
                accepted = true;
            } else if (command == "cancel") {
                line >> target;
                session.cancelDownload(idFrom(target));
                accepted = true;
            } else if (command == "pause") {
                session.pauseDownload();
                accepted = true;
            } else {
                line >> target;
                if (command == "browse")
                    accepted = session.browse(target);
                else if (command == "join")
                    accepted = session.joinRoom(target);
                else if (command == "part")
                    accepted = session.leaveRoom(target);
                else if (command == "say")
                    accepted = session.sendMessage(target, rest(line));
                else if (command == "pm")
                    accepted = session.sendPrivate(target, rest(line));
                else if ((command == "watch" || command == "unwatch") && OpenNapSession::validToken(target)) {
                    settings.saveWatch(id, target, command == "watch");
                    accepted = session.watch(target, command == "watch");
                } else if (command == "resume")
                    accepted = session.startDownload(idFrom(target));
                else if (command == "push")
                    accepted = session.startPushDownload(idFrom(target));
            }
            if (!accepted)
                std::cerr << "Command unavailable or invalid. Check connection and arguments.\n";
        }
        session.disconnect();
        for (int attempts = 0; attempts < 40 && session.status().state != ConnectionState::Offline; ++attempts)
            std::this_thread::sleep_for(std::chrono::milliseconds(25));
    } catch (...) {
        done = true;
        printer.join();
        throw;
    }
    done = true;
    printer.join();
    for (const auto &event : session.drainEvents())
        printEvent(event);
    return 0;
}

} // namespace

int runNapCommand(ironmx::Settings &settings, const std::filesystem::path &path, int argc, char **argv)
{
    const std::string_view command = argv[3];
    if (command == "servers" && argc == 4) {
        for (const auto &entry : settings.servers())
            std::cout << entry.id << '\t' << entry.network << '\t' << entry.endpoint.host << '\t'
                      << entry.endpoint.port << '\t' << entry.username << '\n';
    } else if (command == "add-server" && argc == 8) {
        ironmx::ServerProfile entry;
        entry.endpoint.host = argv[4];
        const auto port = idFrom(argv[5]);
        if (port > 65535)
            throw std::invalid_argument("Port out of range");
        entry.endpoint.port = static_cast<std::uint16_t>(port);
        entry.network = argv[6];
        entry.username = argv[7];
        const auto id = settings.saveServer(entry);
        std::cout << (id ? std::to_string(id) : "Duplicate server profile") << '\n';
    } else if (command == "probe-server" && (argc == 6 || argc == 7)) {
        if (std::string_view(argv[5]) != "--tcp-only" ||
            (argc == 7 && std::string_view(argv[6]) != "--loopback"))
            return 2;
        const auto id = idFrom(argv[4]);
        const auto profiles = settings.servers();
        const auto found = std::find_if(profiles.begin(), profiles.end(), [id](const auto &entry) { return entry.id == id; });
        if (found == profiles.end())
            throw std::invalid_argument("Unknown OpenNap server profile");
        const auto result = probeOpenNapTcp(found->endpoint, argc == 7);
        std::cout << result.detail << '\n';
        return result.reached ? 0 : 1;
    } else if (command == "import-directory" && argc == 5) {
        std::ifstream input(std::filesystem::u8path(argv[4]), std::ios::binary);
        const auto count = settings.replaceOpenNapDirectory(input);
        std::cout << count << " directory records loaded without connecting\n";
    } else if (command == "export-directory" && argc == 5) {
        std::ofstream output(std::filesystem::u8path(argv[4]), std::ios::binary);
        writeWsx(output, settings.openNapDirectory());
    } else if (command == "import-wsx" && argc == 5) {
        std::ifstream input(std::filesystem::u8path(argv[4]), std::ios::binary);
        auto imported = ironmx::readWsx(input);
        unsigned added = 0;
        for (const auto &entry : imported.profiles)
            if (settings.saveServer(entry))
                ++added;
        std::cout << added << " imported, " << imported.profiles.size() - added
                  << " duplicates, " << imported.skipped << " skipped\n";
    } else if (command == "export-wsx" && argc == 5) {
        const auto outputPath = std::filesystem::u8path(argv[4]);
        if (std::filesystem::exists(std::filesystem::symlink_status(outputPath)))
            throw std::invalid_argument("Choose a new WSX destination");
        std::ofstream output(outputPath, std::ios::binary);
        ironmx::writeWsx(output, settings.servers());
    } else if ((command == "add-share" || command == "remove-share") && argc == 5) {
        settings.setSharedFolder(std::filesystem::u8path(argv[4]), command == "add-share");
    } else if (command == "share-filter" && argc == 7) {
        const std::string_view traversal = argv[6];
        if (traversal != "recursive" && traversal != "flat")
            throw std::invalid_argument("Choose recursive or flat folder traversal");
        settings.setSharedFolderRule({std::filesystem::canonical(std::filesystem::u8path(argv[4])),
                                      argv[5], traversal == "recursive"});
    } else if (command == "index-shares" && argc == 4) {
        const auto index = indexSharedFolderRules(settings.sharedFolderRules());
        for (const auto &file : index.files)
            std::cout << file.size << '\t' << file.wireName << '\n';
        std::cerr << index.skipped << " skipped entries\n";
    } else if (command == "transfer-limits" && argc == 6) {
        unsigned rate = 0;
        const std::string_view raw = argv[4];
        const auto parsed = std::from_chars(raw.data(), raw.data() + raw.size(), rate);
        const auto slots = idFrom(argv[5]);
        if (parsed.ec != std::errc{} || parsed.ptr != raw.data() + raw.size() || slots > 8)
            throw std::invalid_argument("Invalid transfer limits");
        settings.setTransferLimits({rate, static_cast<unsigned>(slots)});
    } else if (command == "transfers" && argc == 4) {
        for (const auto &entry : settings.transferQueue()) {
            std::cout << entry.group.id << '\t' << entry.group.size << '\t' << entry.group.destination;
            for (const auto &source : entry.sources)
                std::cout << '\t' << source.identity.peer << ':' << source.offset;
            std::cout << '\n';
        }
    } else if (command == "queue" && argc == 10) {
        const auto id = idFrom(argv[4]);
        const std::string_view encodedSize = argv[6];
        std::uint64_t size = 0;
        const auto parsed = std::from_chars(encodedSize.data(), encodedSize.data() + encodedSize.size(), size);
        const auto dest = std::filesystem::u8path(argv[9]);
        if (parsed.ec != std::errc{} || parsed.ptr != encodedSize.data() + encodedSize.size() ||
            !OpenNapSession::validToken(argv[5]) ||
            !OpenNapSession::validToken(argv[7]) || !dest.is_absolute() ||
            std::filesystem::exists(std::filesystem::symlink_status(dest)))
            throw std::invalid_argument("Invalid source metadata, legacy size or destination");
        TransferGroup group;
        group.destination = dest.u8string();
        group.size = size;
        std::cout << settings.queueTransfer(group, {"opennap", id, argv[5], argv[8], argv[7]}) << '\n';
    } else if (command == "console") {
        return console(settings, path, argc, argv);
    } else {
        return 2;
    }
    return 0;
}
