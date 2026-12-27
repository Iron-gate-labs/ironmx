// The primary mode: known packets, then several primary and secondary users in this process.
// The packets are test vectors of github.com/M0Rf30/wpnp (MIT or Apache-2.0).
#include "ironmx/settings.h"
#include "ironmx/test_network.h"
#include "ironmx/legacy_frame.h"
#include "ironmx/winmx_chat.h"
#include "ironmx/share_index.h"
#include "ironmx/wpn_primary.h"
#include "ironmx/wpn_secondary.h"
#include "winmx_cipher.h"
#include "wpn_index.h"
#include "wpn_wire.h"

#include <deque>
#include <filesystem>
#include <sqlite3.h>
#include <unistd.h>
#include <asio.hpp>

#include <chrono>
#include <functional>
#include <future>
#include <fstream>
#include <set>
#include <iostream>
#include <optional>
#include <random>
#include <sstream>
#include <thread>

using namespace ironmx;
using namespace std::chrono_literals;
using Kind = SecondaryEvent::Kind;

namespace {

void require(bool condition, const std::string &message)
{
    if (!condition)
        throw std::runtime_error(message);
}

bool until(std::chrono::milliseconds limit, const std::function<bool()> &done)
{
    for (const auto end = std::chrono::steady_clock::now() + limit; std::chrono::steady_clock::now() < end;) {
        if (done())
            return true;
        std::this_thread::sleep_for(20ms);
    }
    return done();
}

std::string bytes(std::string_view hex)
{
    std::string out;
    for (std::size_t i = 0; i + 1 < hex.size(); i += 2)
        out.push_back(static_cast<char>(std::stoi(std::string(hex.substr(i, 2)), nullptr, 16)));
    return out;
}

winmx_cipher::Block block(const std::string &text)
{
    winmx_cipher::Block out;
    std::copy_n(text.begin(), 16, out.begin());
    return out;
}

void vectors()
{
    using winmx_cipher::Role;
    // Two original clients linking with each other.
    require(winmx_cipher::isBlock(block(bytes("4fe8d3033edac64007f8fa173c6b4793")), Role::LinkClient), "Key block of the caller");
    const auto server = block(bytes("7f679ddedaad80037a12741b237acd7a"));
    require(winmx_cipher::isBlock(server, Role::LinkServer) && !winmx_cipher::isBlock(server, Role::LinkClient), "Key block of the other side");
    auto keys = winmx_cipher::linkServerKeys(server);
    auto stream = bytes("b5a12e81da1bdcd1123afd3eb61c1c741c7578f09147372b6bfaaabdb281b0e8c7926ea8");
    winmx_cipher::decrypt(stream.data(), stream.size(), keys.receive);
    require(stream == bytes("c6124d3271182b1ae80300f500020501004ec6124d3271182b1ae90300e700020501004e"), "Frames between original clients");
    const auto other = winmx_cipher::linkServerKeys(block(bytes("55ea0567ca30795bb1bec1ec0aa4daff")));
    require(other.receive == decltype(other.receive){99, 10, 193, 91} && other.transmit == decltype(other.transmit){157, 48, 190, 236}, "Link keys");

    require(wpn::unseal(bytes("dac78adc13094fa1693a")) == bytes("292e3b83d5a9") && wpn::unseal(bytes("c71419e1b8")) == bytes("07"), "UDP cipher");
    require(wpn::unseal(bytes("ab3f71c7630d05e1f845da6d66c522")) == bytes("41f6198a0f4c9605092b1a"), "UDP packet of an original client");
    for (std::size_t size : {1, 6, 11, 200, 1400}) {
        const std::string plain(size, 'x');
        require(wpn::unseal(wpn::seal(plain)) == plain, "UDP cipher in both directions");
    }
    require(!wpn::unseal("abcd") && !wpn::unseal(""), "Too short for UDP");
    for (const auto *token : {"43d7c4d91a99", "db0ea02bfa82", "6867f25069f8", "f6198a0f4c96", "4a946e19fcc1"})
        require(wpn::validToken(bytes(token)), "Token of an original client");
    require(!wpn::validToken(bytes("03d7c4d91a99")) && !wpn::validToken("short"), "Broken token");
    for (int i = 0; i < 200; ++i)
        require(wpn::validToken(wpn::text(wpn::makeToken())), "Our own token");

    const auto frame = bytes("c6124d0e71182b1ae90300330205080c0053000277706e707465737400");
    const auto head = wpn::unpackFrame(frame);
    require(wpn::dotted(head.ip) == "198.18.77.14" && head.udp == 6257 && head.tcp == 6699 && head.sequence == 0x330003e9 &&
            head.hop == 2 && head.links == 5 && head.seats == 8 && head.length == 12, "Frame of an original client");
    require(wpn::pack(head, std::string_view(frame).substr(17)) == frame, "Frame in both directions");
    require(wpn::checksum(bytes("5300036d6574616c6c6963610000")) == 0x60011d5a, "Checksum");
    // An hour of searches as fast as allowed never reaches the limits of the others.
    std::deque<std::chrono::steady_clock::time_point> sent;
    const std::chrono::steady_clock::time_point begin{};
    for (int second = 0; second < 3600; ++second) {
        const auto now = begin + std::chrono::seconds(second);
        while (wpn::roomToFlood(sent, now))
            sent.push_back(now);
        for (const auto &[time, most] : {std::pair{60, 31}, {120, 51}, {300, 111}, {600, 181}})
            require(std::count_if(sent.begin(), sent.end(), [&](auto at) { return now - at < std::chrono::seconds(time); }) < most, "Too many frames for the others");
    }
    require(sent.size() > 950, "But close to them: " + std::to_string(sent.size()));
    require(wpn::hopLimit('B') == 12 && wpn::hopLimit('N') == 11 && wpn::hopLimit('O') == 10 && wpn::hopLimit('S') == 9, "Hop limits");

    const auto chain = bytes("1c2e2bb8569d806c1251dcc9262f29bb2785ab861353fac99c23c83a295d6437a67e4961857937deb4fbb1be11a8d2e3");
    std::string records;
    for (const auto &node : wpn::unsealNodes(chain))
        records += wpn::pack(node);
    require(records == bytes("0a01020371182b1a01021e00c000024d71182b1a0003a00fc633640570172c1a0404ffff"), "List of a peer cache");
    const auto nodes = wpn::unpackNodes(records);
    const auto again = wpn::unsealNodes(wpn::sealNodes(nodes));
    require(again.size() == 3 && again[1].ip == nodes[1].ip && again[2].age == 0xffff, "List in both directions");
    require(wpn::unsealNodes("short").empty() && wpn::unsealNodes(std::string(12, 'x')).empty(), "Short lists");

    require(wpn::peerId(0xc6124d0b, 6257) == "WinMX 0b4d12c61871", "Peer name");
    const auto peer = wpn::parsePeerId("WinMX 0b4d12c61871");
    require(peer && peer->first == 0xc6124d0b && peer->second == 6257, "Peer name in both directions");
    require(!wpn::parsePeerId("WinMX 0b4d12c6187") && !wpn::parsePeerId("WinMX 0b4d12c6187g") && !wpn::parsePeerId(""), "Broken peer names");

    std::istringstream outside("network 8.8.8.0/24\n");
    try {
        TestNetwork::read(outside);
        require(false, "A test network must not use public addresses");
    } catch (const std::runtime_error &error) {
        require(std::string_view(error.what()).find("reserved") != std::string_view::npos, error.what());
    }
    if (!WpnPrimary::publicAllowed()) {
        bool refused = false;
        try {
            WpnPrimary primary({}, std::make_shared<DataPort>(0, true));
        } catch (const std::runtime_error &) {
            refused = true;
        }
        require(refused, "Without a test network there is no primary mode");
    }
}

void matching()
{
    const auto file = [](std::string path, unsigned bitrate = 24, unsigned frequency = 16000, unsigned seconds = 600) {
        wpn::IndexedFile out;
        out.path = path;
        out.lower = wpn::lowered(std::move(path));
        out.hash = std::string(16, 'h') + std::string(4, '\0');
        out.bitrate = static_cast<std::uint16_t>(bitrate);
        out.frequency = frequency;
        out.seconds = seconds;
        return out;
    };
    const auto song = file("Music\\Some Band - First Song (live).mp3", 192, 44100, 200);
    const auto finds = [&](std::string_view words, unsigned media = 0) { return wpn::Query::words(words, media).matches(song); };
    require(finds("band") && finds("BAND first") && finds("song some") && finds("\"first song\"") && finds("ban"), "Words in any order");
    require(!finds("irst") && !finds("band second") && !finds("fir"), "Only whole words, or all but one letter");
    require(finds("~irst") && finds("band -second") && !finds("band -first"), "Signs before words");
    require(!finds("mp3") && !finds("the of") && !finds("-first") && !finds("") && !finds("a"), "Searches that say nothing find nothing");
    require(finds("band mp3") && finds("band", 2) && !finds("band", 1) && !finds("band", 3) && finds("band", 57), "Kind of file");
    require(finds("band", 23) && finds("band", 21) && !finds("band", 24) && finds("band", 37), "Bitrate");
    require(wpn::Query::digest(std::string(16, 'h')).matches(song) && !wpn::Query::digest(std::string(16, 'x')).matches(song), "By hash");
    require(file("a.txt").tail().size() == 25 && song.tail().size() == 36, "Media fields only where there are any");
}

unsigned area = 0; // The scenarios run at the same time, each with its own addresses.
std::string place(unsigned number) { return "127." + std::to_string(area) + ".0." + std::to_string(number); }

struct User {
    WpnSecondary link;
    std::vector<SecondaryEvent> events;

