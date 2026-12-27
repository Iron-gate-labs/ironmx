// A primary user of the WinMX Peer Network. Written from the WPNP specification of
// github.com/M0Rf30/wpnp (docs/spec, MIT or Apache-2.0). See docs/primary-provenance.md.
#include "ironmx/wpn_primary.h"
#include "ironmx/share_index.h"
#include "ironmx/legacy_frame.h"
#include "ironmx/test_network.h"
#include "ironmx/traffic.h"
#include "ironmx/wpn_blocklist.h"
#include "tcp_stream.h"
#include "winmx_cipher.h"
#include "wpn_index.h"
#include "wpn_wire.h"

#include <asio.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <deque>
#include <future>
#include <map>
#include <mutex>
#include <random>
#include <set>
#include <sstream>
#include <stdexcept>
#include <thread>

namespace ironmx {
namespace {

using namespace std::chrono_literals;
using namespace wpn;
using asio::ip::tcp;
using asio::ip::udp;
using Clock = std::chrono::steady_clock;
using Time = Clock::time_point;
using winmx_cipher::Role;

constexpr std::size_t maxNodes = 4000, maxSeen = 200, maxFilesPerGuest = 20000;
constexpr std::size_t maxLinkQueue = 256 * 1024, maxGuestQueue = 1024 * 1024, maxOwnQueue = 8 * 1024 * 1024;
constexpr unsigned maxResults = 40;
constexpr std::size_t maxListed = 65535; // Of our own files. More cannot be written where a user's files are counted.
constexpr std::string_view keepalive = "Z";

using Address = std::pair<std::uint32_t, std::uint16_t>; // IP and UDP port.

std::uint32_t randomNumber(std::uint32_t below)
{
    thread_local std::mt19937 generator{std::random_device{}()};
    return std::uniform_int_distribution<std::uint32_t>(0, below - 1)(generator);
}

winmx_cipher::Block newBlock(Role role)
{
    winmx_cipher::Block block;
    std::random_device source;
    for (auto &byte : block)
        byte = static_cast<unsigned char>(source());
    winmx_cipher::makeBlock(block, role);
    return block;
}

std::string text(const winmx_cipher::Block &block) { return {block.begin(), block.end()}; }
std::string cstring(const std::string &value) { return value + '\0'; }
std::uint64_t secondsSince(Time then) { return static_cast<std::uint64_t>((Clock::now() - then) / 1s); }

bool clean(std::string_view value) // No control characters, which no user name or path has.
{
    return std::none_of(value.begin(), value.end(), [](unsigned char c) { return c < 32 || c == 127; });
}

// Bytes that may still be moved. It refills with time and can be overdrawn a little.
struct Budget {
    double rate = 0, left = 0;
    Time at = Clock::now();

    void set(double perSecond)
    {
        rate = perSecond;
        left = std::min(left, rate);
    }
    double now()
    {
        const auto time = Clock::now();
        left = std::min(rate, left + rate * std::chrono::duration<double>(time - at).count());
        at = time;
        return left;
    }
    void spend(std::size_t bytes) { left -= static_cast<double>(bytes); }
};

struct Seen {
    std::uint32_t sequence, sum;
    Time first, last;
};

struct Known {
    Node node;
    Time touched, avoidUntil{};
    unsigned failures = 0;
    std::deque<Seen> seen; // Newest first.
};

struct Link {
    std::shared_ptr<net::TcpStream> wire;
    winmx_cipher::Keys keys{};
    winmx_cipher::Block block{};
    std::uint32_t ip = 0;
    bool outgoing = false, up = false, writing = false;
    Time since = Clock::now(), lastIn = since, lastOut = since;
    std::array<char, frameSize> header{};
    char digit = 0;
    std::string payload;
    std::multimap<unsigned, std::string> output; // By urgency.
    std::size_t waiting = 0;
    unsigned number = 0;                  // For the log.
    const char *stage = "TCP connection"; // What a new link waits for.
    std::uint64_t framesIn = 0, framesOut = 0;
};
using LinkPtr = std::shared_ptr<Link>;

using Chunks = std::shared_ptr<const std::vector<std::string>>;

struct Asked { // A search of a secondary user that may still get results.
    std::uint32_t id, sequence;
    unsigned results = 0;
};

struct Session {
    std::uint64_t serial = 0;
    std::shared_ptr<net::TcpStream> wire;
    winmx_cipher::Keys keys{};
    winmx_cipher::Block block{};
    bool own = false, seat = true, online = false, writing = false, closing = false;
    std::uint32_t ip = 0;
    std::uint16_t port = 0, line = 0, client = 0;
    std::string name, typed, announced, queue; // "typed" is the name before we completed it.
    std::array<char, 4> header{};
    std::string payload;
    std::deque<std::string> output;
    std::size_t waiting = 0;
    std::map<std::string, IndexedFile> files;
    Chunks listing; // Of the files as they are now. Built when somebody asks.
    std::deque<Asked> asked;
    std::deque<std::pair<Time, std::uint32_t>> recent; // Searches of the last minute.
    Time since = Clock::now(), lastIn = since, lastOut = since, lastList = since;
    std::optional<Time> rooms;
    double allowance = 60, filesAllowance = 2000;
    Time allowanceAt = since;
};
using SessionPtr = std::shared_ptr<Session>;

// We ask another primary user to link with us: A, B, C, then D or E.
struct Probe {
    Token first;
    std::string both;
    bool cache = false; // The older exchange with a peer cache: 5, 2, 3, 4.
    unsigned sent = 1;
    Time at = Clock::now(), since = at;
};

// Another one asks us.
struct Challenge {
    std::string first;
    Token second;
    Node node;
    Time at = Clock::now();
};

// One of our secondary users has a message, a question or a request for a user elsewhere.
struct Deal {
    char kind = 0;
    Address to;
    std::string first, second, user, data, path;
    char subtype = 0;
    std::uint64_t session = 0;
    unsigned sent = 1;
    Time at = Clock::now(), since = at;
    // Listing files.
    unsigned chunks = 0, nextChunk = 0, wanted = 0;
    std::map<unsigned, std::string> early;
    std::set<unsigned> open;
    std::string rest;
};

// The same from the other side.
struct Offer {
    Token second;
    Time at = Clock::now();
    bool done = false;
    std::string reply; // The status of a private message.
    Chunks chunks;
};
using OfferKey = std::tuple<char, Address, std::string>;

struct Lookup {
    Query query;
    std::uint32_t sequence = 0;
    unsigned char line = 0;
    Address from;
    std::uint64_t session = 0; // Of our own user or guest, otherwise 0.
    std::uint32_t via = 0;     // The neighbour it came through.
    Time at = Clock::now();
};

struct Mail { // A private message that waits for its receipt.
    std::uint64_t session = 0; // Who will confirm it.
    std::optional<OfferKey> offer;
    std::uint64_t sender = 0;
    std::string user;
    Time at = Clock::now();
};

struct Room {
    std::string name, topic;
    std::uint32_t users = 0, capacity = 0;
    Time at = Clock::now();
};

} // namespace

PrimaryLimits PrimaryLimits::checked() const
{
    PrimaryLimits out;
    out.links = std::clamp(links, 4u, 16u);
    out.secondaries = std::min(secondaries, 50u);
    out.kibPerSecond = std::clamp(kibPerSecond, 8u, 1024u);
    out.searches = std::clamp(searches, 1u, 500u);
    out.memoryMiB = std::clamp(memoryMiB, 16u, 512u);
    out.pending = std::clamp(pending, 32u, 1024u);
    out.timeout = std::clamp(timeout, 5u, 60u);
    if (WpnPrimary::publicLimits()) { // Nothing in the settings goes above this.
        out.links = std::min(out.links, 10u);
        out.secondaries = 0;
        out.kibPerSecond = std::min(out.kibPerSecond, 16u);
    }
    return out;
}

namespace {

struct Range { std::uint32_t first, last; };

// An address or a network. Nothing if the text is neither.
std::optional<Range> range(const std::string &text)
{
    const auto slash = text.find('/');
    std::error_code error;
    const auto ip = asio::ip::make_address_v4(text.substr(0, slash), error);
    if (error)
        return {};
    unsigned bits = 32;
    if (slash != text.npos) {
        const auto digits = text.substr(slash + 1);
        if (digits.empty() || digits.size() > 2 || digits.find_first_not_of("0123456789") != digits.npos || (bits = static_cast<unsigned>(std::stoul(digits))) > 32 || bits < 8)
            return {};
    }
    const std::uint32_t mask = 0xffffffffu << (32 - bits);
    return Range{ip.to_uint() & mask, (ip.to_uint() & mask) | ~mask};
}

} // namespace

bool PrimaryGuests::address(std::uint32_t ip) const
{
    return !only || std::any_of(allowed.begin(), allowed.end(), [&](const auto &entry) {
        const auto found = range(entry);
        return found && ip >= found->first && ip <= found->last;
    });
}

bool PrimaryGuests::names() const
{
    return std::any_of(allowed.begin(), allowed.end(), [](const auto &entry) { return !range(entry); });
}

bool PrimaryGuests::name(std::string_view typed) const
{
    return !only || std::any_of(allowed.begin(), allowed.end(), [&](const auto &entry) {
        return !range(entry) && lowered(entry) == lowered(std::string(typed));
    });
}

std::vector<std::string> PrimaryGuests::read(const std::string &text)
{
    std::vector<std::string> list;
    std::istringstream lines(text);
    for (std::string line; std::getline(lines, line);) {
        line.erase(0, line.find_first_not_of(" \t\r"));
        line.erase(line.find_last_not_of(" \t\r") + 1);
        if (line.empty() || std::find(list.begin(), list.end(), line) != list.end())
            continue;
        // Only digits, dots and slashes: meant as an address, never as a name.
        const bool number = line.find_first_not_of("0123456789./") == line.npos;
        if (number ? !range(line) : line.size() < 2 || line.size() > 61 || !clean(line) || line.find_first_of(" /") != line.npos)
            throw std::runtime_error("This is neither an address, a network nor a user name: " + line);
        if (list.size() == 100)
            throw std::runtime_error("The list of guests can have 100 lines.");
        list.push_back(line);
    }
    return list;
}

struct WpnPrimary::Impl {
    asio::io_context io;
    asio::executor_work_guard<asio::io_context::executor_type> guard{asio::make_work_guard(io)};
    PrimaryConfig config;
    PrimaryLimits limits;
    std::shared_ptr<DataPort> port;
    udp::socket socket{io};
    udp::resolver resolver{io};
    asio::steady_timer timer{io};
    std::array<char, 4096> buffer{};
    udp::endpoint sender;

    std::uint32_t self = 0;
    std::uint32_t reported = 0;
    unsigned reports = 0;
    std::uint16_t ownUdp = 0;
    std::uint32_t counter = 1000 + randomNumber(15'000'000); // Not where the last run began.
    std::map<std::uint32_t, Known> nodes;
    std::vector<LinkPtr> links;
    std::map<std::uint64_t, SessionPtr> sessions;
    std::uint64_t serial = 0;
    std::map<Address, Probe> probes;
    std::map<Address, Challenge> challenges;
    std::map<std::string, Deal> deals; // By our token.
    std::map<OfferKey, Offer> offers;
    std::map<std::string, Mail> mail;  // By message number.
    std::deque<Lookup> lookups;
    double lookupCredit = 0;
    std::deque<std::pair<std::string, Time>> floods; // Frames of our own that wait for their turn.
    std::deque<Time> flooded;
    std::deque<std::uint32_t> roomTokens;
    Time roomsAsked{};
    bool roomsOwed = false;
    std::optional<Time> roomsAgain;
    std::map<std::string, Room> rooms;
    std::optional<PrimaryRoom> ownRoom;
    DataPort::Sessions roomCalls;
    PrimaryGuests guestList;
    double answers = 10; // Channel announcements we may still send. Refilled by one each second.
    std::map<std::uint32_t, Time> contacted;  // Whom we sent packets. Their answers prove nothing.
    std::map<std::uint32_t, unsigned> sources; // Packets by sender in the last seconds.
    std::map<Address, unsigned> served;       // Results by receiver in the last seconds.
    std::deque<std::tuple<udp::endpoint, std::string>> urgent, bulk;
    std::size_t queued = 0;
    bool sending = false;
    Budget out, in;
    Budget replies; // Answers our own user asked for. They have arrived already, so dropping them saves nothing.
    std::size_t indexed = 0; // Bytes in all file lists.
    std::shared_ptr<const ShareIndex> library; // Of our own user.
    std::size_t libraryFiles = 0;
    std::weak_ptr<const std::vector<std::string>> libraryListing; // While somebody reads it.
    std::set<std::string> cacheAddresses;
    bool fetching = false;
    unsigned beat = 0, cacheTurn = 0;
    Time started = Clock::now(), nextFetch{}, nextSeed{}, nextQuery = started + 60s, nextBeat = started + 300s, nextPurge = started + 60s, nextFill{};
    std::string queryToken;
    Address queryTo;

