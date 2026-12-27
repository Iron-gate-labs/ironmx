#include "wpn_console.h"
#include "ironmx/wpn_secondary.h"
#include "ironmx/test_network.h"
#include "ironmx/wpn_primary.h"
#include "ironmx/wpn_identity.h"
#include "ironmx/winmx_chat.h"
#include "ironmx/chat_colours.h"
#include "ironmx/settings.h"

#include <atomic>
#include <charconv>
#include <chrono>
#include <iostream>
#include <fstream>
#include <mutex>
#include <sstream>
#include <thread>

namespace {

unsigned number(std::string_view text, unsigned max)
{
    unsigned value = 0;
    const auto result = std::from_chars(text.data(), text.data() + text.size(), value);
    if (result.ec != std::errc{} || result.ptr != text.data() + text.size() || value > max)
        throw std::invalid_argument("Invalid number");
    return value;
}

const char *stateName(ironmx::SecondaryStats::State state)
{
    using State = ironmx::SecondaryStats::State;
    switch (state) {
    case State::Offline: return "offline";
    case State::Dialing: return "connecting";
    case State::Handshake: return "handshake";
    case State::LoggingIn: return "logging-in";
    case State::Online: return "online";
    }
    return "unknown";
}

void print(const ironmx::SecondaryEvent &event)
{
    using Kind = ironmx::SecondaryEvent::Kind;
    switch (event.kind) {
    case Kind::SearchHit:
        std::cout << "hit " << event.searchId << ' ' << event.peerId << ' ' << event.user
                  << " [" << event.size << " bytes] " << event.path << " | " << event.text
                  << " | " << event.legacyHash << " | " << event.metadata;
        break;
    case Kind::BrowseEntry:
        std::cout << "browse " << event.peerId << ' ' << event.user << " | " << event.path
                  << " | " << event.legacyHash << " | " << event.size << " B " << event.metadata;
        break;
    case Kind::BrowseEnd: std::cout << "browse complete"; break;
    case Kind::BrowseError: std::cout << "browse failed"; break;
    case Kind::Room:
        std::cout << "room " << event.path << " [" << event.users << '/' << event.capacity << "] " << event.text;
        if (event.localRoom)
            std::cout << " | local " << event.localRoom->endpoint.host << ':' << event.localRoom->endpoint.port;
        break;
    case Kind::DownloadReady: case Kind::DownloadQueued: case Kind::DownloadFailed:
    case Kind::UploadRequested: case Kind::UploadReady: case Kind::UploadFailed:
        std::cout << "transfer " << event.peerId << ' ' << event.user << " | " << event.path
                  << " | " << event.text;
        if (event.dataEndpoint)
            std::cout << " " << event.dataEndpoint->host << ':' << event.dataEndpoint->port
                      << " as " << event.localUser;
        break;
    case Kind::Whois: case Kind::WhoisFailed:
        std::cout << "whois " << event.user << " | " << event.text;
        break;
    case Kind::PrivateMessage: case Kind::PrivateReceipt:
        std::cout << (event.kind == Kind::PrivateMessage ? "pm " : "primary receipt ")
                  << event.peerId << ' ' << event.user << " | " << event.text;
        break;
    case Kind::Notice: std::cout << event.text; break;
    }
    std::cout << '\n';
}

int converse(ironmx::WpnSecondary &wpn, ironmx::WpnPrimary *primary = nullptr, const std::string &room = {});

} // namespace