    bool saw(Kind kind, const std::function<bool(const SecondaryEvent &)> &like, std::chrono::milliseconds limit = 8s)
    {
        return until(limit, [&] {
            for (auto &event : link.drain())
                events.push_back(std::move(event));
            return std::any_of(events.begin(), events.end(), [&](const auto &event) { return event.kind == kind && like(event); });
        });
    }
    bool online() { return until(10s, [&] { return link.stats().state == SecondaryStats::State::Online; }); }
    std::string name() const { return link.stats().assignedName; }
    void share(const std::string &path)
    {
        WpnShareRecord record{path, "abababababababababababababababab00100000", 4096};
        require(link.publish({record}, link.stats().sessionId), "Sharing " + path);
    }
};

struct Station {
    std::shared_ptr<DataPort> port;
    std::unique_ptr<WpnPrimary> primary;
    User user;
    std::string host;

    Station(unsigned number, std::vector<unsigned> known, PrimaryLimits limits = {}) : host(place(number))
    {
        PrimaryConfig config;
        config.bind = host;
        config.udpPort = static_cast<std::uint16_t>(26257 + number);
        config.limits = limits;
        for (const auto other : known)
            config.nodes.push_back({place(other), 26699, EncryptionPolicy::AllowUnencrypted,
                                    static_cast<std::uint16_t>(26257 + other)});
        port = std::make_shared<DataPort>(static_cast<std::uint16_t>(26699), false, host);
        primary = std::make_unique<WpnPrimary>(std::move(config), port);
        require(user.link.connectPrimary(primary->attach(), "user" + std::to_string(number * 111), 8, {}, 26699) && user.online(),
                "The own user of " + host + " is online");
    }
    std::size_t links() const { return primary->status().links.size(); }
};

void useLoopback()
{
    TestNetwork network;
    network.ranges.push_back({0x7f000000, 0x7fffffff});
    TestNetwork::use(network);
}

std::string idOf(const std::string &host, unsigned number)
{
    auto id = wpn::peerId(wpn::parseAddress(host), static_cast<std::uint16_t>(26257 + number)).substr(6);
    for (auto &c : id)
        c = c >= 'a' ? static_cast<char>(c - 32) : c;
    return id;
}

void network()
{
    useLoopback();
    PrimaryLimits few;
    few.links = 4; // Each one looks for two, so searches have to travel.
    std::vector<std::unique_ptr<Station>> stations;
    for (unsigned i = 2; i <= 6; ++i)
        stations.push_back(std::make_unique<Station>(i, i == 2 ? std::vector<unsigned>{3} : std::vector<unsigned>{i - 1}, few));
    const bool linked = until(40s, [&] { return std::all_of(stations.begin(), stations.end(), [](const auto &s) { return s->links() > 0; }); });
    if (!linked)
        for (const auto &station : stations) {
            const auto now = station->primary->status();
            std::cerr << station->host << " as " << now.address << " known " << now.known << " malformed " << now.malformed << " refused " << now.refused;
            for (const auto &link : now.links)
                std::cerr << " link " << link.address;
            std::cerr << '\n';
        }
    require(linked, "All primary users are linked");
    for (const auto &station : stations)
        require(station->primary->status().address == station->host, "Each one learned its address from the others");

    User guest, far;
    const auto guestOf = [](User &user, const Station &station, const char *name) {
        SecondaryConfig config;
        config.endpoint = {station.host, 26699, EncryptionPolicy::AllowUnencrypted, {}};
        config.nickname = name;
        config.lineType = 6;
        config.incomingPort = 26699;
        require(user.link.connect(config) && user.online(), std::string(name) + " is online");
    };
    guestOf(guest, *stations.front(), "guest100");
    guestOf(far, *stations.back(), "faraway200");
    require(until(5s, [&] { return stations.back()->primary->status().guests.size() == 1; }), "The own user is not counted as a guest");

    far.share("Folder\\distant treasure map.txt");
    stations[2]->user.share("Folder\\middle treasure chest.txt");
    require(until(5s, [&] { return stations.back()->primary->status().files == 1 && stations[2]->primary->status().files == 1; }), "Files are listed");
    const auto found = [](const char *part) { return [part](const SecondaryEvent &e) { return e.path.find(part) != std::string::npos; }; };
    require(until(30s, [&] { // The chain can still be closing a gap.
        static std::uint32_t id = 10;
        guest.link.search(++id, "treasure");
        return guest.saw(Kind::SearchHit, found("distant"), 5s) && guest.saw(Kind::SearchHit, found("middle"), 5s);
    }), "A search reaches everybody");
    const std::optional<SecondaryEvent> hit = *std::find_if(guest.events.begin(), guest.events.end(), [&](const auto &e) { return e.kind == Kind::SearchHit && found("distant")(e); });
    require(hit->user == far.name() && hit->peerId == idOf(stations.back()->host, 6) && hit->size == 4096, "Result names the right user: " + hit->user + " " + hit->peerId + " " + std::to_string(hit->size) + " wanted " + far.name() + " " + idOf(stations.back()->host, 6));
    std::size_t copies = 0;
    for (const auto &event : guest.events)
        copies += event.kind == Kind::SearchHit && event.searchId == hit->searchId && found("distant")(event);
    require(copies == 1, "No result comes twice");
    require(stations.front()->user.link.searchHash(5, "abababababababababababababababab") &&
            stations.front()->user.saw(Kind::SearchHit, found("distant")), "Search by hash");

    require(guest.link.whois(hit->peerId, far.name()) && guest.saw(Kind::Whois, [&](const auto &e) { return e.user == far.name(); }), "Whois");
    require(guest.link.whois(hit->peerId, "nobody123_12345") && guest.saw(Kind::WhoisFailed, [](const auto &e) { return e.user == "nobody123_12345"; }, 3s), "Whois of nobody");
    require(guest.link.sendPrivateMessage(hit->peerId, far.name(), "Hello there") &&
            far.saw(Kind::PrivateMessage, [&](const auto &e) { return e.text == "Hello there" && e.user == guest.name(); }), "Private message");
    require(guest.saw(Kind::PrivateReceipt, [&](const auto &e) { return e.user == far.name() && !e.text.empty(); }), "Its receipt");
    require(guest.link.browse(hit->peerId, far.name()) && guest.saw(Kind::BrowseEntry, found("distant")) &&
            guest.saw(Kind::BrowseEnd, [](const auto &) { return true; }), "File list");
    require(guest.link.requestDownload(hit->peerId, far.name(), hit->path, true) &&
            far.saw(Kind::UploadRequested, [&](const auto &e) { return e.user == guest.name() && e.path == "Folder\\distant treasure map.txt" && e.enterQueue; }), "Request for a file");
    require(far.link.reportUploadQueue(idOf(stations.front()->host, 2), guest.name(), hit->path, 3) &&
            guest.saw(Kind::DownloadQueued, [](const auto &e) { return e.queuePosition == std::uint16_t{3}; }), "Place in the queue");
    require(far.link.confirmUpload(idOf(stations.front()->host, 2), guest.name(), hit->path) &&
            guest.saw(Kind::DownloadReady, [](const auto &) { return true; }), "The file is ready");

    // Two users of the same primary user.
    require(guest.link.sendPrivateMessage(idOf(stations.front()->host, 2), stations.front()->user.name(), "Neighbour") &&
            stations.front()->user.saw(Kind::PrivateMessage, [](const auto &e) { return e.text == "Neighbour"; }), "Message next door");

    stations.back()->primary->setRoom(PrimaryRoom{"Test Room", "A topic", 3, 50, 0});
    require(guest.link.listRooms() && guest.saw(Kind::Room, [](const auto &e) { return e.path.rfind("Test Room_", 0) == 0 && e.users == 3 && e.text == "A topic"; }), "Channel list");

    // The middle disappears. The ends have to find each other again.
    const auto gone = stations[2]->host;
    stations.erase(stations.begin() + 2);
    require(until(5s, [&] {
        return std::none_of(stations.begin(), stations.end(), [&](const auto &station) {
            const auto now = station->primary->status();
            return std::any_of(now.links.begin(), now.links.end(), [&](const auto &link) { return link.address == gone; });
        });
    }), "The gap is noticed");
    guest.events.clear();
    std::uint32_t id = 1000;
    require(until(60s, [&] {
        guest.link.search(++id, "distant map");
        const bool ok = guest.saw(Kind::SearchHit, found("distant"), 4s);
        std::this_thread::sleep_for(ok ? 0ms : 3s);
        return ok;
    }), "The network recovers from a loss");
    // A guest reconnects.
    guest.link.disconnect();
    require(until(5s, [&] { return stations.front()->primary->status().guests.empty(); }), "The guest is gone");
    guestOf(guest, *stations.front(), "guest100");
}

// The number to begin with changed from 8, or 4 on the public network, to 10.
void savedLinks()
{
    const auto folder = std::filesystem::temp_directory_path() / ("ironmx-links-" + std::to_string(::getpid()));
    {
        Settings settings(folder);
        const auto write = [&](const std::string &text) {
            sqlite3 *raw = nullptr;
            require(sqlite3_open((folder / "state.sqlite3").c_str(), &raw) == SQLITE_OK, "Open the settings");
            sqlite3_exec(raw, ("INSERT OR REPLACE INTO preferences(key,value) VALUES('wpn_primary','" + text + "')").c_str(), nullptr, nullptr, nullptr);
            sqlite3_close(raw);
        };
        require(settings.primary().limits.links == 10, "New settings");
        for (const char *old : {"1 4 0 16 50 64 256 20", "1 8 0 16 50 64 256 20"}) {
            write(old);
            const auto read = settings.primary();
            require(read.wanted && read.limits.links == 10 && read.limits.timeout == 20, "The old number to begin with, and the rest as saved");
        }
        write("1 6 0 16 50 64 256 15");
        require(settings.primary().limits.links == 6, "Somebody's own number stays");
        for (const unsigned links : {4u, 8u, 10u}) {
            auto value = settings.primary();
            value.limits.links = links;
            settings.setPrimary(value);
            require(settings.primary().limits.links == links, "What is chosen now stays");
        }
        PrimaryLimits most;
        most.links = 99;
        require(most.checked().links == (WpnPrimary::publicLimits() ? 10 : 16), "The most");
        most.links = 1;
        require(most.checked().links == 4, "The least");
    }
    std::filesystem::remove_all(folder);
}

void limits()
{
    savedLinks();
    useLoopback();
    PrimaryLimits small;
    small.secondaries = 2;
    small.timeout = 5;
    small.memoryMiB = 16;
    Station station(2, {}, small);
    User a, b, c;
    SecondaryConfig config;
    config.endpoint = {station.host, 26699, EncryptionPolicy::AllowUnencrypted, {}};
    config.nickname = "somebody123";
    require(a.link.connect(config) && a.online() && b.link.connect(config) && b.online(), "Two guests");
    require(a.name() != b.name(), "Everybody has a name of their own");
    require(c.link.connect(config) && until(5s, [&] { return c.link.stats().state == SecondaryStats::State::Offline && !c.link.stats().diagnostic.empty(); }), "The third is sent away");
    require(until(3s, [&] { return station.primary->status().guests.size() == 2 && station.primary->status().refused == 1; }), "And counted");
    a.link.disconnect();
    require(until(5s, [&] { return station.primary->status().guests.size() == 1; }) && c.link.connect(config) && c.online(), "Then there is a place");

    c.link.disconnect();
    for (int i = 0; i < 100; ++i) { // The state of the last connection must not look like that of the new one.
        a.link.disconnect();
        require(a.link.connect(config), "Quick reconnect");
        require(a.link.stats().diagnostic != "Disconnected", "A new connection is seen at once");
        std::this_thread::sleep_for(2ms);
    }
    a.link.disconnect();
    require(until(5s, [&] { return station.primary->status().guests.size() == 1; }), "Quick reconnects leave nothing behind");
    for (std::uint32_t i = 1; i <= 25; ++i)
        b.link.search(i, "words number" + std::to_string(i));
    require(until(5s, [&] { return station.primary->status().searchesDropped >= 15; }) && station.primary->status().searchesOwn == 10, "Ten searches a minute for a guest");
    small.secondaries = 0;
    station.primary->setLimits(small);
    require(until(5s, [&] { return station.primary->status().guests.empty(); }), "A lower limit takes effect");
    require(station.user.link.stats().state == SecondaryStats::State::Online, "But not for us");

    // Connections that say nothing are closed. The port gives them 12 seconds.
    asio::io_context io;
    std::vector<asio::ip::tcp::socket> silent;
    const asio::ip::tcp::endpoint there(asio::ip::make_address(station.host), 26699);
    for (int i = 0; i < 40; ++i)
        silent.emplace_back(io).connect(there);
    require(until(18s, [&] {
        return std::all_of(silent.begin(), silent.end(), [](auto &socket) {
            char byte;
            std::error_code error;
            socket.non_blocking(true);
            for (int i = 0; i < 4 && !error; ++i)
                socket.read_some(asio::buffer(&byte, 1), error);
            return error && error != asio::error::would_block;
        });
    }), "Silent connections do not stay");
}

// A connection as another primary user, by hand.
auto neighbour(asio::io_context &io, unsigned from, const std::string &to)
{
    asio::ip::tcp::socket socket(io);
    socket.open(asio::ip::tcp::v4());
    socket.bind({asio::ip::make_address(place(from)), 0});
    socket.connect({asio::ip::make_address(to), 26699});
    winmx_cipher::Block key{};
    std::array<char, 1> digit;
    asio::read(socket, asio::buffer(digit));
    winmx_cipher::makeBlock(key, winmx_cipher::Role::LinkClient);
    asio::write(socket, asio::buffer(key));
    asio::read(socket, asio::buffer(key));
    return std::pair(std::move(socket), winmx_cipher::linkServerKeys(key));
}

// The public peer caches send everything at once, read nothing, close, and are silent on UDP.
void cache()
{
    useLoopback();
    Station other(3, {});
    asio::io_context io;
    asio::ip::tcp::acceptor door(io, {asio::ip::make_address(place(2)), 7950});
    auto served = std::async(std::launch::async, [&] {
        door.accept().close(); // The first one fails.
        auto caller = door.accept();
        winmx_cipher::Block key{};
        winmx_cipher::makeBlock(key, winmx_cipher::Role::Cache);
        std::vector<wpn::Node> nodes{{wpn::parseAddress(place(90)), 6257, 6699, 2, 2, 0}, {wpn::parseAddress(other.host), 26260, 26699, 2, 2, 0}};
        const auto list = "8" + std::string(key.begin(), key.end()) + wpn::sealNodes(nodes);
        std::this_thread::sleep_for(500ms); // Time for a caller who would say something first.
        const auto heard = caller.available();
        asio::write(caller, asio::buffer(list));
        caller.close();
        return heard;
    });
    PrimaryConfig config;
    config.bind = place(4);
    config.udpPort = 26261;
    config.caches = {place(2)};
    auto port = std::make_shared<DataPort>(static_cast<std::uint16_t>(26699), false, config.bind);
    WpnPrimary primary(std::move(config), port);
    require(until(30s, [&] { return primary.status().links.size() == 1; }), "Linked through the list, past a dead entry");
    require(served.get() == 0, "Nothing is written to a cache that answers by itself");
    const auto now = primary.status();
    // Both may call at once. Then the call of the lower address stays.
    require(now.lists == 1 && now.listsFailed == 1 && now.made == 1 && now.asked >= 1, "The steps are counted");
    std::string news;
    for (const auto &line : primary.news())
        news += line + '\n';
    require(news.find("a list with 2 entries") != std::string::npos && news.find(": connected, ") != std::string::npos, "They are told: " + news);
    require(news.find("127.") == std::string::npos, "Without addresses");
}

// Many users answer one search at once, more than the limit for traffic of others allows.
void burst()
{
    useLoopback();
    PrimaryLimits small;
    small.kibPerSecond = 16;
    Station station(2, {}, small), friendly(3, {2}); // The second one tells us our address.
    require(until(30s, [&] { return station.links() == 1; }), "Linked");
    asio::io_context io;
    auto [socket, keys] = neighbour(io, 9, station.host);
    require(until(5s, [&] { return station.links() == 2; }), "Linked by hand");
    require(station.user.link.search(1, "crystal lamp"), "Asked");
    std::uint32_t sequence = 0;
    while (!sequence) {
        std::string head(wpn::frameSize, '\0');
        asio::read(socket, asio::buffer(head));
        winmx_cipher::decrypt(head.data(), head.size(), keys.transmit);
        const auto frame = wpn::unpackFrame(head);
        std::string body(frame.length, '\0');
        asio::read(socket, asio::buffer(body));
        winmx_cipher::decrypt(body.data(), body.size(), keys.transmit);
        if (body[0] == 'S' || body[0] == 'T')
            sequence = frame.sequence;
    }
    const auto send = [&](std::uint32_t token, unsigned count) {
        for (unsigned from = 0; from < 40; ++from) {
            asio::ip::udp::socket out(io, {asio::ip::make_address(place(20 + from)), 6257});
            for (unsigned i = 0; i < count / 40; ++i) {
                const auto number = [](std::uint32_t value) { return std::string{static_cast<char>(value), static_cast<char>(value >> 8), static_cast<char>(value >> 16), static_cast<char>(value >> 24)}; };
                const auto name = "Folder\\crystal lamp " + std::to_string(from * 1000 + i) + ".bin";
                const auto data = "N" + number(token) + name + '\0' + std::string(16, 'h') + number(5000) + number(5000) + '\0' + '\x05' +
                                  std::string("\x7f\x01\x01\x01", 4) + "someone" + std::to_string(from) + "_12345" + '\0' + "4 of 4 available" + '\0';
                out.send_to(asio::buffer(wpn::seal(data)), {asio::ip::make_address(station.host), 26259});
            }
        }
    };
    send(sequence, 1200);
    std::size_t hits = 0;
    require(until(10s, [&] {
        for (const auto &event : station.user.link.drain())
            hits += event.kind == Kind::SearchHit;
        return hits == 1200;
    }), "Every answer arrives: " + std::to_string(hits) + " of 1200");
    const auto before = station.primary->status();
    require(before.overBudget == 0 && before.links.size() == 2, "Nothing was dropped");
    send(sequence + 1, 1200); // Nobody asked for these.
    require(until(5s, [&] { return station.primary->status().overBudget > 500; }), "The limit holds for everything else");
    require(station.links() == 2, "The links stay");
}

// One neighbour fills the queue for searches with invented users. Another one still gets an answer.
void fair()
{
    useLoopback();
    PrimaryLimits small;
    small.searches = 5;
    small.pending = 32;
    small.kibPerSecond = 1024;
    Station station(2, {}, small), friendly(3, {2});
    require(until(30s, [&] { return station.links() == 1; }), "Linked");
    station.user.share("Folder\\rare thing.txt");
    require(until(5s, [&] { return station.primary->status().files == 1; }), "Listed");
    asio::io_context io;
    auto [socket, keys] = neighbour(io, 9, station.host);
    std::atomic<bool> done = false;
    auto flood = std::async(std::launch::async, [&, &socket = socket, &keys = keys] {
        std::error_code error;
        for (std::uint32_t i = 0; !done && !error; ++i) {
            wpn::Frame frame;
            frame.ip = 0x7f020000u + i % 3000;
            frame.udp = 6257;
            frame.tcp = 6699;
            frame.sequence = i;
            frame.hop = 3;
            auto bytes = wpn::pack(frame, "S" + std::string(2, '\0') + "word" + std::to_string(i) + '\0' + '\0');
            winmx_cipher::encrypt(bytes.data(), bytes.size(), keys.receive);
            asio::write(socket, asio::buffer(bytes), error);
            std::this_thread::sleep_for(1ms);
        }
    });
    require(until(10s, [&] { return station.primary->status().searchesDropped > 200; }), "The queue is full");
    friendly.user.link.search(1, "rare thing");
    const bool answered = friendly.user.saw(Kind::SearchHit, [](const auto &e) { return e.path.find("rare") != std::string::npos; }, 14s);
    const auto after = station.primary->status();
    done = true;
    flood.wait();
    require(answered, "The other neighbour gets an answer");
    require(after.waiting < 5 * 32, "The queue keeps its limit");
}

void hostile()
{
    useLoopback();
    PrimaryLimits small;
    small.memoryMiB = 16;
    small.pending = 64;
    small.kibPerSecond = 1024;
    Station station(2, {}, small), friendly(3, {2}, small);
    require(until(30s, [&] { return station.links() == 1; }), "Linked");
    asio::io_context io;
    std::mt19937 random(7);
    const auto noise = [&](std::size_t size) {
        std::string out(size, '\0');
        for (auto &c : out)
            c = static_cast<char>(random());
        return out;
    };
    const asio::ip::tcp::endpoint there(asio::ip::make_address(station.host), 26699);
    const auto call = [&](const std::string &from) {
        asio::ip::tcp::socket socket(io);
        socket.open(asio::ip::tcp::v4());
        socket.bind({asio::ip::make_address(from), 0});
        socket.connect(there);
        return socket;
    };
    const auto dead = [](asio::ip::tcp::socket &socket) {
        return until(20s, [&] {
            std::array<char, 4096> data;
            std::error_code error;
            socket.non_blocking(true);
            socket.read_some(asio::buffer(data), error);
            return error && error != asio::error::would_block;
        });
    };
    std::error_code ignored;

    // Not a key, and keys with noise behind them.
    for (int i = 0; i < 30; ++i) {
        auto socket = call(place(9));
        asio::write(socket, asio::buffer(noise(16 + random() % 300)), ignored);
        require(dead(socket), "Noise ends the connection");
    }
    for (const auto role : {winmx_cipher::Role::LinkClient, winmx_cipher::Role::SecondaryClient})
        for (int i = 0; i < 10; ++i) {
            auto socket = call(place(9));
            winmx_cipher::Block key;
            for (auto &byte : key)
                byte = static_cast<unsigned char>(random());
            winmx_cipher::makeBlock(key, role);
            asio::write(socket, asio::buffer(key), ignored);
            asio::write(socket, asio::buffer(noise(20000)), ignored);
            require(dead(socket), "Noise after a key ends the connection");
        }

    // Somebody who speaks the language and floods.
    auto [socket, keys] = neighbour(io, 9, station.host);
    const auto before = friendly.primary->status();
    std::uint32_t sequence = 5000;
    std::string stream;
    for (int i = 0; i < 20000; ++i) {
        wpn::Frame frame;
        // The first ones come from one user, the others from many invented ones.
        frame.ip = i < 5000 ? wpn::parseAddress(place(9)) : 0x7f010000u + static_cast<std::uint32_t>(random() % 60000);
        frame.udp = 6257;
        frame.tcp = 6699;
        frame.sequence = sequence++;
        frame.hop = i < 5000 ? 0 : 3;
        auto bytes = wpn::pack(frame, i % 7 ? "S" + std::string(2, '\0') + "word" + std::to_string(i) + '\0' + '\0' : noise(1 + random() % 200));
        winmx_cipher::encrypt(bytes.data(), bytes.size(), keys.receive);
        stream += bytes;
    }
    auto writer = std::async(std::launch::async, [&] {
        std::error_code error;
        asio::write(socket, asio::buffer(stream), error);
    });

    // And noise by UDP, also with the right cipher.
    asio::ip::udp::socket packets(io, {asio::ip::make_address(place(10)), 0});
    const asio::ip::udp::endpoint door(asio::ip::make_address(station.host), 26259);
    for (int i = 0; i < 20000; ++i) {
        const auto body = std::string(1, "ABCDEGJKLMNS2345"[random() % 16]) + (i % 3 ? wpn::text(wpn::makeToken()) : std::string()) + noise(random() % 60);
        packets.send_to(asio::buffer(i % 5 ? wpn::seal(body) : body), door, 0, ignored);
        if (i % 200 == 0)
            std::this_thread::sleep_for(1ms);
    }
    std::uint64_t peak = 0;
    for (int i = 0; i < 100; ++i) {
        peak = std::max(peak, station.primary->status().memory);
        std::this_thread::sleep_for(50ms);
    }
    const auto after = station.primary->status();
    std::cout << "peak " << peak << " malformed " << after.malformed << " over " << after.overBudget << " duplicates " << after.duplicates
              << " dropped " << after.searchesDropped << " known " << after.known << " relayed " << after.framesRelayed << std::endl;
    require(peak < 16 * 1024 * 1024 && after.known <= 4000 && after.waiting <= 5 * 64, "Tables stay within their limits");
    require(after.malformed > 1000, "Malformed packets are counted");
    std::uint64_t kinds = 0;
    for (const auto &[kind, item] : after.odd)
        kinds += item.count;
    require(kinds == after.malformed && after.odd.size() <= 33 && after.odd.count("UDP not in the cipher") && after.odd.count("UDP A"), "Malformed packets are counted by kind");
    require(friendly.primary->status().framesRelayed == before.framesRelayed && after.duplicates >= 4000, "One flooding user is cut off");
    socket.shutdown(asio::ip::tcp::socket::shutdown_both, ignored);
    writer.wait();
    socket.close();
    // It still works for everybody else.
    friendly.user.share("Folder\\still working.txt");
    require(until(40s, [&] {
        static std::uint32_t id = 0;
        station.user.link.search(++id, "still working");
        return station.user.saw(Kind::SearchHit, [](const auto &e) { return e.path.find("still working") != std::string::npos; }, 5s);
    }), "The network still works");
}

// Speaks to a channel the way the specification describes the original client.
struct Talker {
    asio::ip::tcp::socket socket;
    winmx_cipher::Keys keys{};
    std::vector<std::pair<std::uint16_t, std::string>> frames;
    bool ended = false;
    std::string input;