    mutable std::mutex mutex;
    PrimaryStatus shown;   // For other threads.
    PrimaryStatus count;   // Ours.
    std::vector<std::string> events; // For other threads.
    unsigned linkNumber = 0;
    std::thread worker;

    // ---- Common

    void say(std::string text)
    {
        std::lock_guard lock(mutex);
        if (events.size() < 200)
            events.push_back(std::move(text));
    }

    // Something we could not read. The kinds are few, so the table stays small.
    void odd(const std::string &kind, std::size_t size)
    {
        ++count.malformed;
        auto &item = count.odd[count.odd.size() < 32 || count.odd.count(kind) ? kind : "other"];
        item.least = item.count++ ? std::min(item.least, size) : size;
        item.most = std::max(item.most, size);
    }

    static std::string letter(char type) { return type > ' ' && type < 127 ? std::string(1, type) : "other"; }

    Impl(PrimaryConfig value, std::shared_ptr<DataPort> dataPort)
        : config(std::move(value)), limits(config.limits.checked()), port(std::move(dataPort)), guestList(config.guests) {}

    bool allowed(std::uint32_t ip) const
    {
        return net::publicV4(dotted(ip)) && !(config.rules && config.rules->contains(ip));
    }

    std::uint16_t tcpPort() const { return port->advertised() ? port->advertised() : port->port(); }
    std::size_t memoryLimit() const { return std::size_t{limits.memoryMiB} * 1024 * 1024; }

    std::size_t memory() const
    {
        std::size_t bytes = indexed + queued;
        for (const auto &[ip, known] : nodes)
            bytes += sizeof known + 48 + known.seen.size() * sizeof(Seen);
        for (const auto &link : links)
            bytes += link->waiting;
        for (const auto &[id, session] : sessions)
            bytes += session->waiting + sizeof(Session);
        std::set<const void *> listings;
        for (const auto &[key, offer] : offers)
            if (offer.chunks && listings.insert(offer.chunks.get()).second)
                bytes += size(offer.chunks);
        for (const auto &[token, deal] : deals)
            bytes += deal.rest.size() + deal.data.size() + sizeof deal + deal.early.size() * 1200;
        return bytes;
    }

    static std::size_t size(const Chunks &chunks)
    {
        std::size_t bytes = 0;
        for (const auto &chunk : *chunks)
            bytes += chunk.size() + 32;
        return bytes;
    }

    unsigned guests() const
    {
        return static_cast<unsigned>(std::count_if(sessions.begin(), sessions.end(), [](const auto &item) { return !item.second->own && item.second->seat; }));
    }

    unsigned upLinks() const
    {
        return static_cast<unsigned>(std::count_if(links.begin(), links.end(), [](const auto &link) { return link->up; }));
    }

    LinkPtr linkTo(std::uint32_t ip) const
    {
        for (const auto &link : links)
            if (link->ip == ip)
                return link;
        return {};
    }

    // Free places we tell others about. Nobody is invited before somebody got through to us.
    unsigned char freeLinks() const
    {
        const unsigned most = std::max(4u, limits.links * 3 / 4), now = static_cast<unsigned>(links.size());
        return static_cast<unsigned char>(most > now ? most - now : 0);
    }
    unsigned char freeSeats() const
    {
        const auto now = guests();
        return static_cast<unsigned char>(count.tcpReached && !guestList.only && limits.secondaries > now ? limits.secondaries - now : 0);
    }

    void start()
    {
        ownUdp = config.outsideUdp ? config.outsideUdp : config.udpPort;
        out.set(limits.kibPerSecond * 1024.0);
        in.set(limits.kibPerSecond * 1024.0);
        out.left = in.left = out.rate;
        replies.set(512 * 1024.0);
        replies.left = replies.rate;
        if (const auto given = parseAddress(config.address); given && net::publicV4(dotted(given)))
            self = given;
        const auto local = config.bind.empty() ? asio::ip::address_v4::any() : asio::ip::make_address_v4(config.bind);
        std::error_code error;
        socket.open(udp::v4(), error);
        if (!error)
            socket.bind({local, config.udpPort}, error);
        if (error)
            throw std::runtime_error("UDP port " + std::to_string(config.udpPort) + " could not be opened: " + error.message());
        // A search is answered by hundreds of users at once. The usual buffer holds some 250 packets.
        socket.set_option(asio::socket_base::receive_buffer_size(4 * 1024 * 1024), error);
        for (const auto &node : config.nodes)
            learn({parseAddress(node.host), node.udpPort, node.port, 1, 1, 0});
        port->setSessions([this](NativeSocket native, const DataPort::Block &block, const std::string &from) {
            asio::post(io, [this, native, block, ip = parseAddress(from)] { arrived(native, block, ip); });
        });
        receive();
        tick();
        worker = std::thread([this] { io.run(); });
    }

    // ---- Time

    void tick()
    {
        const auto now = Clock::now();
        search();
        drain();
        for (const auto &link : std::vector(links))
            write(link);
        for (const auto &[id, session] : std::map(sessions))
            write(session);
        if (++beat % 10 == 0)
            second(now);
        timer.expires_after(100ms);
        timer.async_wait([this](std::error_code error) {
            if (!error)
                tick();
        });
    }

    void second(Time now)
    {
        const auto age = [&](Time then) { return now - then; };
        answers = std::min(10.0, answers + 1);
        for (const auto &link : std::vector(links)) {
            if (!link->up ? age(link->since) > limits.timeout * 1s : age(link->lastIn) > 45s) {
                if (!link->up)
                    avoid(link->ip);
                drop(link, link->up ? "nothing arrived for 45 seconds" : "no answer");
            } else if (link->up && age(link->lastOut) > 6s) {
                // Others hang up after twelve quiet seconds. Eight hops keep this from travelling on.
                send(link, 0, frame(keepalive, 8));
                if (const auto node = nodes.find(link->ip); node != nodes.end())
                    node->second.touched = now;
            }
        }
        for (const auto &[id, session] : std::map(sessions)) {
            if (age(session->lastIn) > (session->online ? 120s : std::chrono::seconds(limits.timeout)) && !(session->own && session->online)) {
                close(session);
                continue;
            }
            if (!session->online)
                continue;
            if (age(session->lastList) >= 30s) {
                session->lastList = now;
                std::string list;
                for (auto node : nodeList(8, [](const Node &n) { return n.seats > 0; })) {
                    node.age = 0;
                    list += pack(node);
                }
                send(session, 0x03a1, list);
            }
            while (!session->recent.empty() && age(session->recent.front().first) > 60s)
                session->recent.pop_front();
        }
        expire(now);
        maintain(now);
        flushFloods(now);
        if (roomsAgain && now >= *roomsAgain) {
            roomsAgain.reset();
            askForRooms();
        }
        if (now >= nextBeat) {
            nextBeat = now + 300s;
            flood(std::string(keepalive));
        }
        if (now >= nextPurge) {
            nextPurge = now + 60s;
            for (auto it = nodes.begin(); it != nodes.end();)
                it = age(it->second.touched) > 180s && !linkTo(it->first) ? nodes.erase(it) : std::next(it);
            for (auto it = contacted.begin(); it != contacted.end();)
                it = age(it->second) > 300s ? contacted.erase(it) : std::next(it);
            for (auto it = rooms.begin(); it != rooms.end();)
                it = age(it->second.at) > 300s ? rooms.erase(it) : std::next(it);
        }
        if (beat % 100 == 0) {
            sources.clear();
            served.clear();
        }
        publish();
    }

    void publish()
    {
        count.address = self ? dotted(self) : "";
        count.tcp = tcpPort();
        count.udp = ownUdp;
        count.seconds = secondsSince(started);
        count.links.clear();
        for (const auto &link : links)
            if (link->up)
                count.links.push_back({dotted(link->ip), link->outgoing, secondsSince(link->since)});
        count.guests.clear();
        count.files = 0;
        for (const auto &[id, session] : sessions) {
            count.files += static_cast<unsigned>(fileCount(*session));
            if (session->online && !session->own)
                count.guests.push_back({session->name, dotted(session->ip), static_cast<unsigned>(fileCount(*session)), secondsSince(session->since)});
        }
        count.known = static_cast<unsigned>(nodes.size());
        count.memory = memory();
        count.waiting = static_cast<unsigned>(deals.size() + offers.size() + lookups.size() + mail.size() + challenges.size());
        std::lock_guard lock(mutex);
        shown = count;
    }

    std::size_t fileCount(const Session &session) const { return session.files.size() + (session.own ? libraryFiles : 0); }

    template <typename Each>
    void eachFile(const Session &session, Each each) const
    {
        for (const auto &[path, file] : session.files)
            each(file);
        if (session.own && library)
            library->list(maxListed, each);
    }

    void expire(Time now)
    {
        for (auto it = challenges.begin(); it != challenges.end();)
            it = now - it->second.at > 30s ? challenges.erase(it) : std::next(it);
        for (auto it = offers.begin(); it != offers.end();)
            it = now - it->second.at > (std::get<0>(it->first) == 'L' ? 60s : 28s) ? offers.erase(it) : std::next(it);
        for (auto it = mail.begin(); it != mail.end();)
            it = now - it->second.at > 30s ? mail.erase(it) : std::next(it);
        while (!lookups.empty() && now - lookups.front().at > 16s) {
            lookups.pop_front();
            ++count.searchesDropped;
        }
        std::vector<std::string> late;
        for (auto &[token, deal] : deals) {
            const auto quiet = now - deal.at;
            if (deal.kind == 'K' ? quiet > 4s : deal.kind == 'L' && deal.chunks ? quiet > 3s : quiet > 8s) {
                if (deal.sent >= (deal.kind == 'K' ? 2u : 3u) || now - deal.since > 120s) {
                    late.push_back(token);
                    continue;
                }
                ++deal.sent;
                deal.at = now;
                if (deal.kind == 'L' && deal.chunks)
                    requestChunks(deal, true);
                else
                    sendUdp(deal.to, request(deal), true);
            }
        }
        for (const auto &token : late) {
            const auto deal = std::move(deals.at(token));
            deals.erase(token);
            failed(deal);
        }
    }

    // ---- Nodes

    void learn(const Node &node)
    {
        if (!node.ip || node.ip == self || node.udp < 1024 || node.tcp < 1024 || node.tcp == 65535 || !allowed(node.ip))
            return;
        auto found = nodes.find(node.ip);
        if (found == nodes.end()) {
            if (nodes.size() >= maxNodes) { // The one heard of longest ago makes room.
                auto oldest = nodes.end();
                for (auto it = nodes.begin(); it != nodes.end(); ++it)
                    if (!linkTo(it->first) && (oldest == nodes.end() || it->second.touched < oldest->second.touched))
                        oldest = it;
                if (oldest == nodes.end())
                    return;
                nodes.erase(oldest);
            }
            found = nodes.emplace(node.ip, Known{}).first;
        }
        found->second.node = node;
        found->second.touched = Clock::now();
    }

    // Records in somebody's list are older than what we heard ourselves.
    void learnList(std::string_view bytes)
    {
        unsigned taken = 0;
        for (const auto &node : unpackNodes(bytes)) {
            if (++taken > 100)
                return;
            if (const auto found = nodes.find(node.ip); node.age < 180 && (found == nodes.end() || Clock::now() - found->second.touched > node.age * 1s))
                learn(node);
        }
    }

    void avoid(std::uint32_t ip)
    {
        if (const auto found = nodes.find(ip); found != nodes.end()) {
            auto &failures = found->second.failures;
            found->second.avoidUntil = Clock::now() + std::min(600, 15 << std::min(failures, 6u)) * 1s;
            ++failures;
        }
    }