int runWpnConsole(int argc, char **argv)
{
    using namespace ironmx;
    if ((argc < 6 || argc > 9) || std::string_view(argv[2]) != "--allow-unencrypted")
        throw std::invalid_argument("Use wpn-secondary --allow-unencrypted HOST PORT or --cache LIST, followed by NICK [LINE-TYPE [DATA-PORT [RETRIES]]]");
    WpnSecondary wpn;
    if (std::string_view(argv[3]) == "--test-network") {
        std::ifstream file(argv[4]);
        TestNetwork::use(TestNetwork::read(file));
        wpn.setSlots(3, 3);
        if (!wpn.connectCommunity(argv[5], static_cast<std::uint16_t>(argc >= 7 ? number(argv[6], 10) : 0), {},
                                  static_cast<std::uint16_t>(argc >= 8 ? number(argv[7], UINT16_MAX) : 0)))
            throw std::invalid_argument("This name cannot be used.");
        return converse(wpn);
    }
    const bool bootstrap = std::string_view(argv[3]) == "--cache";
    auto caches = bootstrap ? parseWpnCaches(argv[4]) : std::optional<std::vector<Endpoint>>(std::in_place);
    if (!caches || !wpn.connect({{argv[3], bootstrap ? std::uint16_t{} : static_cast<std::uint16_t>(number(argv[4], 65535)),
                       EncryptionPolicy::AllowUnencrypted}, argv[5],
                      static_cast<std::uint16_t>(argc >= 7 ? number(argv[6], 10) : 0),
                      static_cast<std::uint16_t>(argc >= 8 ? number(argv[7], UINT16_MAX) : 0),
                      argc == 9 ? number(argv[8], 3) : 0, std::move(*caches)}))
        throw std::invalid_argument("WPN secondary requires a loopback peer or up to four comma-separated loopback cache endpoints, and a nickname");

    return converse(wpn);
}

int runWpnPrimaryConsole(int argc, char **argv)
{
    using namespace ironmx;
    if (argc < 5 || std::string_view(argv[2]) != "--test-network")
        throw std::invalid_argument("Use wpn-primary --test-network FILE NICK [NAME=VALUE ...]");
    std::ifstream file(argv[3]);
    if (!file)
        throw std::runtime_error("The test network could not be read.");
    TestNetwork::use(TestNetwork::read(file));
    PrimaryConfig config;
    unsigned tcp = 6699;
    std::string room, guests;
    for (int i = 5; i < argc; ++i) {
        const std::string_view text(argv[i]);
        const auto split = text.find('=');
        const auto name = text.substr(0, split);
        const auto value = split == text.npos ? std::string_view{} : text.substr(split + 1);
        if (name == "bind") config.bind = value;
        else if (name == "tcp") tcp = number(value, 65535);
        else if (name == "udp") config.udpPort = static_cast<std::uint16_t>(number(value, 65535));
        else if (name == "links") config.limits.links = number(value, 1000);
        else if (name == "secondaries") config.limits.secondaries = number(value, 1000);
        else if (name == "rate") config.limits.kibPerSecond = number(value, 100000);
        else if (name == "searches") config.limits.searches = number(value, 100000);
        else if (name == "memory") config.limits.memoryMiB = number(value, 100000);
        else if (name == "pending") config.limits.pending = number(value, 100000);
        else if (name == "timeout") config.limits.timeout = number(value, 1000);
        else if (name == "room") room = value;
        else if (name == "guest") { config.guests.only = true; guests += std::string(value) + "\n"; }
        else throw std::invalid_argument("Unknown setting: " + std::string(text));
    }
    config.guests.allowed = PrimaryGuests::read(guests);
    config.caches = TestNetwork::current()->caches;
    config.nodes = TestNetwork::current()->nodes;
    const auto port = std::make_shared<DataPort>(static_cast<std::uint16_t>(tcp), false, config.bind);
    WpnPrimary primary(std::move(config), port);
    WpnSecondary own;
    own.setSlots(3, 3);
    if (!own.connectPrimary(primary.attach(), argv[4], 5, {}, static_cast<std::uint16_t>(tcp)))
        throw std::invalid_argument("This name cannot be used.");
    return converse(own, &primary, room);
}