    Talker(asio::io_context &io, const std::string &from, const std::string &to) : socket(io)
    {
        socket.open(asio::ip::tcp::v4());
        socket.bind({asio::ip::make_address(from), 0});
        socket.connect({asio::ip::make_address(to), 26699});
        char digit;
        asio::read(socket, asio::buffer(&digit, 1));
        winmx_cipher::Block key{};
        for (std::size_t i = 0; i < key.size(); ++i)
            key[i] = static_cast<unsigned char>(i * 31 + 5);
        winmx_cipher::makeBlock(key, winmx_cipher::Role::Client);
        asio::write(socket, asio::buffer(key));
        std::error_code error;
        asio::read(socket, asio::buffer(key), error);
        ended = !!error;
        if (ended)
            return;
        require(winmx_cipher::isBlock(key, winmx_cipher::Role::Server), "Key block of a channel");
        keys = winmx_cipher::serverKeys(key);
        socket.non_blocking(true);
    }
    void send(std::uint16_t type, const std::string &body)
    {
        auto bytes = *encodeFrame(LegacyWire::Wpn, type, body);
        winmx_cipher::encrypt(bytes.data(), bytes.size(), keys.receive);
        std::error_code ignored;
        asio::write(socket, asio::buffer(bytes), ignored);
    }
    void login(const std::string &room, const std::string &name, const std::string &address = std::string(6, '\0'))
    {
        send(0x13ed, "1");
        send(0x0064, room + '\0' + std::string("\6\0", 2) + address + std::string("\3\0\0\0", 4) + name + '\0');
    }
    void take()
    {
        std::array<char, 4096> data;
        std::error_code error;
        const auto size = socket.read_some(asio::buffer(data), error);
        if (error && error != asio::error::would_block)
            ended = true;
        winmx_cipher::decrypt(data.data(), size, keys.transmit);
        input.append(data.data(), size);
        while (input.size() >= 4) {
            const auto at = [&](std::size_t i) { return static_cast<std::size_t>(static_cast<unsigned char>(input[i])); };
            const auto length = at(2) + 256 * at(3);
            if (input.size() < 4 + length)
                break;
            frames.emplace_back(static_cast<std::uint16_t>(at(0) + 256 * at(1)), input.substr(4, length));
            input.erase(0, 4 + length);
        }
    }
    bool saw(std::uint16_t type, const std::string &body, std::chrono::milliseconds limit = 4s)
    {
        return until(limit, [&] {
            take();
            return std::any_of(frames.begin(), frames.end(), [&](const auto &frame) { return frame.first == type && frame.second == body; });
        });
    }
    bool closed(std::chrono::milliseconds limit = 4s) { return until(limit, [&] { take(); return ended; }); }
};

void rooms()
{
    useLoopback();
    Station station(2, {}), other(3, {2});
    require(until(30s, [&] { return station.links() == 1 && !station.primary->status().address.empty(); }), "Linked");
    asio::io_context io;
    require(Talker(io, place(20), station.host).ended, "Without a channel nobody gets in");

    FixtureRoomHost host(RoomTransport::Native);
    RoomHostConfig config;
    config.room = "My Parlour";
    config.topic = "A topic";
    config.motd = "Welcome all";
    config.capacity = 4;
    config.encryption = EncryptionPolicy::AllowUnencrypted;
    const auto refused = [&] { try { host.open(config); return false; } catch (const std::invalid_argument &) { return true; } };
    require(refused(), "A channel on the network needs somebody who hosts it");
    config.self = RoomSelf{"nodigits", station.host, 26259, 5, 7};
    require(refused(), "Whose name has the form of the network");
    const auto own = station.user.name();
    config.self->name = own;
    host.open(config);
    station.primary->setRoom(PrimaryRoom{config.room, config.topic, host.users(), config.capacity, 0}, host.calls());
    require(host.users() == 1, "The host counts as a user");

    // The list, asked for at another primary user. It names our address and port.
    const auto token = "My Parlour_" + idOf(station.host, 2).substr(0, 8) + "684B";
    require(other.user.link.listRooms() && other.user.saw(Kind::Room, [&](const auto &e) { return e.path == token && e.users == 1 && e.capacity == 4 && e.text == "A topic"; }), "The channel is in the list");

    const std::string where("\x7f\0\0\1\x71\x18", 6), info("\6\0\3\0\0\0", 6);
    Talker ann(io, place(20), station.host), bob(io, place(21), station.host);
    ann.login(token, "Ann123_10001", where);
    require(ann.saw(0x0071, std::string("Ann123_10001\0", 13) + where + info + '\0'), "The new user hears of being in");
    const std::vector<std::uint16_t> order{0x0066, 0x0068, 0x012c, 0x0072, 0x0078, 0x0071};
    require(ann.frames.size() == order.size() && std::equal(order.begin(), order.end(), ann.frames.begin(), [](auto type, const auto &frame) { return type == frame.first; }), "In the published order");
    require(ann.frames[3].second.substr(0, own.size() + 1) == own + '\0' && ann.frames[3].second.back() == '\1', "The host is an operator in the list");
    bob.login("My Parlour_000000000000", "Bob456_20002"); // Through a router the address can be another one.
    require(bob.saw(0x0072, std::string("Ann123_10001\0", 13) + where + info + '\0') && ann.saw(0x0071, std::string("Bob456_20002\0", 13) + std::string(6, '\0') + info + '\0'), "They see each other");
    ann.send(0x1450, "hello from the original"); // Without a zero at the end.
    require(bob.saw(0x00c9, std::string("Ann123\0hello from the original\0\1", 32)), "A line carries the short name");
    ann.send(0x1450, "/me waves");
    require(bob.saw(0x00cb, std::string("Ann123\0waves\0", 13)), "An action");
    require(host.send("Good evening") && bob.saw(0x00c9, own.substr(0, own.size() - 6) + std::string("\0Good evening\0\1", 15)), "The host speaks under the own name");
    require(host.setRoomText("New topic", "Welcome all") && bob.saw(0x012c, std::string("New topic\0", 10)), "Topic");
    bob.send(0x0065, info.substr(0, 2) + where + info.substr(2) + std::string("Bob457_20002\0", 13));
    require(ann.saw(0x0074, std::string("Bob456_20002\0", 13) + std::string(6, '\0') + std::string("Bob457_20002\0", 13) + where + info + '\0'), "A new name and address");

    // Refused without a word.
    for (const auto &[room, name] : {std::pair<std::string, std::string>{"Other Room_000000000000", "Eve123_30003"}, {token, "Ann123_10009"}, {token, "eve"},
                                     {token, "Eve_30003"}, {token, own.substr(0, own.size() - 1) + "x"}}) {
        Talker eve(io, place(22), station.host);
        eve.login(room, name);
        require(eve.closed() && eve.frames.empty(), "Not admitted: " + room + " " + name);
    }
    Talker cat(io, place(23), station.host);
    cat.login(token, "Cat123_40004");
    require(cat.saw(0x0068, std::string(1, '\0')) && until(2s, [&] { return host.users() == 4; }), "The last place");
    require(Talker(io, place(24), station.host).ended, "A full channel closes at once");

    // A ban holds for the address and for the name.
    require(host.moderate(RoomModeration::Ban, "Cat123_40004") && cat.closed(), "Banned");
    require(Talker(io, place(23), station.host).ended, "The address cannot return");
    Talker again(io, place(25), station.host);
    again.login(token, "Cat123_41111");
    require(again.closed() && again.frames.empty(), "Nor the name with another number");

    // Somebody floods. The others stay, and the channel goes on.
    for (int i = 0; i < 200; ++i)
        bob.send(0x1450, "line " + std::to_string(i));
    require(bob.closed(), "Who floods is closed");
    ann.take();
    require(!ann.ended && ann.saw(0x0073, std::string("Bob457_20002\0", 13) + where), "The others see that");
    require(std::count_if(ann.frames.begin(), ann.frames.end(), [](const auto &f) { return f.first == 0x00c9 && f.second.find("line ") != f.second.npos; }) <= 12, "And only the first lines");
    std::vector<std::unique_ptr<Talker>> crowd; // Connections that never log in.
    unsigned in = 0;
    for (int i = 0; i < 8; ++i) {
        crowd.push_back(std::make_unique<Talker>(io, place(30), station.host));
        in += !crowd.back()->ended;
    }
    require(in == 5, "Five connections from one address, not " + std::to_string(in));
    crowd.clear();

    // The host gets another name after a new login.
    host.setSelf({"fresh123_55555", station.host, 26259, 5, 0});
    require(until(3s, [&] { ann.take(); return std::any_of(ann.frames.begin(), ann.frames.end(), [](const auto &f) { return f.first == 0x0074 && f.second.find("fresh123_55555") != f.second.npos; }); }), "Its new name");

    // Forged requests for the list must not turn us on somebody else.
    asio::ip::udp::socket victim(io, {asio::ip::make_address(place(99)), 7777});
    victim.non_blocking(true);
    asio::ip::tcp::socket link(io);
    link.open(asio::ip::tcp::v4());
    link.bind({asio::ip::make_address(place(9)), 0});
    link.connect({asio::ip::make_address(station.host), 26699});
    char digit;
    asio::read(link, asio::buffer(&digit, 1));
    winmx_cipher::Block key{};
    winmx_cipher::makeBlock(key, winmx_cipher::Role::LinkClient);
    asio::write(link, asio::buffer(key));
    asio::read(link, asio::buffer(key));
    auto keys = winmx_cipher::linkServerKeys(key);
    std::string stream;
    for (std::uint32_t i = 0; i < 300; ++i) { // Each from another invented user, all with the address of the victim's port.
        wpn::Frame frame;
        frame.ip = i % 10 ? 0x7f020000u + i : wpn::parseAddress(place(99));
        frame.udp = 7777;
        frame.tcp = 6699;
        frame.sequence = 9000 + i;
        frame.hop = 3;
        auto bytes = wpn::pack(frame, "N");
        winmx_cipher::encrypt(bytes.data(), bytes.size(), keys.receive);
        stream += bytes;
    }
    asio::write(link, asio::buffer(stream));
    std::this_thread::sleep_for(2s);
    int hits = 0;
    std::array<char, 2048> data;
    std::error_code error;
    for (;;) {
        victim.receive(asio::buffer(data), 0, error);
        if (error)
            break;
        ++hits;
    }
    require(hits > 0 && hits <= 14, "A few answers at most, not " + std::to_string(hits));

    station.primary->setRoom({});
    std::this_thread::sleep_for(200ms);
    require(Talker(io, place(26), station.host).ended, "Closed for new users");
    auto calls = host.calls();
    host.stop();
    require(ann.closed() && until(2s, [&] { return host.users() == 0; }), "The channel ends");
    station.primary->setRoom(PrimaryRoom{"Ghost", "", 1, 5, 0}, calls);
    std::this_thread::sleep_for(200ms);
    require(Talker(io, place(27), station.host).ended, "A closed channel takes nobody");
}

void guests()
{
    const PrimaryGuests list{true, PrimaryGuests::read(" 192.0.2.7 \n198.51.100.0/24\n\nFriend123\nFriend123\n")};
    const auto ip = [](const char *text) { return wpn::parseAddress(text); };
    require(list.allowed.size() == 3 && list.names() && list.address(ip("192.0.2.7")) && !list.address(ip("192.0.2.8")) && list.address(ip("198.51.100.200")) && !list.address(ip("198.51.101.0")), "Addresses");
    require(list.name("friend123") && !list.name("friend12") && !list.name("192.0.2.7") && !list.name(""), "Names");
    require(PrimaryGuests{}.address(1) && PrimaryGuests{}.name("x") && !PrimaryGuests{true, {}}.address(1) && !PrimaryGuests{true, {}}.name("x"), "An empty list admits nobody");
    for (const char *wrong : {"192.0.2", "192.0.2.0/33", "0.0.0.0/0", "192.0.2.0/", "300.1.1.1", "two words", "a", "bad\x01name", "1234"})
        try {
            PrimaryGuests::read(wrong);
            require(false, std::string("Accepted: ") + wrong);
        } catch (const std::runtime_error &error) {
            require(std::string_view(error.what()).rfind("This is neither", 0) == 0, error.what());
        }

    useLoopback();
    PrimaryLimits small;
    small.secondaries = 2;
    Station station(2, {}, small);
    station.primary->setGuests({true, {"invited777"}});
    std::this_thread::sleep_for(200ms);
    const auto call = [&](User &user, const char *name) {
        SecondaryConfig config;
        config.endpoint = {station.host, 26699, EncryptionPolicy::AllowUnencrypted, {}};
        config.nickname = name;
        return user.link.connect(config);
    };
    const auto offline = [](User &user) { return until(6s, [&] { return user.link.stats().state == SecondaryStats::State::Offline && !user.link.stats().diagnostic.empty(); }); };
    User invited, stranger;
    require(call(stranger, "stranger1") && offline(stranger), "A stranger is sent away");
    require(call(invited, "Invited777") && invited.online(), "The invited one is in");
    require(until(3s, [&] { const auto now = station.primary->status(); return now.turnedAway == 1 && now.guests.size() == 1; }), "Both are counted");
    asio::io_context io;
    std::vector<asio::ip::tcp::socket> squatters; // Strangers who never say a name do not take the places.
    for (unsigned i = 0; i < 7; ++i) {
        auto &socket = squatters.emplace_back(io);
        socket.open(asio::ip::tcp::v4());
        socket.bind({asio::ip::make_address(place(40 + i)), 0});
        socket.connect({asio::ip::make_address(station.host), 26699});
        winmx_cipher::Block key{};
        winmx_cipher::makeBlock(key, winmx_cipher::Role::SecondaryClient);
        asio::write(socket, asio::buffer(key));
    }
    std::this_thread::sleep_for(200ms);
    User second;
    require(call(second, "invited777") && second.online(), "There is still a place");
    station.primary->setGuests({true, {"192.0.2.1"}});
    require(until(3s, [&] { return station.primary->status().guests.empty(); }), "A new list takes effect at once");
    require(station.user.link.stats().state == SecondaryStats::State::Online, "But not on us");
    station.primary->setGuests({true, {"127.0.0.0/8"}});
    std::this_thread::sleep_for(200ms);
    stranger.link.disconnect();
    require(call(stranger, "stranger1") && stranger.online(), "By address the name does not matter");
}

// The own user has an index. Its files are found and listed without being announced.
void library()
{
    useLoopback();
    auto name = (std::filesystem::temp_directory_path() / "ironmx-library-XXXXXX").string();
    const auto home = std::filesystem::canonical(mkdtemp(name.data()));
    struct Remove { std::filesystem::path path; ~Remove() { std::filesystem::remove_all(path); } } remove{home};
    std::filesystem::create_directories(home / "Library" / "deep");
    std::filesystem::create_directories(home / "profile");
    for (int i = 0; i < 12000; ++i)
        std::ofstream(home / "Library" / ("entry " + std::to_string(i) + ".txt")) << "content of file number " << i;
    const auto hole = [&](const char *file, std::uint64_t size) {
        std::ofstream(home / "Library" / "deep" / file) << file;
        std::filesystem::resize_file(home / "Library" / "deep" / file, size);
    };
    hole("treasure three gigabytes.iso", 3221225472u);
    hole("treasure four gigabytes.iso", 4294967296u);
    const auto index = std::make_shared<ShareIndex>(home / "profile");
    ShareIndex::Progress progress;
    require(index->scan({{home / "Library", {}, true}}, progress), "Index");

    PrimaryLimits fast;
    fast.kibPerSecond = 1024;
    Station near(2, {3}, fast), far(3, {2}, fast);
    require(until(20s, [&] { return near.links() && far.links(); }), "Linked");
    far.primary->setLibrary(index);
    require(far.user.link.publish(index, 0, far.user.link.stats().sessionId), "The session knows the library");
    require(until(5s, [&] { return far.primary->status().files == 12001; }), "Files: " + std::to_string(far.primary->status().files));
    const auto found = [](const char *part) { return [part](const SecondaryEvent &e) { return e.path.find(part) != std::string::npos; }; };
    std::uint32_t id = 40;
    require(until(20s, [&] { near.user.link.search(++id, "treasure"); return near.user.saw(Kind::SearchHit, found("three"), 3s); }), "Search");
    const auto hit = *std::find_if(near.user.events.begin(), near.user.events.end(), found("three"));
    require(hit.size == 3221225472u && hit.user == far.user.name(), "The size in a result");
    require(!near.user.saw(Kind::SearchHit, found("four"), 1s), "A file that has no size on WinMX is not found");
    near.user.link.search(++id, "entry 77.txt");
    require(near.user.saw(Kind::SearchHit, found("entry 77.txt")), "One of many");
    require(near.user.link.whois(hit.peerId, far.user.name()) && near.user.saw(Kind::Whois, [&](const auto &e) { return e.user == far.user.name() && e.text.find("12001") != std::string::npos; }),
            "Their number: " + (near.user.events.empty() ? std::string{} : near.user.events.back().text));
    require(near.user.link.browse(hit.peerId, far.user.name()) && near.user.saw(Kind::BrowseEnd, [](const auto &) { return true; }, 60s), "A long file list");
    std::set<std::string> listed;
    for (const auto &event : near.user.events)
        if (event.kind == Kind::BrowseEntry)
            listed.insert(event.path);
    require(listed.size() == 12001, "All of it: " + std::to_string(listed.size()));
    require(near.user.link.requestDownload(hit.peerId, far.user.name(), hit.path, true) && far.user.saw(Kind::UploadRequested, found("three")), "Request for a file");
    far.primary->setLibrary(nullptr);
    require(until(5s, [&] { return far.primary->status().files == 0; }), "Sharing is off");
    near.user.events.clear();
    near.user.link.search(++id, "treasure");
    require(!near.user.saw(Kind::SearchHit, found("three"), 2s), "Nothing is found then");
}

} // namespace

int main(int argc, char **argv)
{
    const std::string_view name = argc == 2 ? argv[1] : "";
    try {
        if (name == "vectors") vectors();
        else if (name == "matching") matching();
        else if (name.substr(0, 7) == "network") area = name.size() > 7 ? 20 + static_cast<unsigned>(name[7] - '0') : 11, network();
        else if (name == "limits") area = 12, limits();
        else if (name == "rooms") area = 14, rooms();
        else if (name == "guests") area = 15, guests();
        else if (name == "cache") area = 17, cache();
        else if (name == "burst") area = 18, burst();
        else if (name == "fair") area = 16, fair();
        else if (name == "library") area = 19, library();
        else if (name == "hostile") area = 13, hostile();
        else throw std::runtime_error("vectors, matching, network, limits, rooms, guests, cache, burst, fair, library or hostile");
        std::cout << name << " passed\n";
    } catch (const std::exception &error) {
        std::cerr << name << ": " << error.what() << '\n';
        return 1;
    }
}