    template <typename Filter>
    std::vector<Node> nodeList(std::size_t most, Filter filter, std::uint32_t except = 0) const
    {
        std::vector<Node> list;
        for (const auto &[ip, known] : nodes)
            if (const auto age = secondsSince(known.touched); age < 180 && ip != except && filter(known.node)) {
                list.push_back(known.node);
                list.back().age = static_cast<std::uint16_t>(age);
            }
        std::shuffle(list.begin(), list.end(), std::mt19937(randomNumber(1u << 31)));
        list.resize(std::min(list.size(), most));
        return list;
    }

    // Others tell us which address they see. Three equal answers in a row count.
    void told(std::uint32_t ip, bool atOnce)
    {
        if (!net::publicV4(dotted(ip)) || ip == self) {
            reports = 0;
            return;
        }
        reports = ip == reported ? reports + 1 : 1;
        reported = ip;
        if (reports < 3 && !(atOnce && !self))
            return;
        self = ip;
        reports = 0;
        nodes.erase(ip);
        say("Others see us under a public address now.");
        for (const auto &link : std::vector(links)) // Its frames carry the old one.
            drop(link, "our own address changed");
    }

    void maintain(Time now)
    {
        for (auto it = probes.begin(); it != probes.end();) {
            auto &[to, probe] = *it;
            if (now - probe.since > 8s) {
                if (!probe.cache)
                    avoid(to.first);
                it = probes.erase(it);
                continue;
            }
            if (now - probe.at > 3s && probe.sent < 3) {
                ++probe.sent;
                probe.at = now;
                sendUdp(to, probe.both.empty() ? greeting(probe) : (probe.cache ? "3" : "C") + probe.both, true);
            }
            ++it;
        }
        const auto connecting = static_cast<unsigned>(std::count_if(links.begin(), links.end(), [](const auto &link) { return link->outgoing && !link->up; })) +
                                static_cast<unsigned>(std::count_if(probes.begin(), probes.end(), [](const auto &item) { return !item.second.cache; }));
        // Quickly to a good number. The last places fill slowly, so that callers get some of them.
        const unsigned soon = (limits.links * 5 + 7) / 8;
        if (links.size() < soon || !self) {
            for (unsigned i = connecting; i < 2; ++i)
                if (!probeSomebody(now))
                    break;
            nextFill = now + 30s;
        } else if (links.size() < limits.links && !connecting && now >= nextFill) {
            nextFill = now + 15s;
            probeSomebody(now);
        }
        bootstrap(now);
    }

    bool probeSomebody(Time now)
    {
        std::vector<const Known *> best, others;
        for (const auto &[ip, known] : nodes)
            if (now >= known.avoidUntil && !linkTo(ip) && !probes.count({ip, known.node.udp}))
                (known.node.links ? best : others).push_back(&known);
        if (best.empty())
            best.swap(others);
        if (best.empty())
            return false;
        const auto &node = best[randomNumber(static_cast<std::uint32_t>(best.size()))]->node;
        const Address to{node.ip, node.udp};
        auto &probe = probes[to] = Probe{makeToken(), {}};
        nodes.at(node.ip).avoidUntil = now + (self ? 60s : 1s);
        sendUdp(to, greeting(probe), true);
        ++count.asked;
        return true;
    }

    std::string greeting(const Probe &probe) const
    {
        return (probe.cache ? "5" : "A") + text(probe.first) + number(freeLinks(), 1) + number(freeSeats(), 1) + number(tcpPort(), 2) +
               (probe.cache ? std::string(1, '\0') : "");
    }

    // ---- Peer caches

    void bootstrap(Time now)
    {
        if (upLinks() && self) {
            tellCache(now);
            if (links.size() >= limits.links)
                return;
        }
        if (now >= nextFetch && !fetching) {
            // Lists are short and hold dead entries, so another one is needed when few are left to try.
            const auto left = std::count_if(nodes.begin(), nodes.end(), [&](const auto &item) { return now >= item.second.avoidUntil && !linkTo(item.first); });
            if (upLinks() && self && left)
                return; // Our neighbours tell us about others as well.
            nextFetch = now + (left < 6 && !(upLinks() && self) ? 30s : 120s);
            if (config.caches.empty()) {
                for (const auto &node : config.nodes)
                    if (!nodes.count(parseAddress(node.host)))
                        learn({parseAddress(node.host), node.udpPort, node.port, 1, 1, 0});
            } else {
                withCache([this](std::uint32_t ip) { fetch(ip); });
            }
        }
        if (now >= nextSeed && !config.caches.empty() && !(upLinks() && self)) {
            nextSeed = now + 10s;
            withCache([this](std::uint32_t ip) {
                const Address to{ip, static_cast<std::uint16_t>(randomNumber(2) ? 7940 : 7941)};
                auto &probe = probes[to] = Probe{makeToken(), {}, true};
                sendUdp(to, greeting(probe), true);
            });
        }
    }

    void withCache(std::function<void(std::uint32_t)> use)
    {
        const auto &host = config.caches[cacheTurn % config.caches.size()];
        if (const auto ip = parseAddress(host)) {
            if (allowed(ip))
                use(ip);
            return;
        }
        if (TestNetwork::current()) // Names belong to the public network.
            return;
        resolver.async_resolve(udp::v4(), host, "7940", [this, use](std::error_code error, udp::resolver::results_type found) {
            if (error || found.empty()) {
                listFailed("the name of the peer cache was not found");
                return;
            }
            const auto ip = std::next(found.begin(), randomNumber(static_cast<std::uint32_t>(found.size())))->endpoint().address().to_v4().to_uint();
            if (allowed(ip))
                use(ip);
        });
    }

    // The next one, by another name or address, comes sooner than usual while there is nobody to ask.
    void listFailed(const std::string &reason)
    {
        ++cacheTurn;
        ++count.listsFailed;
        count.listProblem = reason;
        say("Peer cache: " + reason + ".");
        if (nodes.empty() && count.listsFailed % 5)
            nextFetch = std::min(nextFetch, Clock::now() + 3s);
    }

    // A cache sends its list to whoever connects, and closes. The public ones do not read
    // anything. Writing to them can reset the connection and lose the list, so we
    // introduce ourselves only to one that keeps quiet.
    void fetch(std::uint32_t ip)
    {
        struct Fetch {
            std::shared_ptr<net::TcpStream> wire;
            asio::steady_timer deadline, quiet;
            std::array<char, 17 + 12 + 240> data{};
            std::size_t size = 0;
            bool open = false;
        };
        auto job = std::make_shared<Fetch>(Fetch{dialer(ip), asio::steady_timer(io), asio::steady_timer(io)});
        if (!job->wire)
            return;
        fetching = true;
        job->deadline.expires_after(8s);
        job->deadline.async_wait([job](std::error_code error) {
            if (!error)
                job->wire->close();
        });
        const auto finish = [this, job] {
            fetching = false;
            job->deadline.cancel();
            job->quiet.cancel();
            job->wire->close();
            winmx_cipher::Block block;
            if (job->size < 17 + 12) {
                listFailed(!job->open ? "no TCP connection on port 7950" : "it closed after " + std::to_string(job->size) + " bytes, without a list");
                return;
            }
            std::copy_n(job->data.begin() + 1, 16, block.begin());
            if (!winmx_cipher::isBlock(block, Role::Cache)) {
                listFailed("its answer was not a list");
                return;
            }
            const auto before = nodes.size();
            const auto list = unsealNodes({job->data.data() + 17, job->size - 17});
            for (const auto &node : list)
                if (!nodes.count(node.ip))
                    learn(node);
            ++count.lists;
            say("Peer cache: a list with " + std::to_string(list.size()) + " entries, " + std::to_string(nodes.size() - before) + " new and usable.");
        };
        auto read = std::make_shared<std::function<void()>>();
        *read = [this, job, finish, weak = std::weak_ptr(read)] {
            auto self = weak.lock();
            job->wire->read(job->data.data() + job->size, job->data.size() - job->size, false, [this, job, finish, self](std::error_code error, std::size_t n) {
                arrivedBytes(n);
                job->size += n;
                if (error || job->size == job->data.size())
                    finish();
                else
                    (*self)();
            });
        };
        job->wire->dialNumeric(asio::ip::address_v4(ip), 7950, [job, finish, read](std::error_code error) {
            if (error) {
                finish();
                return;
            }
            job->open = true;
            job->quiet.expires_after(2s);
            job->quiet.async_wait([job](std::error_code stopped) {
                if (!stopped && !job->size)
                    job->wire->write(text(newBlock(Role::SecondaryClient)), [](std::error_code, std::size_t) {});
            });
            (*read)();
        });
    }

    // Once in a while a cache asks us whom we know.
    void tellCache(Time now)
    {
        if (now < nextQuery || config.caches.empty() || !count.udpReached)
            return;
        nextQuery = now + 900s;
        withCache([this](std::uint32_t ip) {
            queryTo = {ip, static_cast<std::uint16_t>(randomNumber(2) ? 7940 : 7941)};
            queryToken = text(makeToken());
            sendUdp(queryTo, "Q" + queryToken, false);
        });
    }

    // ---- UDP

    void sendUdp(Address to, std::string payload, bool first)
    {
        if (!to.second || !allowed(to.first) || to.first == self)
            return;
        const auto size = payload.size() + 32;
        if (queued + size > 2 * 1024 * 1024 || (!first && bulk.size() >= 4000)) {
            ++count.overBudget;
            return;
        }
        if (contacted.size() < 20000 || contacted.count(to.first))
            contacted[to.first] = Clock::now();
        queued += size;
        (first ? urgent : bulk).emplace_back(udp::endpoint(asio::ip::address_v4(to.first), to.second), std::move(payload));
        drain();
    }

    void drain()
    {
        while (!sending && (!urgent.empty() || !bulk.empty())) {
            const auto left = out.now();
            if (left < (urgent.empty() ? 0 : -out.rate)) // Answers to others may borrow one second.
                return;
            auto &queue = urgent.empty() ? bulk : urgent;
            auto [to, payload] = std::move(queue.front());
            queue.pop_front();
            queued -= payload.size() + 32;
            const auto data = std::make_shared<std::string>(seal(payload));
            sentBytes(data->size() + 28);
            sending = true;
            socket.async_send_to(asio::buffer(*data), to, [this, data](std::error_code, std::size_t) {
                sending = false;
                drain();
            });
        }
    }

    void sentBytes(std::size_t bytes)
    {
        out.now();
        out.spend(bytes);
        count.bytesOut += bytes;
        countTraffic(Traffic::WinMxNetworkOut, bytes);
    }
    void arrivedBytes(std::size_t bytes, bool asked = false)
    {
        auto &budget = asked ? replies : in;
        budget.now();
        budget.spend(bytes);
        count.bytesIn += bytes;
        countTraffic(Traffic::WinMxNetworkIn, bytes);
    }

    // A result or a channel our own user is waiting for. Results for guests count as traffic of the network.
    bool askedFor(std::string_view data)
    {
        if (data.size() < 17 || replies.now() < 0)
            return false;
        Reader in{data.substr(1)};
        const auto token = in.number(4);
        if (data[0] == 'G')
            return std::find(roomTokens.begin(), roomTokens.end(), token) != roomTokens.end();
        return data[0] == 'N' && std::any_of(sessions.begin(), sessions.end(), [&](const auto &item) {
            const auto &asked = item.second->asked;
            return item.second->own && std::any_of(asked.begin(), asked.end(), [&](const Asked &one) { return one.sequence == token && one.results < 5000; });
        });
    }

    void receive()
    {
        socket.async_receive_from(asio::buffer(buffer), sender, [this](std::error_code error, std::size_t size) {
            if (error == asio::error::operation_aborted)
                return;
            if (!error) {
                const Address from{sender.address().to_v4().to_uint(), sender.port()};
                // Unpacking costs time, so the limits for senders come first.
                const bool stranger = !allowed(from.first) || from.first == self || from.second < 1024;
                const bool tooMany = !stranger && ((sources.size() >= 4096 && !sources.count(from.first)) || ++sources[from.first] > 2000);
                const auto payload = stranger || tooMany ? std::nullopt : unseal({buffer.data(), size});
                const bool asked = payload && askedFor(*payload);
                arrivedBytes(size + 28, asked);
                if (stranger) {
                    ++count.refused;
                    count.blocked += config.rules && config.rules->contains(from.first);
                } else if (tooMany || (!asked && in.left < -in.rate)) {
                    ++count.overBudget;
                } else if (payload) {
                    packet(from, *payload);
                } else {
                    odd("UDP not in the cipher", size);
                }
            }
            receive();
        });
    }