namespace {

void print(const ironmx::PrimaryStatus &s)
{
    std::cout << "primary " << (s.address.empty() ? "-" : s.address) << " tcp=" << s.tcp << (s.tcpReached ? " reached" : " unproven")
              << " udp=" << s.udp << (s.udpReached ? " reached" : " unproven") << " seconds=" << s.seconds
              << " links=" << s.links.size() << " guests=" << s.guests.size() << " known=" << s.known << " files=" << s.files
              << " searches=" << s.searchesOwn << '/' << s.searchesSeen << '/' << s.searchesDone << '/' << s.searchesDropped
              << " results=" << s.resultsSent << '/' << s.resultsReceived << " relayed=" << s.framesRelayed << " duplicates=" << s.duplicates
              << " malformed=" << s.malformed << " refused=" << s.refused << " turned-away=" << s.turnedAway << " over=" << s.overBudget
              << " in=" << s.bytesIn << " out=" << s.bytesOut << " memory=" << s.memory << " waiting=" << s.waiting << '\n';
    for (const auto &link : s.links)
        std::cout << "  link " << link.address << (link.outgoing ? " outgoing " : " incoming ") << link.seconds << " s\n";
    for (const auto &guest : s.guests)
        std::cout << "  guest " << guest.name << ' ' << guest.address << ' ' << guest.files << " files " << guest.seconds << " s\n";
}

int converse(ironmx::WpnSecondary &wpn, ironmx::WpnPrimary *primary, const std::string &room)
{
    using namespace ironmx;
    FixtureRoomHost host(RoomTransport::Native);
    unsigned present = 0;
    const auto tendRoom = [&](const SecondaryStats &status) {
        const auto now = primary->status();
        if (!host.users() && status.state == SecondaryStats::State::Online && !now.address.empty()) {
            RoomHostConfig config;
            config.room = room;
            config.topic = "Test room";
            config.motd = "Welcome";
            config.encryption = EncryptionPolicy::AllowUnencrypted;
            config.self = RoomSelf{status.assignedName, now.address, now.udp, 5, 0};
            host.open(std::move(config));
        }
        if (const auto users = host.users(); users != present) {
            present = users;
            primary->setRoom(PrimaryRoom{room, "Test room", users, 32, 0}, host.calls());
        }
        for (const auto &event : host.drain())
            std::cout << "channel " << static_cast<int>(event.kind) << ' ' << plainChat(event.name) << " | " << plainChat(event.text) << " | " << event.peerId << '\n';
    };
    std::atomic<bool> done{false};
    std::mutex output;
    std::thread worker([&] {
        std::string previous;
        while (!done) {
            const auto status = wpn.stats();
            {
                std::lock_guard lock(output);
                if (!status.diagnostic.empty() && status.diagnostic != previous) {
                    previous = status.diagnostic;
                    std::cout << "state " << stateName(status.state) << ' ' << previous;
                    if (status.state == SecondaryStats::State::Online)
                        std::cout << " | " << status.assignedName;
                    std::cout << '\n';
                }
                if (!room.empty())
                    tendRoom(status);
                for (const auto &event : wpn.drain())
                    print(event);
                std::cout.flush();
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(40));
        }
    });

    for (std::string line; std::getline(std::cin, line) && line != "quit";) {
        std::istringstream input(line);
        std::string command, first, rest;
        input >> command;
        bool accepted = false;
        try {
            if (command == "status" && primary) {
                std::lock_guard lock(output);
                print(primary->status());
                std::cout.flush();
                accepted = true;
            } else if (command == "channel-say" && !room.empty()) {
                std::getline(input >> std::ws, rest);
                accepted = host.send(rest);
            } else if (command == "channel-ban" && !room.empty()) {
                std::getline(input >> std::ws, rest);
                accepted = host.moderate(RoomModeration::Ban, rest);
            } else if (command == "stats") {
                const auto stats = wpn.stats();
                std::lock_guard lock(output);
                std::cout << "stats " << stateName(stats.state) << " | rx " << stats.receivedBytes << " bytes/"
                          << stats.receivedFrames << " frames | tx " << stats.sentBytes << " bytes/"
                          << stats.sentFrames << " frames" << std::endl;
                accepted = true;
            } else if (command == "blocklist") {
                std::string file;
                std::getline(input >> std::ws, file);
                if (!file.empty()) {
                    std::ifstream source(std::filesystem::u8path(file), std::ios::binary);
                    wpn.setBlocklist(WpnBlocklist::read(source));
                    accepted = true;
                }
            } else if (command == "disconnect") {
                wpn.disconnect();
                accepted = true;
            } else if (command == "reconnect") {
                accepted = wpn.reconnect();
            } else if (command == "publish") {
                std::string path;
                std::getline(input >> std::ws, path);
                const auto state = wpn.stats();
                if (!path.empty() && state.state == SecondaryStats::State::Online) {
                    Settings settings(std::filesystem::u8path(path));
                    auto records = prepareWpnShares(indexSharedFolderRules(settings.sharedFolderRules()));
                    records.resize(std::min(records.size(), maxAnnounced));
                    accepted = wpn.publish(std::move(records), state.sessionId);
                }
            } else if (command == "unpublish") {
                accepted = wpn.publish({}, wpn.stats().sessionId);
            } else if (command == "rooms") {
                accepted = wpn.listRooms();
            } else {
                input >> first;
                std::getline(input >> std::ws, rest);
                if (command == "search")
                    accepted = wpn.search(number(first, UINT32_MAX), rest);
                else if (command == "hash-search")
                    accepted = wpn.searchHash(number(first, UINT32_MAX), wpnSearchHashToNetwork(rest));
                else if (command == "whois")
                    accepted = wpn.whois(first, rest);
                else if (command == "stop")
                    accepted = wpn.stopSearch(number(first, UINT32_MAX));
                else if (command == "browse")
                    accepted = wpn.browse(first, rest);
                else if (command == "stop-browse")
                    accepted = wpn.stopBrowse(first, rest);
                else if (command == "pm") {
                    const auto delimiter = rest.find(' ');
                    if (delimiter != rest.npos)
                        accepted = wpn.sendPrivateMessage(first, rest.substr(0, delimiter), rest.substr(delimiter + 1));
                } else if (command == "upload-position" || command == "upload-busy" || command == "upload-not-shared") {
                    const auto nickEnd = rest.find(' ');
                    const auto posEnd = nickEnd == rest.npos ? rest.npos : rest.find(' ', nickEnd + 1);
                    if (posEnd != rest.npos) {
                        const auto user = rest.substr(0, nickEnd);
                        const auto position = static_cast<std::uint16_t>(number(rest.substr(nickEnd + 1, posEnd - nickEnd - 1), 65535));
                        const auto path = rest.substr(posEnd + 1);
                        if (command == "upload-position")
                            accepted = wpn.reportUploadQueue(first, user, path, position);
                        else
                            accepted = wpn.rejectUpload(first, user, path, position, command == "upload-busy" ?
                                WpnSecondary::UploadRejection::Busy : WpnSecondary::UploadRejection::NotShared);
                    }
                }
                else if (command == "request" || command == "enter-queue" ||
                         command == "force-push" || command == "confirm-upload") {
                    const auto delimiter = rest.find(' ');
                    if (delimiter != rest.npos) {
                        const auto user = rest.substr(0, delimiter);
                        const auto file = rest.substr(delimiter + 1);
                        if (command == "force-push")
                            accepted = wpn.requestPush(first, user, file);
                        else if (command == "confirm-upload")
                            accepted = wpn.confirmUpload(first, user, file);
                        else
                            accepted = wpn.requestDownload(first, user, file, command == "enter-queue");
                    }
                }
            }
        } catch (const std::exception &) {
            accepted = false;
        }
        if (!accepted)
            std::cerr << "Command unavailable or invalid\n";
    }
    wpn.disconnect();
    done = true;
    worker.join();
    if (primary)
        primary->setRoom({});
    return 0;
}

} // namespace