    void packet(Address from, std::string_view data)
    {
        const auto size = data.size();
        const auto body = data.substr(1);
        const auto known = contacted.find(from.first);
        const bool unasked = known == contacted.end();
        bool good = false; // A real packet of the network, not noise.
        switch (data[0]) {
        case 'A': good = size == 11 && challenged(from, body); break;
        case 'C': good = size == 13 && confirmed(from, body); break;
        case 'B': case '2': good = size == 13 && accepted(from, data); break;
        case 'D': case '4': good = size >= 21 && linkAnswer(from, data); break;
        case 'E': good = size >= 24 && linkAnswer(from, data); break;
        case 'N': good = size >= 36 && result(from, data); break;
        case 'G': good = size >= 17 && roomFound(from, body); break;
        case 'J': case 'K': case 'L': case 'M': good = size >= 8 && relayed(from, data); break;
        case 'S':
            good = size == 17 && from == queryTo && !queryToken.empty() && data.substr(1, 6) == queryToken && validToken(data.substr(7, 6));
            if (good) {
                std::string list = "T" + std::string(data.substr(1, 12));
                for (const auto &node : nodeList(100, [](const Node &) { return true; }))
                    list += pack(node);
                queryToken.clear();
                sendUdp(from, std::move(list), false);
            }
            break;
        case 'R': case 'H': case 'n': case 's': case 't': case 'u': case 'v': case 'y': case 'z': case '^': case '~':
            return; // Nothing to do, or not documented well enough to answer.
        default: break;
        }
        if (!good) {
            // Usually somebody asks for a user with a token that we gave long ago.
            const bool stale = data[0] >= 'J' && data[0] <= 'M' && size >= 8 && !validToken(data.substr(2, 6));
            odd("UDP " + letter(data[0]) + (stale ? " without a valid token" : ""), size);
        } else if (unasked) {
            count.udpReached = true;
        }
    }

    // Somebody wants to link with us.
    bool challenged(Address from, std::string_view body)
    {
        if (!validToken(body.substr(0, 6)))
            return false;
        auto found = challenges.find(from);
        if (found == challenges.end() || found->second.first != body.substr(0, 6)) {
            if (challenges.size() >= limits.pending && found == challenges.end()) {
                ++count.overBudget;
                return true;
            }
            Reader in{body};
            Challenge challenge{std::string(in.bytes(6)), makeToken(), {}};
            challenge.node.ip = from.first;
            challenge.node.udp = from.second;
            challenge.node.links = static_cast<unsigned char>(in.number(1));
            challenge.node.seats = static_cast<unsigned char>(in.number(1));
            challenge.node.tcp = static_cast<std::uint16_t>(in.number(2));
            found = challenges.insert_or_assign(from, std::move(challenge)).first;
        }
        sendUdp(from, "B" + found->second.first + text(found->second.second), true);
        return true;
    }

    bool confirmed(Address from, std::string_view body)
    {
        const auto found = challenges.find(from);
        if (found == challenges.end() || body != found->second.first + text(found->second.second))
            return false;
        learn(found->second.node);
        std::string answer;
        const auto records = nodeList(9, [](const Node &node) { return node.links > 0; }, from.first);
        const auto seen = address(from.first) + number(0x1940, 2) + number(1, 2);
        if (links.size() < limits.links) {
            std::string peers;
            unsigned total = 0;
            for (const auto &link : links)
                if (link->up) {
                    peers += address(link->ip);
                    ++total;
                }
            answer = "E" + std::string(body) + number(tcpPort(), 2) + seen + number(total, 1) + peers;
        } else {
            answer = "D" + std::string(body) + seen;
        }
        for (const auto &node : records)
            answer += pack(node);
        sendUdp(from, std::move(answer), true);
        return true;
    }

    // Answers to our own wish to link.
    bool accepted(Address from, std::string_view data)
    {
        const auto found = probes.find(from);
        if (found == probes.end() || found->second.cache != (data[0] == '2') || data.substr(1, 6) != text(found->second.first) || !validToken(data.substr(7, 6)))
            return false;
        auto &probe = found->second;
        if (probe.both.empty()) {
            probe.both = data.substr(1);
            probe.at = Clock::now();
            probe.sent = 1;
        } else if (probe.both != data.substr(1)) {
            return false;
        }
        sendUdp(from, (probe.cache ? "3" : "C") + probe.both, true);
        return true;
    }

    bool linkAnswer(Address from, std::string_view data)
    {
        const auto found = probes.find(from);
        if (found == probes.end() || found->second.both.empty() || data.substr(1, 12) != found->second.both || found->second.cache != (data[0] == '4'))
            return false;
        const bool cache = found->second.cache;
        probes.erase(found);
        count.answered += !cache;
        count.full += data[0] == 'D';
        Reader in{data.substr(13)};
        const auto tcp = data[0] == 'E' ? static_cast<std::uint16_t>(in.number(2)) : std::uint16_t{0};
        const auto seen = in.address();
        in.number(4); // Two constants of unknown meaning.
        const unsigned peers = data[0] == 'E' ? in.number(1) : 0;
        bool shared = false;
        for (unsigned i = 0; i < peers; ++i)
            shared |= static_cast<bool>(linkTo(in.address()));
        if (!in.good)
            return false;
        told(seen, cache);
        learnList(in.rest);
        if (data[0] != 'E')
            return true;
        if (const auto node = nodes.find(from.first); node != nodes.end())
            node->second.touched = Clock::now();
        if (shared) { // We already reach each other through a common neighbour.
            if (const auto node = nodes.find(from.first); node != nodes.end())
                node->second.avoidUntil = Clock::now() + 120s;
        } else if (self && tcp && links.size() < limits.links && !linkTo(from.first)) {
            connect(from.first, tcp);
        }
        return true;
    }

    // ---- Links

    std::shared_ptr<net::TcpStream> dialer(std::uint32_t ip)
    {
        if (!allowed(ip))
            return {};
        tcp::socket made(io);
        std::error_code error;
        made.open(tcp::v4(), error);
        if (!error && !config.bind.empty())
            made.bind({asio::ip::make_address_v4(config.bind), 0}, error);
        return error ? nullptr : net::adoptTcpStream(io, std::move(made));
    }

    bool has(const LinkPtr &link) const { return std::find(links.begin(), links.end(), link) != links.end(); }

    void connect(std::uint32_t ip, std::uint16_t tcp)
    {
        auto link = std::make_shared<Link>();
        link->wire = dialer(ip);
        if (!link->wire)
            return;
        link->ip = ip;
        link->outgoing = true;
        link->number = ++linkNumber;
        ++count.tried;
        links.push_back(link);
        const auto fail = [this, link](std::error_code error) {
            if (has(link))
                avoid(link->ip);
            drop(link, error ? error.message() : "unexpected answer");
        };
        link->wire->dialNumeric(asio::ip::address_v4(ip), tcp, [this, link, fail](std::error_code error) {
            if (!has(link))
                return;
            if (error) {
                fail(error);
                return;
            }
            link->stage = "greeting";
            link->wire->read(&link->digit, 1, true, [this, link, fail](std::error_code failed, std::size_t) {
                if (failed || !has(link) || link->digit < '0' || link->digit > '9') {
                    fail(failed);
                    return;
                }
                link->stage = "key exchange";
                link->wire->write(text(newBlock(Role::LinkClient)), [](std::error_code, std::size_t) {});
                link->wire->read(reinterpret_cast<char *>(link->block.data()), 16, true, [this, link, fail](std::error_code wrong, std::size_t) {
                    if (wrong || !has(link) || !winmx_cipher::isBlock(link->block, Role::LinkServer)) {
                        fail(wrong);
                        return;
                    }
                    const auto keys = winmx_cipher::linkServerKeys(link->block);
                    link->keys = {keys.receive, keys.transmit};
                    established(link);
                });
            });
        });
    }

    // Somebody connected to our TCP port and sent a key block.
    void arrived(NativeSocket native, const DataPort::Block &block, std::uint32_t ip)
    {
        if (winmx_cipher::isBlock(block, Role::Client) && roomCalls && ownRoom && allowed(ip) && ip != self) {
            count.tcpReached = true;
            roomCalls(native, block, dotted(ip)); // The channel knows whether there is a place.
            return;
        }
        auto wire = net::adoptNativeSocket(io, native);
        if (!wire)
            return;
        if (!allowed(ip) || ip == self) {
            ++count.refused;
            wire->close();
            return;
        }
        count.tcpReached = true;
        if (winmx_cipher::isBlock(block, Role::LinkClient)) {
            const auto older = linkTo(ip);
            // When both sides call at once, the call of the lower address stays.
            if (!self || (older && older->outgoing && !older->up && self < ip)) {
                wire->close();
                return;
            }
            if (older)
                drop(older, "the same user connected again");
            if (links.size() >= limits.links) {
                ++count.refused;
                wire->close();
                return;
            }
            auto link = std::make_shared<Link>();
            link->wire = std::move(wire);
            link->ip = ip;
            link->number = ++linkNumber;
            ++count.tried;
            link->block = newBlock(Role::LinkServer);
            link->keys = winmx_cipher::linkServerKeys(link->block);
            links.push_back(link);
            link->wire->write(text(link->block), [this, link](std::error_code error, std::size_t) {
                if (error)
                    drop(link);
                else if (has(link))
                    established(link);
            });
        } else if (winmx_cipher::isBlock(block, Role::SecondaryClient)) {
            const auto fromThere = std::count_if(sessions.begin(), sessions.end(), [&](const auto &item) { return !item.second->own && item.second->ip == ip; });
            // Somebody with an unknown address can still have a name that is on the list. That
            // shows at the login. Until then there is no place taken for them.
            const bool known = guestList.address(ip);
            const auto unknown = std::count_if(sessions.begin(), sessions.end(), [](const auto &item) { return !item.second->seat; });
            const bool listed = known || (guestList.names() && unknown < 8);
            if (guests() >= limits.secondaries || fromThere >= 3 || !listed) {
                count.turnedAway += !listed;
                refuse(std::move(wire));
                return;
            }
            auto session = std::make_shared<Session>();
            session->wire = std::move(wire);
            session->ip = ip;
            session->seat = known;
            welcome(session);
        } else {
            ++count.refused; // Also somebody who looks for a channel while there is none.
            wire->close();
        }
    }

    // No place left. Say who has one, like a peer cache does.
    void refuse(std::shared_ptr<net::TcpStream> wire)
    {
        ++count.refused;
        const auto reply = text(newBlock(Role::Cache)) + sealNodes(nodeList(20, [](const Node &node) { return node.seats > 0; }));
        sentBytes(reply.size());
        wire->write(reply, [wire](std::error_code, std::size_t) { wire->close(); });
    }

    void established(const LinkPtr &link)
    {
        link->up = true;
        link->since = link->lastIn = link->lastOut = Clock::now();
        ++count.made;
        say("Link " + std::to_string(link->number) + ": connected, " + (link->outgoing ? "we called." : "the other side called."));
        if (const auto node = nodes.find(link->ip); node != nodes.end())
            node->second.touched = Clock::now();
        if (roomsOwed) {
            askForRooms();
            roomsAgain = Clock::now() + 20s; // Once more when the other links stand, for those the first call missed.
        }
        read(link);
    }

    void drop(const LinkPtr &link, const std::string &reason = "closed by us")
    {
        if (!has(link))
            return;
        const auto name = "Link " + std::to_string(link->number) + ": ";
        if (link->up) {
            ++count.lost;
            count.linkProblem = "ended after " + std::to_string(secondsSince(link->since)) + " seconds: " + reason;
            say(name + count.linkProblem + ". " + std::to_string(link->framesIn) + " messages received, " + std::to_string(link->framesOut) + " sent.");
        } else {
            count.linkProblem = std::string("no link, ") + link->stage + ": " + reason;
            say(name + count.linkProblem + '.');
        }
        links.erase(std::find(links.begin(), links.end(), link));
        link->wire->close();
        if (!link->up)
            return;
        // Whoever ends it again and again is asked less and less often.
        if (Clock::now() - link->since < 60s)
            avoid(link->ip);
        else if (const auto node = nodes.find(link->ip); node != nodes.end())
            node->second.failures = 0;
        // Some were passed over only because this neighbour reached them. Now they are needed.
        const auto soon = Clock::now() + 3s;
        for (auto &[ip, known] : nodes)
            if (!known.failures && ip != link->ip)
                known.avoidUntil = std::min(known.avoidUntil, soon);
    }

    void read(const LinkPtr &link)
    {
        if (in.now() < 0) { // Over the limit. Let the network wait.
            const auto pause = std::make_shared<asio::steady_timer>(io, 100ms);
            pause->async_wait([this, link, pause](std::error_code) {
                if (has(link))
                    read(link);
            });
            return;
        }
        link->wire->read(link->header.data(), frameSize, true, [this, link](std::error_code error, std::size_t size) {
            if (error || !has(link)) {
                drop(link, error == asio::error::eof ? "the other side closed it" : error.message());
                return;
            }
            arrivedBytes(size);
            link->lastIn = Clock::now();
            winmx_cipher::decrypt(link->header.data(), frameSize, link->keys.receive);
            const auto head = unpackFrame({link->header.data(), frameSize});
            if (!head.length || head.length > 4096) {
                odd("link, wrong length", head.length);
                drop(link, "a message we cannot read, length " + std::to_string(head.length));
                return;
            }
            link->payload.resize(head.length);
            link->wire->read(link->payload.data(), head.length, true, [this, link, head](std::error_code failed, std::size_t count) {
                if (failed || !has(link)) {
                    drop(link, failed == asio::error::eof ? "the other side closed it" : failed.message());
                    return;
                }
                ++link->framesIn;
                arrivedBytes(count);
                winmx_cipher::decrypt(link->payload.data(), count, link->keys.receive);
                received(link, head);
                if (has(link))
                    read(link);
            });
        });
    }

    std::string frame(std::string_view payload, unsigned char hop = 0)
    {
        Frame head;
        head.ip = self;
        head.udp = ownUdp;
        head.tcp = tcpPort();
        head.sequence = counter | randomNumber(256) << 24;
        head.hop = hop;
        head.links = freeLinks();
        head.seats = freeSeats();
        counter = counter >= 16'000'000 ? 1000 : counter + 1;
        return pack(head, payload);
    }

    void send(const LinkPtr &link, unsigned urgency, std::string bytes)
    {
        if (!link->up)
            return;
        link->waiting += bytes.size();
        link->output.emplace(urgency, std::move(bytes));
        while (link->waiting > maxLinkQueue) { // A slow neighbour loses what is least urgent.
            const auto last = std::prev(link->output.end());
            link->waiting -= last->second.size();
            link->output.erase(last);
            ++count.overBudget;
        }
        write(link);
    }

    void write(const LinkPtr &link)
    {
        if (link->writing || link->output.empty())
            return;
        const auto next = link->output.begin();
        if (next->first && out.now() < 0)
            return; // The timer comes back to it.
        auto bytes = std::move(next->second);
        link->output.erase(next);
        link->waiting -= bytes.size();
        winmx_cipher::encrypt(bytes.data(), bytes.size(), link->keys.transmit);
        sentBytes(bytes.size());
        link->writing = true;
        link->wire->write(std::move(bytes), [this, link](std::error_code error, std::size_t) {
            link->writing = false;
            if (error) {
                drop(link, error.message());
            } else if (has(link)) {
                ++link->framesOut;
                link->lastOut = Clock::now();
                write(link);
            }
        });
    }

    bool duplicate(Known &origin, std::uint32_t sequence, std::string_view payload)
    {
        const auto now = Clock::now();
        const auto sum = checksum(payload);
        unsigned same = 0;
        const unsigned most = payload == "N" ? 5 : 3;
        for (auto it = origin.seen.begin(); it != origin.seen.end(); ++it) {
            if (now > it->last + 720s) {
                origin.seen.erase(it, origin.seen.end());
                break;
            }
            if (it->sequence == sequence) {
                it->last = now;
                return true;
            }
            if (it->sum == sum && now < it->first + 60s && ++same == most)
                return true;
        }
        constexpr std::pair<std::chrono::seconds, long> rates[] = {{60s, 31}, {120s, 51}, {300s, 111}, {600s, 181}};
        for (const auto &[time, most] : rates)
            if (std::count_if(origin.seen.begin(), origin.seen.end(), [&](const Seen &item) { return now - item.first < time; }) >= most)
                return true;
        origin.seen.push_front({sequence, sum, now, now});
        if (origin.seen.size() > maxSeen)
            origin.seen.pop_back();
        return false;
    }

    void received(const LinkPtr &link, const Frame &head)
    {
        const std::string payload = std::move(link->payload);
        const char type = payload[0];
        if (type < 'A' || type > 'Z' || (!head.hop && head.ip != link->ip)) {
            odd(type < 'A' || type > 'Z' ? "link, unknown type" : "link " + letter(type) + ", wrong origin", payload.size());
            return;
        }
        // The neighbour already has what waits for it here.
        for (auto it = link->output.begin(); it != link->output.end(); ++it)
            if (std::string_view(it->second).substr(0, 12) == std::string_view(link->header.data(), 12)) {
                link->waiting -= it->second.size();
                link->output.erase(it);
                ++count.duplicates;
                return;
            }
        if (head.ip == self) {
            ++count.duplicates;
            return;
        }
        if (!allowed(head.ip)) {
            ++count.refused;
            count.blocked += config.rules && config.rules->contains(head.ip);
            return;
        }
        if (type == 'Z' && head.hop >= 8 && head.ip == link->ip)
            return; // Only there to keep the connection open.
        learn({head.ip, head.udp, head.tcp, head.links, head.seats, 0});
        const auto origin = nodes.find(head.ip);
        if (origin == nodes.end())
            return;
        if (duplicate(origin->second, head.sequence, payload)) {
            ++count.duplicates;
            return;
        }
        const Address from{head.ip, head.udp};
        if (type >= 'S' && type <= 'V')
            wanted(link->ip, from, head.sequence, payload);
        else if (type == 'N' && payload.size() == 1)
            announceRoom(from, head.sequence);
        else if (type == 'B')
            learnList(std::string_view(payload).substr(1, 240));

        const unsigned hop = head.hop + 1u;
        if (hop >= hopLimit(type))
            return;
        const bool quiet = std::string_view("AGHINO").find(type) != std::string_view::npos;
        auto next = head;
        next.hop = static_cast<unsigned char>(hop);
        const auto bytes = pack(next, payload);
        for (const auto &other : std::vector(links))
            if (other != link && other->up) {
                send(other, quiet ? std::max(3u, hop / 2 + 1) : hop + 1, bytes);
                ++count.framesRelayed;
            }
    }

    // Goes out when there is room. What waits for longer than 16 seconds is dropped and counted.
    std::uint32_t flood(const std::string &payload, bool first = false)
    {
        auto bytes = frame(payload);
        const auto sequence = unpackFrame(bytes).sequence;
        if (floods.size() < 32)
            floods.emplace(first ? floods.begin() : floods.end(), std::move(bytes), Clock::now());
        else
            ++count.searchesDropped;
        flushFloods(Clock::now());
        return sequence;
    }

    void flushFloods(Time now)
    {
        while (!flooded.empty() && now - flooded.front() > 600s)
            flooded.pop_front();
        for (auto it = floods.begin(); it != floods.end();) {
            const bool late = now - it->second > 16s;
            it = late ? floods.erase(it) : std::next(it);
            count.searchesDropped += late;
        }
        while (!floods.empty()) {
            if (!roomToFlood(flooded, now))
                return;
            for (const auto &link : std::vector(links))
                send(link, 1, floods.front().first);
            floods.pop_front();
            flooded.push_back(now);
        }
    }

    // ---- Searches

    void wanted(std::uint32_t via, Address from, std::uint32_t sequence, std::string_view payload)
    {
        ++count.searchesSeen;
        Lookup lookup;
        lookup.from = from;
        lookup.via = via;
        lookup.sequence = sequence;
        Reader in{payload.substr(1)};
        lookup.line = static_cast<unsigned char>(in.number(1));
        const auto media = in.number(1);
        if (payload[0] >= 'U') {
            const auto hash = in.bytes(16);
            if (in.good)
                lookup.query = Query::digest(hash);
        } else {
            lookup.query = Query::words(in.text(400), media);
        }
        if (!in.good) {
            odd("search " + letter(payload[0]), payload.size());
            return;
        }
        enqueue(std::move(lookup));
    }

    void enqueue(Lookup lookup)
    {
        if (!lookup.query.useful())
            return;
        if (lookups.size() >= limits.pending && !lookup.session) {
            // One neighbour must not fill the queue for all. The one with the most waiting gives way.
            std::map<std::uint32_t, unsigned> share;
            for (const auto &waiting : lookups)
                if (!waiting.session)
                    ++share[waiting.via];
            ++count.searchesDropped;
            const auto most = std::max_element(share.begin(), share.end(), [](const auto &one, const auto &other) { return one.second < other.second; });
            if (most == share.end() || most->second <= share[lookup.via] + 1)
                return;
            const auto newest = std::find_if(lookups.rbegin(), lookups.rend(), [&](const Lookup &waiting) { return !waiting.session && waiting.via == most->first; });
            lookups.erase(std::next(newest).base());
        }
        if (lookup.session)
            lookups.push_front(std::move(lookup)); // Our own users wait for it.
        else
            lookups.push_back(std::move(lookup));
    }

    void search()
    {
        lookupCredit = std::min<double>(limits.searches, lookupCredit + limits.searches / 10.0);
        const auto until = Clock::now() + 40ms; // Of every 100.
        while (!lookups.empty() && lookupCredit >= 1 && Clock::now() < until) {
            lookupCredit -= 1;
            const auto lookup = std::move(lookups.front());
            lookups.pop_front();
            ++count.searchesDone;
            unsigned found = 0;
            const auto asker = sessions.find(lookup.session);
            // Another user is the first one each time, so nobody is always cut off.
            std::vector<SessionPtr> order;
            for (const auto &[id, session] : sessions)
                if (session->online && id != lookup.session && session->line >= lookup.line)
                    order.push_back(session);
            if (!order.empty())
                std::rotate(order.begin(), order.begin() + randomNumber(static_cast<std::uint32_t>(order.size())), order.end());
            for (const auto &session : order) {
                const auto answer = [&](const IndexedFile &file) {
                    ++found;
                    auto data = "N" + number(lookup.sequence, 4) + cstring(file.path) + file.tail() + number(session->line, 1) +
                                address(session->own ? self : session->ip) + cstring(session->name) + cstring(session->queue);
                    if (!lookup.session) {
                        if (served.size() < 4096 && ++served[lookup.from] <= 400) { // A forged sender must not get more.
                            ++count.resultsSent;
                            sendUdp(lookup.from, std::move(data), false);
                        } else {
                            ++count.overBudget;
                        }
                    } else if (asker != sessions.end()) {
                        deliver(asker->second, lookup.sequence, {self, ownUdp}, data);
                    }
                };
                for (const auto &[path, file] : session->files) {
                    if (found >= maxResults)
                        break;
                    if (lookup.query.matches(file))
                        answer(file);
                }
                if (session->own && library && found < maxResults)
                    for (const auto &file : library->search(lookup.query, maxResults - found))
                        answer(file);
            }
        }
    }

    bool deliver(const SessionPtr &session, std::uint32_t sequence, Address from, std::string_view data)
    {
        for (auto &asked : session->asked)
            if (asked.sequence == sequence) {
                if (asked.results >= 5000)
                    return true;
                ++asked.results;
                send(session, 0x177a, number(asked.id, 4) + address(from.first) + number(from.second, 2) + std::string(data), true);
                return true;
            }
        return false;
    }

    bool result(Address from, std::string_view data)
    {
        Reader in{data.substr(1)};
        const auto sequence = in.number(4);
        in.text(1024);
        in.bytes(24);
        in.bytes(in.number(1));
        in.bytes(1);
        const auto owner = in.address();
        in.text(96);
        in.text(256);
        if (!in.good)
            return false;
        if (config.rules && config.rules->contains(owner)) {
            ++count.refused;
            ++count.blocked;
            return true;
        }
        for (const auto &[id, session] : sessions)
            if (deliver(session, sequence, from, data)) {
                ++count.resultsReceived;
                return true;
            }
        return true; // Too late, or stopped.
    }

    void ask(const SessionPtr &session, std::string_view body, bool hash)
    {
        Reader in{body};
        const auto id = in.number(4);
        const auto line = in.bytes(2).substr(0, 1);
        const auto media = in.bytes(2).substr(0, 1);
        std::string payload;
        Query query;
        if (hash) {
            const auto digest = in.bytes(16);
            payload = std::string(session->port ? "U" : "V") + std::string(line) + std::string(media) + std::string(digest);
            query = Query::digest(digest);
        } else {
            const auto first = in.text(400), second = in.text(400);
            if (!in.good && first.empty())
                return;
            in.good = true; // The second one may be missing.
            const auto words = first.empty() ? second : first;
            if (words.empty())
                return;
            payload = std::string(session->port ? "S" : "T") + std::string(line) + std::string(media) + cstring(words);
            query = Query::words(words, static_cast<unsigned char>(media[0]));
        }
        if (!in.good) {
            odd("search of a user", body.size());
            return;
        }
        const auto sum = checksum(payload);
        const auto same = std::count_if(session->recent.begin(), session->recent.end(), [&](const auto &item) { return item.second == sum; });
        if (!session->own && (session->recent.size() >= 10 || same >= 4)) {
            ++count.searchesDropped;
            return;
        }
        session->recent.emplace_back(Clock::now(), sum);
        if (session->recent.size() > 64)
            session->recent.pop_front();
        ++count.searchesOwn;
        const auto sequence = flood(payload, session->own);
        while (session->asked.size() >= 8)
            session->asked.pop_front();
        session->asked.push_back({id, sequence});
        Lookup lookup;
        lookup.query = std::move(query);
        lookup.sequence = sequence;
        lookup.line = static_cast<unsigned char>(line[0]);
        lookup.session = session->serial;
        enqueue(std::move(lookup));
    }

    // ---- Chat rooms

    void announceRoom(Address to, std::uint32_t token)
    {
        // Where it goes is what a frame says, not where that really came from.
        if (ownRoom && ownRoom->users && ownRoom->capacity && !ownRoom->name.empty() && answers >= 1 && answers-- >= 1)
            sendUdp(to, "G" + number(token, 4) + number(std::min(ownRoom->users, 600u), 4) + number(std::min(ownRoom->capacity, 600u), 4) +
                        number(ownRoom->port ? ownRoom->port : tcpPort(), 2) + cstring(ownRoom->name.substr(0, 60)) + cstring(ownRoom->topic.substr(0, 400)), true);
    }

    bool roomFound(Address from, std::string_view body)
    {
        Reader in{body};
        const auto token = in.number(4);
        Room room;
        room.users = in.number(4);
        room.capacity = in.number(4);
        const auto tcp = static_cast<std::uint16_t>(in.number(2));
        const auto name = in.text(60);
        room.topic = in.text(400);
        if (!in.good || room.users > 600 || room.capacity > 600 || !tcp || name.empty() || !clean(name))
            return false;
        if (std::find(roomTokens.begin(), roomTokens.end(), token) == roomTokens.end() || rooms.size() >= 500)
            return true;
        addRoom(std::move(room), name, from.first, tcp);
        return true;
    }

    void addRoom(Room room, const std::string &name, std::uint32_t ip, std::uint16_t tcp)
    {
        auto digits = peerId(ip, tcp).substr(6);
        for (auto &c : digits)
            c = c >= 'a' ? static_cast<char>(c - 32) : c;
        room.name = name + '_' + digits;
        const auto &kept = rooms[room.name] = room;
        for (const auto &[id, session] : std::map(sessions))
            if (session->rooms && Clock::now() - *session->rooms < 300s)
                show(session, kept);
    }

    void show(const SessionPtr &session, const Room &room)
    {
        send(session, 0x238e, number(room.users, 4) + number(room.capacity, 4) + cstring(room.name) + cstring(room.topic), true);
    }

    void listRooms(const SessionPtr &session)
    {
        const auto now = Clock::now();
        for (const auto &[name, room] : std::map(rooms))
            show(session, room);
        session->rooms = now;
        if (ownRoom && ownRoom->users && self)
            addRoom({{}, ownRoom->topic, ownRoom->users, ownRoom->capacity, now}, ownRoom->name, self, ownRoom->port ? ownRoom->port : tcpPort());
        askForRooms();
    }

    void askForRooms()
    {
        const auto now = Clock::now();
        // Before the first link nobody would hear it. Then it is asked as soon as there is one.
        roomsOwed = std::none_of(links.begin(), links.end(), [](const LinkPtr &link) { return link->up; });
        if (roomsOwed || (roomsAsked != Time{} && now - roomsAsked < 15s))
            return;
        roomsAsked = now;
        roomTokens.push_back(flood("N"));
        if (roomTokens.size() > 8)
            roomTokens.pop_front();
    }

    // ---- Between users of different primary users

    SessionPtr user(const std::string &name) const
    {
        SessionPtr found;
        for (const auto &[id, session] : sessions)
            if (session->online && session->name == name && (!found || session->own))
                found = session;
        return found;
    }

    std::string request(const Deal &deal) const
    {
        const std::string kind(1, deal.kind);
        if (deal.second.empty())
            return kind + "A" + deal.first + (deal.kind == 'K' || deal.kind == 'L' ? cstring(deal.user) : "");
        return kind + "C" + deal.first + deal.second + deal.data;
    }

    bool open(Deal deal)
    {
        const auto mine = std::count_if(deals.begin(), deals.end(), [&](const auto &item) { return item.second.session == deal.session; });
        const auto session = sessions.find(deal.session);
        const bool own = session != sessions.end() && session->second->own;
        if (deals.size() >= limits.pending || mine >= (own ? limits.pending / 2 : 32)) {
            ++count.overBudget;
            return false;
        }
        deal.first = text(makeToken());
        const auto &kept = deals[deal.first] = std::move(deal);
        sendUdp(kept.to, request(kept), true);
        return true;
    }

    void failed(const Deal &deal)
    {
        const auto found = sessions.find(deal.session);
        if (found == sessions.end())
            return;
        const auto who = cstring(peerId(deal.to.first, deal.to.second)) + cstring(deal.user);
        const std::string late("Request timed out.\0", 19);
        if (deal.kind == 'K')
            send(found->second, 0x138b, who + late);
        else if (deal.kind == 'J')
            send(found->second, 0x13ed, who + late);
        else if (deal.kind == 'L')
            send(found->second, 0x1bd0, who + std::string("Browse operation timed out.\0", 28));
        else if (deal.second.empty())
            undelivered(found->second, deal.subtype, who, deal.path, late);
    }

    void undelivered(const SessionPtr &session, char subtype, const std::string &who, const std::string &path, const std::string &why)
    {
        if (subtype == 1 || subtype == 2)
            send(session, 0x1fa4, who + cstring(path) + why);
        else if (subtype == 4)
            send(session, 0x1fae, who + cstring(path));
    }

    bool relayed(Address from, std::string_view data)
    {
        const char kind = data[0], step = data[1];
        const auto first = std::string(data.substr(2, 6));
        const auto size = data.size();
        const OfferKey key{kind, from, first};
        if (kind == 'K' && step == 'A') {
            Reader in{data.substr(8)};
            const auto name = in.text(96);
            if (!in.good || !validToken(first))
                return false;
            if (const auto target = user(name))
                sendUdp(from, "KB" + first + number(target->line, 1) + number(static_cast<std::uint32_t>(secondsSince(target->since)), 4) +
                              number(static_cast<std::uint32_t>(std::min<std::size_t>(fileCount(*target), 65535)), 2) + cstring(target->queue), true);
            else
                sendUdp(from, "KC" + first + std::string("User offline or switched hosts.\0", 32), true);
            return true;
        }
        if (step == 'A') {
            Reader in{data.substr(8)};
            const auto name = kind == 'L' ? in.text(96) : std::string{};
            if (!in.good || (kind != 'L' && size != 8) || !validToken(first))
                return false;
            auto found = offers.find(key);
            if (found == offers.end()) {
                const auto same = std::count_if(offers.begin(), offers.end(), [&](const auto &item) { return std::get<0>(item.first) == kind; });
                if (offers.size() >= limits.pending || same >= (kind == 'M' ? 512 : 64)) {
                    ++count.overBudget;
                    return true;
                }
                Offer offer{makeToken()};
                if (kind == 'L')
                    if (const auto target = user(name))
                        offer.chunks = listing(target);
                found = offers.emplace(key, std::move(offer)).first;
            }
            auto answer = std::string(1, kind) + "B" + first + text(found->second.second);
            if (kind == 'L') {
                const auto &chunks = found->second.chunks;
                answer += number(chunks ? static_cast<std::uint32_t>(chunks->size()) : 0, 2);
                if (!chunks)
                    answer += std::string("User offline or switched hosts.\0", 32);
            }
            sendUdp(from, std::move(answer), true);
            return true;
        }
        if (step == 'C' && kind != 'K') {
            const auto found = offers.find(key);
            if (size < 14 || found == offers.end() || data.substr(8, 6) != text(found->second.second))
                return false;
            return offered(found->first, found->second, data.substr(14));
        }
        // Everything else answers us.
        const auto found = deals.find(first);
        if (found == deals.end())
            return validToken(first); // Late, most likely.
        auto &deal = found->second;
        if (deal.kind != kind || deal.to != from)
            return false;
        const auto session = sessions.find(deal.session);
        const auto who = cstring(peerId(from.first, from.second)) + cstring(deal.user);
        const auto finish = [&] { deals.erase(found); };
        if (session == sessions.end()) {
            finish();
            return true;
        }
        if (kind == 'K') {
            Reader in{data.substr(8)};
            if (step == 'B') {
                const auto line = in.number(1), seconds = in.number(4), files = in.number(2);
                const auto status = in.text(200);
                if (!in.good)
                    return false;
                send(session->second, 0x138a, who + number(line, 2) + number(seconds, 4) + number(files, 2) + cstring(status.substr(0, 63)));
            } else {
                const auto why = in.text(256);
                if (step != 'C' || !in.good)
                    return false;
                send(session->second, 0x138b, who + cstring(why));
            }
            finish();
            return true;
        }
        if (step == 'B') {
            if (size < 14 || (kind != 'L' && size != 14) || !validToken(data.substr(8, 6)) ||
                (!deal.second.empty() && deal.second != data.substr(8, 6)))
                return false;
            const bool again = !deal.second.empty();
            deal.second = data.substr(8, 6);
            deal.at = Clock::now();
            if (kind != 'L') {
                sendUdp(from, request(deal), true);
                return true;
            }
            Reader in{data.substr(14)};
            const auto chunks = in.number(2);
            if (!in.good)
                return false;
            if (!chunks) {
                const auto why = in.rest.empty() ? std::string{} : in.text(256);
                send(session->second, 0x1bd0, who + cstring(why));
                finish();
            } else if (!again) {
                deal.chunks = chunks;
                deal.sent = 1;
                requestChunks(deal, false);
            }
            return true;
        }
        if (step != 'D' || size < 14 || deal.second.empty() || data.substr(8, 6) != deal.second)
            return false;
        if (kind == 'M') {
            finish();
        } else if (kind == 'J') {
            Reader in{data.substr(14)};
            deal.at = Clock::now();
            deal.sent = 3; // It arrived, so there is no reason to send it again.
            if (in.rest.empty())
                return true;
            const auto status = in.text(256);
            if (!in.good)
                return false;
            send(session->second, 0x13ed, who + cstring(status.substr(0, 63)));
            finish();
        } else {
            Reader in{data.substr(14)};
            const auto index = in.number(2);
            if (!in.good || !deal.open.erase(index))
                return in.good;
            deal.at = Clock::now();
            deal.sent = 1;
            deal.early.emplace(index, in.rest);
            for (auto next = deal.early.find(deal.wanted); next != deal.early.end(); next = deal.early.find(deal.wanted)) {
                deal.rest += next->second;
                deal.early.erase(next);
                ++deal.wanted;
            }
            // Entries of the list, whole ones only.
            for (;;) {
                Reader entry{deal.rest};
                const auto path = entry.text(1024);
                const auto fields = entry.rest;
                entry.bytes(24);
                const auto more = entry.number(1);
                entry.bytes(more);
                if (!entry.good)
                    break;
                send(session->second, 0x1bbc, who + cstring(path) + std::string(fields.substr(0, 25 + more)), true);
                deal.rest.erase(0, deal.rest.size() - entry.rest.size());
            }
            if (deal.wanted == deal.chunks) {
                send(session->second, 0x1bc6, who);
                finish();
            } else if (deal.rest.size() > 8192) { // Not a list.
                send(session->second, 0x1bd0, who + '\0');
                finish();
                return false;
            } else {
                requestChunks(deal, false);
            }
        }
        return true;
    }

    // Ten at a time, forty on their way at most.
    void requestChunks(Deal &deal, bool again)
    {
        const auto ask = [&](const std::vector<unsigned> &indices) {
            auto data = "LC" + deal.first + deal.second + number(static_cast<std::uint32_t>(indices.size()), 1);
            for (const auto index : indices)
                data += number(index, 2);
            sendUdp(deal.to, std::move(data), true);
        };
        if (again) {
            std::vector<unsigned> late;
            for (const auto index : deal.open)
                if (late.size() < 10)
                    late.push_back(index);
            if (!late.empty())
                ask(late);
        }
        while (deal.open.size() <= 30 && deal.nextChunk < deal.chunks) {
            std::vector<unsigned> next;
            while (next.size() < 10 && deal.nextChunk < deal.chunks) {
                deal.open.insert(deal.nextChunk);
                next.push_back(deal.nextChunk++);
            }
            ask(next);
        }
    }

    // The second half of a request from elsewhere: now we know that the address is not forged.
    bool offered(const OfferKey &key, Offer &offer, std::string_view body)
    {
        const auto kind = std::get<0>(key);
        const auto from = std::get<1>(key);
        const auto both = std::get<2>(key) + text(offer.second);
        Reader in{body};
        offer.at = Clock::now();
        if (kind == 'L') {
            if (!offer.chunks)
                return true;
            for (auto left = in.number(1); left && in.good; --left)
                if (const auto index = in.number(2); in.good && index < offer.chunks->size())
                    sendUdp(from, "LD" + both + number(index, 2) + (*offer.chunks)[index], false);
            return in.good;
        }
        if (kind == 'M') {
            const auto subtype = in.number(1);
            if (!offer.done && !deliver(static_cast<char>(subtype), from, in.rest))
                return in.good && in.rest.size() > 3; // Unknown here. The other side gives up by itself.
            offer.done = true;
            sendUdp(from, "MD" + both, true);
            return true;
        }
        if (!offer.done) {
            const auto author = in.text(96), target = in.text(96), message = in.text(1000);
            if (!in.good)
                return false;
            if (!deliverMail(target, from, author, message, {0, key, 0, {}}))
                return true;
            offer.done = true;
        }
        if (!offer.reply.empty())
            sendUdp(from, "JD" + both + cstring(offer.reply), true);
        return true;
    }

    bool deliverMail(const std::string &target, Address from, const std::string &author, const std::string &message, Mail entry)
    {
        const auto receiver = user(target);
        if (!receiver || mail.size() >= limits.pending)
            return false;
        const auto number = text(makeToken()) + text(makeToken());
        entry.session = receiver->serial;
        entry.user = target;
        mail[number] = std::move(entry);
        send(receiver, 0x13f6, number + cstring(peerId(from.first, from.second)) + cstring(author) + cstring(message));
        return true;
    }

    // Requests and answers about one file, for a user of ours.
    bool deliver(char subtype, Address from, std::string_view body)
    {
        Reader in{body};
        const auto option = subtype == 1 ? in.number(1) : 0u;
        const auto line = subtype == 1 ? in.number(1) : 0u;
        const auto route = subtype == 2 || subtype == 4 ? std::string(in.bytes(6)) : std::string{};
        const auto author = in.text(96), target = in.text(96), path = in.text(1024);
        const auto receiver = user(target);
        if (!in.good || !receiver)
            return false;
        const auto who = cstring(peerId(from.first, from.second)) + cstring(author) + cstring(path);
        if (!route.empty()) {
            Reader place{route};
            const auto ip = place.address();
            if (place.number(2) && !allowed(ip)) {
                ++count.refused;
                return false;
            }
        }
        switch (subtype) {
        case 1: send(receiver, 0x1fb8, who + number(line, 2) + number(option != 0, 1)); return true;
        case 2: send(receiver, 0x1fd6, cstring(target) + who + route); return true;
        case 4: send(receiver, 0x1fc2, cstring(target) + who + route); return true;
        case 3: {
            const auto status = in.text(256);
            if (in.good)
                send(receiver, 0x1fa4, who + cstring(status));
            return in.good;
        }
        case 5: {
            const auto position = in.number(4);
            if (in.good)
                send(receiver, 0x1fcc, who + number(position, 4));
            return in.good;
        }
        default: return false;
        }
    }

    Chunks listing(const SessionPtr &session)
    {
        if (session->listing)
            return session->listing;
        const bool own = session->own && library;
        if (auto current = own ? libraryListing.lock() : nullptr)
            return current;
        auto chunks = std::make_shared<std::vector<std::string>>();
        eachFile(*session, [&](const IndexedFile &file) {
            const auto entry = cstring(file.path) + file.tail();
            if (chunks->empty() || chunks->back().size() + entry.size() > 1200) {
                if (chunks->size() == 65535)
                    return;
                chunks->emplace_back();
            }
            chunks->back() += entry;
        });
        if (own) // Too large to keep.
            libraryListing = chunks;
        else
            session->listing = chunks;
        return chunks;
    }

    // ---- Our own user and the secondary users

    void attached(NativeSocket native)
    {
        for (const auto &[id, session] : std::map(sessions))
            if (session->own)
                close(session);
        auto session = std::make_shared<Session>();
        session->wire = net::adoptNativeSocket(io, native);
        if (!session->wire)
            return;
        session->own = true;
        session->serial = ++serial;
        sessions[session->serial] = session;
        session->wire->write("1", [](std::error_code, std::size_t) {});
        session->wire->read(reinterpret_cast<char *>(session->block.data()), 16, true, [this, session](std::error_code error, std::size_t) {
            if (error || !winmx_cipher::isBlock(session->block, Role::SecondaryClient))
                close(session);
            else
                welcome(session);
        });
    }

    void welcome(const SessionPtr &session)
    {
        if (!session->serial) {
            session->serial = ++serial;
            sessions[session->serial] = session;
        }
        session->block = newBlock(Role::SecondaryServer);
        session->keys = winmx_cipher::secondaryServerKeys(session->block);
        session->wire->write(text(session->block), [this, session](std::error_code error, std::size_t) {
            if (error)
                close(session);
            else
                read(session);
        });
    }

    void close(const SessionPtr &session)
    {
        if (!sessions.erase(session->serial))
            return;
        for (const auto &[path, file] : session->files)
            indexed -= file.memory();
        session->files.clear();
        session->wire->close();
        for (auto it = deals.begin(); it != deals.end();)
            it = it->second.session == session->serial ? deals.erase(it) : std::next(it);
    }

    bool has(const SessionPtr &session) const { return sessions.count(session->serial); }

    void send(const SessionPtr &session, std::uint16_t type, std::string payload, bool optional = false)
    {
        if (!has(session))
            return;
        if (session->waiting + payload.size() > (session->own ? maxOwnQueue : maxGuestQueue)) {
            ++count.overBudget;
            if (!optional)
                close(session);
            return;
        }
        auto bytes = *encodeFrame(LegacyWire::Wpn, type, payload);
        session->waiting += bytes.size();
        session->output.push_back(std::move(bytes));
        write(session);
    }

    void write(const SessionPtr &session)
    {
        if (session->writing || session->output.empty() || (!session->own && out.now() < -out.rate))
            return;
        std::string bytes;
        while (!session->output.empty() && bytes.size() < 16384) {
            bytes += session->output.front();
            session->output.pop_front();
        }
        session->waiting -= bytes.size();
        winmx_cipher::encrypt(bytes.data(), bytes.size(), session->keys.transmit);
        if (!session->own)
            sentBytes(bytes.size());
        session->writing = true;
        session->wire->write(std::move(bytes), [this, session](std::error_code error, std::size_t) {
            session->writing = false;
            session->lastOut = Clock::now();
            if (error)
                close(session);
            else if (has(session))
                write(session);
        });
    }

    // Whoever sends too much is read more slowly.
    bool within(Session &session)
    {
        const auto now = Clock::now();
        const auto seconds = std::chrono::duration<double>(now - session.allowanceAt).count();
        session.allowanceAt = now;
        session.allowance = std::min(60.0, session.allowance + 3 * seconds);
        session.filesAllowance = std::min(2000.0, session.filesAllowance + 500 * seconds);
        return session.own || (session.allowance > 0 && session.filesAllowance > 0 && in.now() > -in.rate);
    }

    void read(const SessionPtr &session)
    {
        if (!within(*session)) {
            const auto pause = std::make_shared<asio::steady_timer>(io, 200ms);
            pause->async_wait([this, session, pause](std::error_code) {
                if (has(session))
                    read(session);
            });
            return;
        }
        session->wire->read(session->header.data(), 4, true, [this, session](std::error_code error, std::size_t) {
            if (error || !has(session)) {
                close(session);
                return;
            }
            winmx_cipher::decrypt(session->header.data(), 4, session->keys.receive);
            const auto header = *decodeHeader(LegacyWire::Wpn, session->header);
            if (header.length > 4096 || (!session->online && header.type != 0x03e9)) {
                odd("user, wrong start or length", header.length);
                close(session);
                return;
            }
            const auto complete = [this, session, type = header.type](std::error_code failed, std::size_t size) {
                if (failed || !has(session)) {
                    close(session);
                    return;
                }
                if (!session->own)
                    arrivedBytes(size + 4);
                session->lastIn = Clock::now();
                (type >= 0x0fa1 && type <= 0x0fa4 ? session->filesAllowance : session->allowance) -= 1;
                winmx_cipher::decrypt(session->payload.data(), size, session->keys.receive);
                const std::string body = session->payload;
                if (!handle(session, type, Reader{body})) {
                    odd("user, message " + std::to_string(type), body.size());
                    if (!session->online)
                        close(session);
                }
                if (has(session))
                    read(session);
            };
            session->payload.resize(header.length);
            if (header.length)
                session->wire->read(session->payload.data(), header.length, true, complete);
            else
                complete({}, 0);
        });
    }

    bool login(const SessionPtr &session, Reader in)
    {
        auto name = in.text(61);
        const auto line = in.number(2), tcp = in.number(2);
        if (!in.good || !in.rest.empty() || session->online || !clean(name))
            return false;
        if (!session->own && !session->seat) {
            if (!guestList.name(name) || guests() >= limits.secondaries) {
                count.turnedAway += !guestList.name(name);
                ++count.refused;
                close(session);
                return true;
            }
            session->seat = true;
        }
        session->typed = name;
        // Chat rooms expect three digits before the number we add.
        std::replace(name.begin(), name.end(), ' ', '_');
        name.resize(std::min<std::size_t>(name.size(), 40));
        if (name.size() < 2)
            name += std::to_string(1050 + randomNumber(8428));
        const auto digit = [&](std::size_t back) { return name[name.size() - back] >= '0' && name[name.size() - back] <= '9'; };
        if (name.size() < 5 || !digit(1) || !digit(2) || !digit(3))
            name += std::to_string(105 + randomNumber(852));
        for (;;) {
            session->client = static_cast<std::uint16_t>(10000 + randomNumber(55000));
            session->name = name + "_" + std::to_string(session->client);
            if (std::none_of(sessions.begin(), sessions.end(), [&](const auto &item) {
                    return item.second != session && item.second->client == session->client;
                }))
                break;
        }
        session->line = static_cast<std::uint16_t>(std::min(line, 10u));
        session->port = static_cast<std::uint16_t>(tcp);
        session->online = true;
        session->since = Clock::now();
        send(session, 0x0460, number(session->client, 2));
        return true;
    }

    bool addFile(const SessionPtr &session, std::string path, Reader &in, bool shortForm)
    {
        IndexedFile file;
        file.hash = in.bytes(20);
        file.available = in.number(4);
        if (shortForm) { // IronMX before 0.14 sent this for files without media data.
            file.bitrate = 24;
            file.frequency = 16000;
            file.seconds = 600;
        } else {
            file.bitrate = static_cast<std::uint16_t>(in.number(2));
            file.frequency = in.number(4);
            file.seconds = in.number(4);
        }
        if (!in.good || path.empty() || !clean(path))
            return false;
        file.path = path;
        file.lower = lowered(path);
        const auto old = session->files.find(path);
        const auto before = old == session->files.end() ? 0 : old->second.memory();
        if ((old == session->files.end() && session->files.size() >= maxFilesPerGuest) ||
            indexed - before + file.memory() > memoryLimit() / 2) {
            ++count.overBudget;
            return true;
        }
        indexed += file.memory() - before;
        session->files.insert_or_assign(std::move(path), std::move(file));
        session->listing.reset();
        return true;
    }

    template <typename Match>
    void removeFiles(const SessionPtr &session, Match match)
    {
        for (auto it = session->files.begin(); it != session->files.end();)
            if (match(it->first)) {
                indexed -= it->second.memory();
                it = session->files.erase(it);
            } else {
                ++it;
            }
        session->listing.reset();
    }

    // Sends one of the five messages about a file on its way.
    void carry(const SessionPtr &session, char subtype, Address to, const std::string &user, const std::string &path, const std::string &body)
    {
        const auto who = cstring(peerId(to.first, to.second)) + cstring(user);
        if (to.first == self) {
            if (!deliver(subtype, {self, ownUdp}, body))
                undelivered(session, subtype, who, path, std::string("User offline or switched hosts.\0", 32));
            return;
        }
        Deal deal;
        deal.kind = 'M';
        deal.to = to;
        deal.user = user;
        deal.path = path;
        deal.subtype = subtype;
        deal.session = session->serial;
        deal.data = std::string(1, subtype) + body;
        if (!open(std::move(deal)))
            undelivered(session, subtype, who, path, std::string("Request timed out.\0", 19));
    }

    // False means that the message did not have the right form.
    bool handle(const SessionPtr &session, std::uint16_t type, Reader in)
    {
        switch (type) {
        case 0x03e9: return login(session, in);
        case 0x0384: {
            const auto ends = [&](std::string_view end) { return in.rest.size() >= end.size() && in.rest.substr(in.rest.size() - end.size()) == end; };
            if (in.rest.size() < 12 || in.rest.size() > 200 || !clean(in.rest) || (!ends("available") && !ends("available)")))
                return false;
            session->queue = in.rest;
            return true;
        }
        case 0x038d: session->announced = in.text(96); return in.good;
        case 0x038e: {
            const auto old = in.text(61);
            const auto ip = in.address();
            const auto udpPort = static_cast<std::uint16_t>(in.number(2));
            const auto split = old.rfind('_');
            if (!in.good || !in.rest.empty())
                return false;
            if (split != old.npos)
                sendUdp({ip, udpPort}, "HA" + text(makeToken()) + number(static_cast<std::uint32_t>(std::strtoul(old.c_str() + split + 1, nullptr, 10)), 2) +
                                       cstring(session->announced.empty() ? old : session->announced) + cstring(session->name), true);
            return true;
        }
        case 0x0fa1: {
            const auto path = in.text(1024);
            return in.good && (in.rest.size() == 34 || in.rest.size() == 24) && addFile(session, path, in, in.rest.size() == 24);
        }
        case 0x0fa2: {
            const auto path = in.rest.substr(0, in.rest.find('\0'));
            removeFiles(session, [&](const std::string &name) { return name == path; });
            return true;
        }
        case 0x0fa3: {
            const auto folder = in.text(500);
            while (in.good && !in.rest.empty())
                if (const auto name = in.text(500); !addFile(session, folder + "\\" + name, in, false))
                    return false;
            return in.good;
        }
        case 0x0fa4: {
            const auto folder = lowered(std::string(in.rest.substr(0, in.rest.find('\0')))) + "\\";
            removeFiles(session, [&](const std::string &name) { return lowered(name.substr(0, folder.size())) == folder; });
            return true;
        }
        case 0x1771: case 0x1772: ask(session, in.rest, type == 0x1772); return true;
        case 0x1775: {
            const auto id = in.number(4);
            session->asked.erase(std::remove_if(session->asked.begin(), session->asked.end(), [&](const Asked &item) { return item.id == id; }), session->asked.end());
            return in.good;
        }
        case 0x238d: listRooms(session); return true;
        case 0xfde8: return true;
        case 0x144f: {
            in.text(63);
            in.text(96);
            const auto id = std::string(in.bytes(12));
            const auto status = in.text(256);
            const auto found = mail.find(id);
            if (!in.good || found == mail.end() || found->second.session != session->serial)
                return in.good;
            const auto letter = std::move(found->second);
            mail.erase(found);
            if (letter.offer) {
                if (const auto offer = offers.find(*letter.offer); offer != offers.end()) {
                    offer->second.reply = status.empty() ? "SENT" : status;
                    sendUdp(std::get<1>(*letter.offer), "JD" + std::get<2>(*letter.offer) + text(offer->second.second) + cstring(offer->second.reply), true);
                }
            } else if (const auto author = sessions.find(letter.sender); author != sessions.end()) {
                send(author->second, 0x13ed, cstring(peerId(self, ownUdp)) + cstring(letter.user) + cstring(status.substr(0, 63)));
            }
            return true;
        }
        default: break;
        }

        // The rest is about a user, who can be one of ours.
        const bool file = type == 0x1f41 || type == 0x1f4a || type == 0x1f54 || type == 0x1f5e || type == 0x1f68;
        if (!file && type != 0x1389 && type != 0x13ec && type != 0x1b59 && type != 0x1b5a)
            return true; // Unknown messages are ignored.
        const auto id = in.text(63), name = in.text(96);
        const auto to = parsePeerId(id);
        if (!in.good || !to || name.empty())
            return false;
        const bool here = to->first == self;
        const auto who = cstring(peerId(to->first, to->second)) + cstring(name);
        const auto target = here ? user(name) : SessionPtr{};
        const std::string gone("User offline or switched hosts.\0", 32);
        Deal deal;
        deal.to = *to;
        deal.user = name;
        deal.session = session->serial;
        if (type == 0x1389) {
            deal.kind = 'K';
            if (here && target)
                send(session, 0x138a, who + number(target->line, 2) + number(static_cast<std::uint32_t>(secondsSince(target->since)), 4) +
                     number(static_cast<std::uint32_t>(std::min<std::size_t>(fileCount(*target), 65535)), 2) + cstring(target->queue.substr(0, 63)));
            else if (here || !open(std::move(deal)))
                send(session, 0x138b, who + (here ? gone : std::string("Request timed out.\0", 19)));
            return true;
        }
        if (type == 0x13ec) {
            const auto message = in.text(1000);
            if (!in.good)
                return false;
            deal.kind = 'J';
            deal.data = cstring(session->name) + cstring(name) + cstring(message);
            if (here ? !deliverMail(name, {self, ownUdp}, session->name, message, {0, {}, session->serial, {}}) : !open(std::move(deal)))
                send(session, 0x13ed, who + (here ? gone : std::string("Request timed out.\0", 19)));
            return true;
        }
        if (type == 0x1b5a) {
            for (auto it = deals.begin(); it != deals.end();)
                it = it->second.kind == 'L' && it->second.session == session->serial && it->second.user == name && it->second.to == *to ? deals.erase(it) : std::next(it);
            return true;
        }
        if (type == 0x1b59) {
            deal.kind = 'L';
            if (here && target) {
                eachFile(*target, [&](const IndexedFile &file) { send(session, 0x1bbc, who + cstring(file.path) + file.tail(), true); });
                send(session, 0x1bc6, who);
            } else if (here || !open(std::move(deal))) {
                send(session, 0x1bd0, who + (here ? gone : std::string(1, '\0')));
            }
            return true;
        }
        const auto path = in.text(1024);
        if (!in.good)
            return false;
        const auto names = cstring(session->name) + cstring(name) + cstring(path);
        const auto route = address(session->own ? self : session->ip) + number(session->port, 2);
        switch (type) {
        case 0x1f41: {
            const auto option = in.number(1);
            if (!in.good)
                return false;
            carry(session, 1, *to, name, path, number(option != 0, 1) + number(session->line, 1) + names);
            return true;
        }
        case 0x1f4a: carry(session, 2, *to, name, path, route + names); return true;
        case 0x1f68: carry(session, 4, *to, name, path, route + names); return true;
        case 0x1f5e: {
            const auto position = in.number(4);
            if (!in.good)
                return false;
            carry(session, 5, *to, name, path, names + number(position, 4));
            return true;
        }
        default: {
            const auto waiting = in.number(2), code = in.number(2);
            if (!in.good)
                return false;
            carry(session, 3, *to, name, path, names + cstring((code & 255) == 2 ? "Busy (" + std::to_string(waiting) + " in queue)" : "File not shared"));
            return true;
        }
        }
    }
};

bool WpnPrimary::publicLimits() { return publicAllowed() && !TestNetwork::current(); }

bool WpnPrimary::publicAllowed()
{
#ifdef IRONMX_PUBLIC_PRIMARY
    return true;
#else
    return false;
#endif
}

WpnPrimary::WpnPrimary(PrimaryConfig config, std::shared_ptr<DataPort> port)
    : impl(std::make_unique<Impl>(std::move(config), std::move(port)))
{
    if (!publicAllowed() && !TestNetwork::current())
        throw std::runtime_error("This version may only make primary connections in a test network.");
    if (!impl->port)
        throw std::runtime_error("A primary connection needs an open TCP port.");
    impl->start();
}

WpnPrimary::~WpnPrimary()
{
    if (!impl->worker.joinable())
        return;
    impl->port->setSessions({});
    asio::post(impl->io, [p = impl.get()] {
        for (const auto &link : std::vector(p->links))
            p->drop(link);
        for (const auto &[id, session] : std::map(p->sessions))
            p->close(session);
        p->io.stop();
    });
    impl->worker.join();
}

NativeSocket WpnPrimary::attach()
{
    // A pair of connected sockets that works on every system.
    asio::io_context io;
    tcp::acceptor listener(io, {asio::ip::address_v4::loopback(), 0});
    tcp::socket ours(io), theirs(io);
    ours.connect(listener.local_endpoint());
    do {
        theirs = listener.accept(); // Not somebody else who found the port in this moment.
    } while (theirs.remote_endpoint() != ours.local_endpoint());
    const auto native = static_cast<NativeSocket>(theirs.release());
    asio::post(impl->io, [p = impl.get(), native] { p->attached(native); });
    return static_cast<NativeSocket>(ours.release());
}

void WpnPrimary::setLimits(PrimaryLimits limits)
{
    asio::post(impl->io, [p = impl.get(), limits = limits.checked()] {
        p->limits = limits;
        p->out.set(limits.kibPerSecond * 1024.0);
        p->in.set(limits.kibPerSecond * 1024.0);
        while (p->links.size() > limits.links)
            p->drop(p->links.back());
        while (p->guests() > limits.secondaries)
            for (auto it = p->sessions.rbegin(); it != p->sessions.rend(); ++it)
                if (!it->second->own) {
                    p->close(SessionPtr(it->second));
                    break;
                }
    });
}

void WpnPrimary::setRules(std::shared_ptr<const WpnBlocklist> rules)
{
    asio::post(impl->io, [p = impl.get(), rules = std::move(rules)] {
        p->config.rules = rules;
        for (const auto &link : std::vector(p->links))
            if (!p->allowed(link->ip))
                p->drop(link);
        for (const auto &[id, session] : std::map(p->sessions))
            if (!session->own && !p->allowed(session->ip))
                p->close(session);
    });
}

void WpnPrimary::setOutside(std::string address, std::uint16_t udp)
{
    asio::post(impl->io, [p = impl.get(), ip = parseAddress(address), udp] {
        if (udp)
            p->ownUdp = udp;
        if (ip && !p->self && net::publicV4(dotted(ip)))
            p->self = ip;
    });
}

void WpnPrimary::setRoom(std::optional<PrimaryRoom> room, DataPort::Sessions calls)
{
    asio::post(impl->io, [p = impl.get(), room = std::move(room), calls = std::move(calls)] {
        if (publicLimits())
            return;
        p->ownRoom = room;
        p->roomCalls = calls;
    });
}

void WpnPrimary::setLibrary(std::shared_ptr<const ShareIndex> library)
{
    asio::post(impl->io, [p = impl.get(), library = std::move(library)] {
        p->library = library;
        p->libraryFiles = library ? library->totals().winmx : 0;
        p->libraryListing.reset();
    });
}

void WpnPrimary::setGuests(PrimaryGuests guests)
{
    asio::post(impl->io, [p = impl.get(), guests = std::move(guests)] {
        p->guestList = guests;
        for (const auto &[id, session] : std::map(p->sessions))
            if (!session->own && !guests.address(session->ip) && !(session->online && guests.name(session->typed)))
                p->close(session);
    });
}

std::vector<std::string> WpnPrimary::news()
{
    std::lock_guard lock(impl->mutex);
    return std::exchange(impl->events, {});
}

PrimaryStatus WpnPrimary::status() const
{
    std::lock_guard lock(impl->mutex);
    return impl->shown;
}

} // namespace ironmx
