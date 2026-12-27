// WinPy WPNP.py packet layouts adapted by Iron Gate Labs, 2026.
// Copyright (c) 2008, by String
//
// This program is free software; you can redistribute it and/or
// modify it under the terms of the GNU General Public License as
// published by the Free Software Foundation; either version 2 of the
// License, or (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License
// along with this program; if not, write to the Free Software
// Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA 02111-1307
// USA

#include "ironmx/wpn_secondary.h"
#include "ironmx/share_index.h"
#include "ironmx/test_network.h"
#include "ironmx/wpn_identity.h"
#include "ironmx/chat_colours.h"
#include "ironmx/traffic.h"
#include "tcp_stream.h"
#include "winmx_cipher.h"
#include "wpn_cache.h"

#include <asio.hpp>
#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <deque>
#include <mutex>
#include <map>
#include <random>
#include <set>
#include <stdexcept>
#include <thread>

namespace ironmx {
namespace {

using State = SecondaryStats::State;
using Kind = SecondaryEvent::Kind;
using namespace std::chrono_literals;
constexpr std::size_t maxBody = 8192;
constexpr unsigned maxBrowseRows = 100000;

using net::publicV4;

bool loopbackHost(std::string_view host)
{
    std::error_code error;
    const auto address = asio::ip::make_address(host == "localhost" ? std::string_view("127.0.0.1") : host, error);
    return !error && address.is_loopback();
}

bool printable(std::string_view value, std::size_t limit)
{
    return !value.empty() && value.size() <= limit &&
        std::all_of(value.begin(), value.end(), [](unsigned char c) { return c >= 32 && c < 127; });
}

// File names, keywords and messages may hold Windows-1252 characters.
bool legacyPrintable(std::string_view value, std::size_t limit)
{
    return !value.empty() && value.size() <= limit &&
        std::all_of(value.begin(), value.end(), [](unsigned char c) { return c >= 32 && c != 127; });
}

bool validDirectoryPeer(std::string_view id, std::string_view user)
{
    // Remote WinMX names can contain legacy 8-bit characters. Preserve their wire bytes.
    return id.size() == 12 && id.find_first_not_of("0123456789abcdefABCDEF") == id.npos &&
           !user.empty() && user.size() <= 96 &&
           std::none_of(user.begin(), user.end(), [](unsigned char c) { return c < 32 || c == 127; });
}

bool sameAddress(std::string_view a, std::string_view b)
{
    const auto upper = [](char ch) { return ch >= 'a' && ch <= 'f' ? ch - 32 : int(ch); };
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(),
        [&](char x, char y) { return upper(x) == upper(y); });
}


void appendNumber(std::string &bytes, std::uint32_t value, unsigned count)
{
    for (unsigned i = 0; i < count; ++i)
        bytes.push_back(static_cast<char>((value >> (8 * i)) & 255));
}

std::string hex(std::string_view bytes, bool reverse = false)
{
    constexpr std::string_view digits = "0123456789ABCDEF";
    std::string out;
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        const auto value = static_cast<unsigned char>(bytes[reverse ? bytes.size() - 1 - i : i]);
        out += digits[value >> 4];
        out += digits[value & 15];
    }
    return out;
}

struct Reader {
    std::string_view rest;

    std::string_view bytes(std::size_t count)
    {
        if (count > rest.size())
            throw std::invalid_argument("truncated field");
        const auto result = rest.substr(0, count);
        rest.remove_prefix(count);
        return result;
    }

    std::uint32_t number(unsigned count)
    {
        const auto data = bytes(count);
        std::uint32_t value = 0;
        for (unsigned i = 0; i < count; ++i)
            value |= static_cast<std::uint32_t>(static_cast<unsigned char>(data[i])) << (i * 8);
        return value;
    }

    std::string text(std::size_t limit)
    {
        const auto end = rest.find('\0');
        if (end == rest.npos || end > limit)
            throw std::invalid_argument("invalid string field");
        auto value = std::string(bytes(end));
        bytes(1);
        for (auto &c : value)
            if (static_cast<unsigned char>(c) < 32 || c == 127)
                c = ' ';
        return value;
    }

    // Text a person wrote. Colour codes stay, other control bytes become spaces.
    std::string formatted(std::size_t limit)
    {
        const auto end = std::min(rest.find('\0'), rest.size());
        if (end > limit)
            throw std::invalid_argument("invalid string field");
        auto value = cleanChat(bytes(end));
        if (!rest.empty())
            bytes(1);
        return value;
    }

    // The last hit field is sometimes bounded by the frame instead of a NUL.
    std::string textBounded(std::size_t limit)
    {
        if (rest.find('\0') != rest.npos)
            return text(limit);
        if (rest.size() > limit)
            throw std::invalid_argument("invalid string field");
        auto value = std::string(rest);
        rest.remove_prefix(rest.size());
        for (auto &c : value)
            if (static_cast<unsigned char>(c) < 32 || c == 127)
                c = ' ';
        return value;
    }

    // WinMXWorld secondary packet layouts 0x177A and 0x1BBC.
    // Length 0 omits the block. A longer declared block is skipped after the
    // fixed 11-byte audio fields when the type byte matches.
    void audio(SecondaryEvent &event)
    {
        const auto declared = number(1);
        if (!declared)
            return;
        Reader fields{bytes(declared)};
        if (fields.rest.size() < 11 || fields.number(1) != 0x4d)
            return;
        event.bitrate = fields.number(2);
        event.frequency = fields.number(4);
        event.seconds = fields.number(4);
        if (event.bitrate == 24 && event.frequency == 16000 && event.seconds == 600) { // The network's "none".
            event.bitrate = event.frequency = event.seconds = 0;
            return;
        }
        event.metadata = std::to_string(event.bitrate) + " kbps · " + std::to_string(event.frequency) + " Hz · " +
                         std::to_string(event.seconds) + " s";
    }

    void finish()
    {
        if (!rest.empty())
            throw std::invalid_argument("unexpected trailing data");
    }
};

std::optional<WinMxRoomEndpoint> decodeRoom(const std::string &token, const WpnBlocklist *rules)
{
    const auto split = token.rfind('_');
    if (token.size() > 96 || token.find_first_of("\r\n") != token.npos || split == token.npos || split == 0 || token.size() - split != 13)
        return std::nullopt;
    const auto readHex = [](std::string_view text) -> std::optional<unsigned> {
        unsigned value = 0;
        const auto result = std::from_chars(text.data(), text.data() + text.size(), value, 16);
        if (result.ec != std::errc{} || result.ptr != text.data() + text.size())
            return std::nullopt;
        return value;
    };
    const auto ip = readHex(std::string_view(token).substr(split + 1, 8));
    const auto port = readHex(std::string_view(token).substr(split + 9, 4));
    if (!ip || !port || !*port)
        return std::nullopt;
    asio::ip::address_v4::bytes_type bytes{};
    for (unsigned i = 0; i < 4; ++i)
        bytes[i] = static_cast<unsigned char>(*ip >> (8 * i));
    const auto host = asio::ip::address_v4(bytes).to_string();
    if (rules ? ((!rules->size() && !TestNetwork::current()) || *port < 1024 || !publicV4(host) || rules->contains(host)) :
                host != "127.0.0.1")
        return std::nullopt;
    return WinMxRoomEndpoint{{host, static_cast<std::uint16_t>(*port),
                              EncryptionPolicy::AllowUnencrypted}, token, WinMxChatGeneration::V353};
}

} // namespace

bool publicWpnDataRoute(const Endpoint &endpoint)
{
    return endpoint.encryption == EncryptionPolicy::AllowUnencrypted &&
           endpoint.port >= 1024 && publicV4(endpoint.host);
}

std::optional<WinMxRoomEndpoint> communityRoom(const std::string &token,
    std::shared_ptr<const WpnBlocklist> rules, std::string nickname)
{
    if (!rules || nickname.empty())
        return std::nullopt;
    auto room = decodeRoom(token, rules.get());
    if (room) {
        room->communityRules = std::move(rules);
        room->assignedName = std::move(nickname);
    }
    return room;
}

struct WpnSecondary::Impl {
    struct Session {
        Session(asio::io_context &io, SecondaryConfig profile)
            : wire(net::makeTcpStream(io)), deadline(io), frameDeadline(io), statusTimer(io), config(std::move(profile)) {}
        std::shared_ptr<net::TcpStream> wire;
        asio::steady_timer deadline, frameDeadline, statusTimer;
        SecondaryConfig config;
        winmx_cipher::Keys keys{};
        winmx_cipher::Block block{};
        std::array<char, 12 + 10 * 12> cachePayload{}; // More records would not be used.
        std::string cachePhase;
        std::string phase = "TCP connect";
        std::array<char, 4> header{};
        char greeting = 0;
        std::string payload;
        std::string destination;
        std::deque<std::string> output;
        std::set<std::uint32_t> searches;
        std::deque<std::string> recentMessages;
        std::map<std::string, std::string> shares; // As announced.
        std::shared_ptr<const ShareIndex> library;
        std::deque<std::pair<std::uint16_t, std::string>> publishing;
        std::chrono::steady_clock::time_point resultsSince{};
        unsigned searchResults = 0, malformedFrames = 0;
        bool online = false;
        std::chrono::steady_clock::time_point lastStatus{};
        bool statusChanged = false, statusWaiting = false;
        bool roomsRequested = false;
        std::string browseId, browseUser;
        unsigned browseRows = 0;
    };

    asio::io_context io;
    asio::executor_work_guard<asio::io_context::executor_type> keep{asio::make_work_guard(io)};
    std::shared_ptr<Session> active;
    asio::steady_timer retry{io};
    asio::ip::tcp::resolver resolver{io};
    unsigned attemptsLeft = 0;
    std::size_t nextCache = 0;
    std::deque<Endpoint> candidates;
    WpnBlocklist blocklist;
    std::string activeHost;
    std::set<std::pair<std::string, std::uint16_t>> tried;
    mutable std::mutex mutex;
    SecondaryStats status;
    std::optional<SecondaryConfig> last;
    std::deque<SecondaryEvent> events;
    bool overflow = false;
    std::uint64_t generation = 0;
    std::atomic<unsigned> pending{0};
    std::atomic<unsigned> starting{0}; // Connections asked for that the worker has not begun yet.
    std::atomic<unsigned> freeSlots{0}, allSlots{0};
    std::thread worker{[this] { io.run(); }};

    ~Impl() { io.stop(); worker.join(); }

    bool post(std::function<void()> operation)
    {
        if (pending.fetch_add(1) >= 128) {
            --pending;
            return false;
        }
        asio::post(io, [this, operation = std::move(operation)] {
            --pending;
            operation();
        });
        return true;
    }

    // Until it has begun, the state is that of the last connection, which nobody should see.
    bool begin(std::function<void()> operation)
    {
        ++starting;
        if (post([this, operation = std::move(operation)] { operation(); --starting; }))
            return true;
        --starting;
        return false;
    }

    void update(State state, std::string diagnostic, bool pendingRetry = false)
    {
        std::lock_guard lock(mutex);
        status.state = state;
        status.retryScheduled = pendingRetry;
        if (state == State::Offline) {
            status.assignedName.clear();
            status.peer.clear();
        }
        status.diagnostic = std::move(diagnostic);
    }

    void emit(SecondaryEvent event)
    {
        std::lock_guard lock(mutex);
        if (events.size() == 65536) { // A long file list can arrive at once.
            events.pop_front();
            overflow = true;
        }
        events.push_back(std::move(event));
    }

    void stop(std::string reason, bool pendingRetry = false)
    {
        retry.cancel();
        resolver.cancel();
        if (auto session = std::exchange(active, {})) {
            session->deadline.cancel();
            session->frameDeadline.cancel();
            session->statusTimer.cancel();
            session->wire->close();
        }
        update(State::Offline, std::move(reason), pendingRetry);
    }

    void recover(const std::shared_ptr<Session> &session, std::string reason)
    {
        const auto config = session->config;
        if (!session->destination.empty())
            reason += " [" + session->destination + "]";
        const bool fallback = (!session->online || config.community) && !config.caches.empty() &&
                              (!candidates.empty() || nextCache < config.caches.size());
        if (fallback)
            reason += " - trying next cache or peer";
        stop(std::move(reason), fallback || attemptsLeft);
        if (fallback) {
            retry.expires_after(config.offerLimit ? 5000ms : config.inspectCache ? 3000ms : 250ms);
            retry.async_wait([this, config](std::error_code error) {
                if (!error)
                    nextBootstrap(config);
            });
            return;
        }
        if (!attemptsLeft)
            return;
        const auto delay = 1u << (config.reconnectAttempts - attemptsLeft);
        --attemptsLeft;
        {
            std::lock_guard lock(mutex);
            status.retryScheduled = true;
            status.diagnostic += " - retry in " + std::to_string(delay) + " s";
        }
        retry.expires_after(std::chrono::seconds(delay));
        retry.async_wait([this, config](std::error_code error) {
            if (!error)
                start(config, false);
        });
    }

    bool failed(const std::shared_ptr<Session> &session, const std::error_code &error)
    {
        if (active != session)
            return true;
        if (error)
            recover(session, "WPN " + (session->cachePhase.empty() ? session->phase : session->cachePhase) + ": " + error.message());
        return static_cast<bool>(error);
    }

    void received(std::size_t n, bool frame = false)
    {
        std::lock_guard lock(mutex);
        status.receivedBytes += n;
        countTraffic(Traffic::WinMxNetworkIn, n);
        status.receivedFrames += frame;
    }

    void sent(std::size_t n, bool frame = false)
    {
        std::lock_guard lock(mutex);
        status.sentBytes += n;
        countTraffic(Traffic::WinMxNetworkOut, n);
        status.sentFrames += frame;
    }

    void discoverCommunity(SecondaryConfig config, WpnBlocklist rules)
    {
        stop({});
        blocklist = std::move(rules);
        if (const auto *network = TestNetwork::current()) {
            for (const auto &host : network->caches)
                config.caches.push_back({host, 7950, EncryptionPolicy::AllowUnencrypted});
            if (config.caches.empty())
                stop("The test network has no peer cache");
            else
                start(std::move(config));
            return;
        }
        auto s = std::make_shared<Session>(io, std::move(config));
        active = s;
        update(State::Dialing, "Resolving caches.winmxworld.net");
        s->deadline.expires_after(8s);
        s->deadline.async_wait([this, s](std::error_code error) {
            if (!error && active == s)
                stop("Community cache DNS timed out");
        });
        using tcp = asio::ip::tcp;
        resolver.async_resolve(tcp::v4(), "caches.winmxworld.net", "7950",
            [this, s](std::error_code error, tcp::resolver::results_type answers) {
                if (active != s)
                    return;
                if (error) {
                    stop("Community cache DNS failed: " + error.message());
                    return;
                }
                std::set<std::string> unique;
                for (const auto &answer : answers) {
                    auto host = answer.endpoint().address().to_string();
                    if (publicV4(host) && !blocklist.contains(host) && unique.insert(host).second)
                        s->config.caches.push_back({host, 7950, EncryptionPolicy::AllowUnencrypted});
                    if (s->config.caches.size() == 3)
                        break;
                }
                if (s->config.caches.empty())
                    stop("No unblocked public community cache addresses");
                else
                    start(std::move(s->config));
            });
    }

    void start(SecondaryConfig config, bool resetAttempts = true)
    {
        stop({});
        if (resetAttempts)
            attemptsLeft = config.reconnectAttempts;
        nextCache = 0;
        candidates.clear();
        tried.clear();
        {
            std::lock_guard lock(mutex);
            last = config;
        }
        if (config.caches.empty()) {
            const auto endpoint = config.endpoint;
            startPeer(std::move(config), endpoint);
        } else {
            nextBootstrap(config);
        }
    }

    void dial(const std::shared_ptr<Session> &s, const Endpoint &endpoint, std::function<void(std::error_code)> completion)
    {
        s->destination = endpoint.host + ":" + std::to_string(endpoint.port);
        if (blocklist.contains(endpoint.host)) {
            recover(s, "WPN destination blocked by the local IPv4 list: " + endpoint.host);
            return;
        }
        activeHost = endpoint.host;
        if (s->config.qualificationPeer || s->config.inspectCache)
            s->wire->dialNumeric(asio::ip::make_address_v4(endpoint.host), endpoint.port, std::move(completion));
        else
            s->wire->dial(endpoint.host, endpoint.port, true, std::move(completion));
    }

    void nextBootstrap(const SecondaryConfig &config)
    {
        if (!candidates.empty()) {
            auto endpoint = std::move(candidates.front());
            candidates.pop_front();
            auto selected = config;
            if (selected.offerLimit) {
                selected.inspectCache = false;
                selected.qualificationPeer = endpoint;
            }
            startPeer(std::move(selected), std::move(endpoint));
            return;
        }
        const auto endpoint = config.caches[nextCache++];
        auto s = std::make_shared<Session>(io, config);
        active = s;
        {
            std::lock_guard lock(mutex);
            status = {};
        }
        update(State::Dialing, "Discovering peers from cache " + endpoint.host + ":" + std::to_string(endpoint.port));
        s->cachePhase = "TCP connect";
        s->deadline.expires_after(4s);
        s->deadline.async_wait([this, s](std::error_code error) {
            if (!error && active == s)
                recover(s, "WPN cache timed out during " + s->cachePhase);
        });
        dial(s, endpoint, [this, s](std::error_code error) {
            if (failed(s, error))
                return;
            cacheRead(s, "greeting", &s->greeting, 1, [this, s] {
                if (s->greeting != 0x38) {
                    recover(s, "Invalid WPN cache greeting");
                    return;
                }
                update(State::Handshake, "Reading WPN cache key and fixed node list");
                readCache(s);
            });
        });
    }

    void cacheRead(const std::shared_ptr<Session> &s, const char *phase, char *buffer,
                   std::size_t size, std::function<void()> complete)
    {
        s->cachePhase = phase;
        s->wire->read(buffer, size, true,
            [this, s, size, complete = std::move(complete)](std::error_code error, std::size_t count) {
                if (active != s)
                    return;
                if (error || count != size) {
                    recover(s, "WPN cache " + s->cachePhase + ": received " + std::to_string(count) +
                               "/" + std::to_string(size) + " bytes" + (error ? " - " + error.message() : ""));
                    return;
                }
                complete();
            });
    }

    // Most caches send ten records. Shorter lists end with the connection.
    void readList(const std::shared_ptr<Session> &s, std::size_t have, std::function<void(std::size_t)> complete)
    {
        s->wire->read(s->cachePayload.data() + have, s->cachePayload.size() - have, false,
            [this, s, have, complete = std::move(complete)](std::error_code error, std::size_t count) {
                if (active != s)
                    return;
                const auto size = have + count;
                if (size == s->cachePayload.size() || (error == asio::error::eof && size >= 24))
                    complete(size);
                else if (error)
                    recover(s, "WPN cache node list: received " + std::to_string(size) + " bytes - " + error.message());
                else
                    readList(s, size, complete);
            });
    }

    void readCache(const std::shared_ptr<Session> &s)
    {
        cacheRead(s, "key block", reinterpret_cast<char *>(s->block.data()), s->block.size(),
            [this, s] {
                if (!winmx_cipher::isBlock(s->block, winmx_cipher::Role::Cache)) {
                    recover(s, "Invalid WPN cache key");
                    return;
                }
                // WinPy's cache client reads the server block and list without writing.
                s->cachePhase = "node list";
                readList(s, 0, [this, s](std::size_t size) {
                        auto offered = decodeWpnCache({s->cachePayload.data(), size});
                        const auto count = offered.size();
                        const auto &approved = s->config.qualificationPeer;
                        unsigned blocked = 0;
                        std::vector<Endpoint> inspected;
                        for (auto &endpoint : offered) {
                            if (blocklist.contains(endpoint.host)) {
                                ++blocked;
                                continue;
                            }
                            if (s->config.inspectCache) {
                                if (publicV4(endpoint.host))
                                    inspected.push_back(std::move(endpoint));
                                continue;
                            }
                            if (approved ? endpoint.host != approved->host || endpoint.port != approved->port :
                                           !loopbackHost(endpoint.host))
                                continue;
                            if (candidates.size() < 3 && tried.emplace(endpoint.host, endpoint.port).second)
                                candidates.push_back(std::move(endpoint));
                        }
                        const auto eligible = s->config.inspectCache ? inspected.size() : candidates.size();
                        const auto summary = "Cache " + s->destination + " offered " + std::to_string(count) +
                            " unique endpoints with secondary slots, " + std::to_string(blocked) + " blocked, " +
                            std::to_string(eligible) + " eligible";
                        {
                            std::lock_guard lock(mutex);
                            status.cacheSummary = summary;
                        }
                        if (s->config.inspectCache) {
                            if (s->config.offerLimit) {
                                if (!blocklist.size() && !TestNetwork::current()) {
                                    stop("Missing community blocklist");
                                    return;
                                }
                                std::set<std::string> hosts;
                                for (const auto &e : inspected) {
                                    if (e.host != activeHost && e.port >= 1024 && hosts.insert(e.host).second)
                                        candidates.push_back(e);
                                    if (candidates.size() == s->config.offerLimit)
                                        break;
                                }
                                if (candidates.empty()) {
                                    recover(s, "No permitted primary");
                                    return;
                                }
                                // Once a cache supplies offers, never replenish the attempt budget.
                                nextCache = s->config.caches.size();
                                stop({});
                                nextBootstrap(s->config);
                                return;
                            }
                            if (inspected.empty() && nextCache < s->config.caches.size()) {
                                recover(s, summary);
                                return;
                            }
                            stop({});
                            std::lock_guard lock(mutex);
                            status.cacheInspection = std::move(inspected);
                            status.diagnostic = "WPN cache inspection complete";
                        } else if (candidates.empty()) {
                            recover(s, "WPN cache returned no eligible approved secondary slots");
                        } else {
                            stop({});
                            nextBootstrap(s->config);
                        }
                    });
            });
    }

    void startPeer(SecondaryConfig config, Endpoint endpoint, std::shared_ptr<net::TcpStream> ready = {})
    {
        {
            std::lock_guard lock(mutex);
            ++generation;
            const auto peer = endpoint.host + ":" + std::to_string(endpoint.port);
            auto summary = config.caches.empty() ? std::string{} : std::move(status.cacheSummary);
            status = {State::Dialing, "Connecting to " + peer, {}, 0, 0, 0, 0,
                      generation, config.incomingPort, false, peer, std::move(summary)};
            status.community = config.community;
            status.primary = endpoint;
            status.lineType = config.lineType;
            events.clear();
            overflow = false;
        }
        auto s = std::make_shared<Session>(io, std::move(config));
        active = s;
        s->deadline.expires_after(8s);
        s->deadline.async_wait([this, s](std::error_code error) {
            if (!error && active == s)
                recover(s, "WPN " + s->phase + " timed out");
        });
        if (ready) {
            s->wire = std::move(ready);
            activeHost = endpoint.host;
            greet(s);
            return;
        }
        dial(s, endpoint, [this, s](std::error_code error) {
            if (active != s)
                return;
            if (error) {
                recover(s, "WPN primary TCP connect: " + error.message());
                return;
            }
            greet(s);
        });
    }

    void greet(const std::shared_ptr<Session> &s)
    {
        s->phase = "primary greeting";
        update(State::Handshake, "Waiting for WPN greeting");
        s->wire->read(&s->greeting, 1, true, [this, s](std::error_code result, std::size_t n) {
            if (failed(s, result))
                return;
            received(n);
            if (s->greeting != 0x31)
                recover(s, "Unexpected WPN secondary greeting");
            else
                keyExchange(s);
        });
    }

    void keyExchange(const std::shared_ptr<Session> &s)
    {
        try {
            std::random_device random;
            for (auto &byte : s->block)
                byte = static_cast<unsigned char>(random());
        } catch (const std::exception &) {
            stop("Could not seed the WPN handshake");
            return;
        }

        s->phase = "secondary key exchange";
        winmx_cipher::makeBlock(s->block, winmx_cipher::Role::SecondaryClient);
        s->wire->write(std::string(reinterpret_cast<char *>(s->block.data()), s->block.size()),
            [this, s](std::error_code error, std::size_t n) {
                if (failed(s, error))
                    return;
                sent(n);
                s->wire->read(reinterpret_cast<char *>(s->block.data()), s->block.size(), true,
                    [this, s](std::error_code result, std::size_t count) {
                        if (failed(s, result))
                            return;
                        received(count);
                        if (winmx_cipher::isBlock(s->block, winmx_cipher::Role::Cache)) {
                            recover(s, "This primary user has no free place");
                            return;
                        }
                        if (!winmx_cipher::isBlock(s->block, winmx_cipher::Role::SecondaryServer)) {
                            recover(s, "Invalid or unsupported WPN secondary server key");
                            return;
                        }
                        const auto server = winmx_cipher::secondaryServerKeys(s->block);
                        s->keys = {server.receive, server.transmit};
                        s->phase = "login acknowledgement";
                        update(State::LoggingIn, "Waiting for secondary login acknowledgement");
                        auto login = s->config.nickname + '\0';
                        appendNumber(login, s->config.lineType, 2);
                        appendNumber(login, s->config.incomingPort, 2);
                        send(s, 0x03e9, login);
                        readHeader(s);
                    });
            });
    }

    void send(const std::shared_ptr<Session> &s, std::uint16_t type, std::string_view payload)
    {
        if (s->output.size() >= 1088) {
            stop("WPN output queue full");
            return;
        }
        auto frame = *encodeFrame(LegacyWire::Wpn, type, payload);
        winmx_cipher::encrypt(frame.data(), frame.size(), s->keys.transmit);
        s->output.push_back(std::move(frame));
        if (s->output.size() == 1)
            write(s);
    }

    void write(const std::shared_ptr<Session> &s)
    {
        s->wire->write(s->output.front(), [this, s](std::error_code error, std::size_t n) {
            if (failed(s, error))
                return;
            sent(n, true);
            s->output.pop_front();
            if (!s->output.empty()) {
                write(s);
                return;
            }
            publishSome(s);
            if (active == s && s->output.empty() && s->online)
                s->phase = "online session";
        });
    }

    static bool offers(const std::shared_ptr<Session> &s, const std::string &path)
    {
        if (s->shares.count(path))
            return true;
        const auto file = s->library ? s->library->find(path) : std::nullopt;
        return file && file->size && file->size <= wpnSizeLimit;
    }

    // Sends only what is different from the last time.
    void announce(const std::shared_ptr<Session> &s, const std::vector<WpnShareRecord> &files)
    {
        std::map<std::string, std::string> next;
        for (const auto &file : files)
            next.emplace(file.wireName, file.legacyHash);
        unsigned removed = 0, added = 0;
        for (const auto &[name, hash] : s->shares) {
            auto found = next.find(name);
            if (found == next.end() || found->second != hash) {
                s->publishing.emplace_back(0x0fa2, name + '\0');
                ++removed;
            }
        }
        for (const auto &file : files) {
            auto found = s->shares.find(file.wireName);
            if (found != s->shares.end() && found->second == file.legacyHash)
                continue;
            auto payload = file.wireName + '\0';
            for (std::size_t i = 0; i < file.legacyHash.size(); i += 2) {
                unsigned byte = 0;
                const auto *start = file.legacyHash.data() + i;
                std::from_chars(start, start + 2, byte, 16);
                payload.push_back(static_cast<char>(byte));
            }
            appendNumber(payload, file.size, 4);
            // Primary users ignore a record without these. The network's values for files that have
            // no media data are 24, 16000 and 600.
            const bool media = file.media.bitrate;
            appendNumber(payload, media ? std::min(file.media.bitrate, 65535u) : 24, 2);
            appendNumber(payload, media ? file.media.frequency : 16000, 4);
            appendNumber(payload, media ? file.media.seconds : 600, 4);
            s->publishing.emplace_back(0x0fa1, std::move(payload));
            ++added;
        }
        s->shares = std::move(next);
        publishSome(s);
        SecondaryEvent event{Kind::Notice};
        event.text = std::to_string(added) + " WPN share records sent, " + std::to_string(removed) + " withdrawn";
        emit(std::move(event));
    }

    // Share records go out in small bursts so requests are never stuck behind them.
    void publishSome(const std::shared_ptr<Session> &s)
    {
        for (unsigned i = 0; i < 16 && active == s && !s->publishing.empty() && s->output.size() < 64; ++i) {
            const auto record = std::move(s->publishing.front());
            s->publishing.pop_front();
            send(s, record.first, record.second);
        }
    }

    void readHeader(const std::shared_ptr<Session> &s)
    {
        s->wire->read(s->header.data(), 1, true, [this, s](std::error_code error, std::size_t n) {
            if (failed(s, error))
                return;
            received(n);
            s->frameDeadline.expires_after(8s);
            s->frameDeadline.async_wait([this, s](std::error_code timeout) {
                if (!timeout && active == s)
                    recover(s, "Incomplete WPN frame timed out");
            });
            s->wire->read(s->header.data() + 1, s->header.size() - 1, true,
                [this, s](std::error_code result, std::size_t count) {
                    if (failed(s, result))
                        return;
                    received(count);
                    readBody(s);
                });
        });
    }

    void readBody(const std::shared_ptr<Session> &s)
    {
        winmx_cipher::decrypt(s->header.data(), s->header.size(), s->keys.receive);
        const auto header = decodeHeader(LegacyWire::Wpn, s->header);
        if (!header || header->length > maxBody) {
            stop("WPN frame exceeds the payload limit");
            return;
        }

        s->payload.resize(header->length);
        auto finish = [this, s, type = header->type](std::error_code error, std::size_t n) {
            if (failed(s, error))
                return;
            s->frameDeadline.cancel();
            received(n, true);
            winmx_cipher::decrypt(s->payload.data(), s->payload.size(), s->keys.receive);
            try {
                packet(s, type, Reader{s->payload});
            } catch (const std::invalid_argument &error) {
                if (!s->online) {
                    recover(s, "Malformed WPN login acknowledgement");
                } else {
                    // A framed payload that does not match one layout is discarded.
                    // The next frame is still aligned, so this must not close the session.
                    ++s->malformedFrames;
                    if (s->malformedFrames <= 3 || s->malformedFrames % 50 == 0) {
                        SecondaryEvent event{Kind::Notice};
                        event.text = "Discarded malformed WPN frame " + std::to_string(type) + ": " +
                                     error.what() + " (session kept, discarded " +
                                     std::to_string(s->malformedFrames) + ")";
                        emit(std::move(event));
                    }
                }
            }
            if (active == s)
                readHeader(s);
        };
        if (s->payload.empty())
            finish({}, 0);
        else
            s->wire->read(s->payload.data(), s->payload.size(), true, std::move(finish));
    }

    void endBrowse(const std::shared_ptr<Session> &s)
    {
        if (!s->browseId.empty()) {
            send(s, 0x1b5a, "WinMX " + s->browseId + '\0' + s->browseUser + '\0');
            s->browseId.clear();
        }
    }

    void packet(const std::shared_ptr<Session> &s, std::uint16_t type, Reader data)
    {
        // Alternate nodes are deliberately ignored, including during login.
        if (s->config.qualificationPeer) {
            std::lock_guard lock(mutex);
            if (status.receivedFrames <= 16)
                status.frameTypes.push_back(type);
        }
        if (type == 0x03a1) {
            // WinPy WPNP.ReceiveData refreshes status on these frames after 60 s.
            if (s->online && (s->config.community || s->statusChanged))
                refreshStatus(s, s->statusChanged ? 10s : 60s);
            return;
        }
        if (!s->online) {
            if (type != 0x0460) {
                recover(s, "Unexpected WPN login reply " + std::to_string(type));
                return;
            }
            const auto id = std::to_string(data.number(2));
            data.finish();
            const auto name = s->config.nickname + "_" + std::string(5 - id.size(), '0') + id;
            s->online = true;
            s->lastStatus = std::chrono::steady_clock::now();
            s->phase = "initialization";
            s->deadline.cancel();
            send(s, 0x0384, slotStatus());
            send(s, 0x038d, name + '\0');
            std::lock_guard lock(mutex);
            status.assignedName = name;
            status.state = State::Online;
            status.diagnostic = "WPN secondary logged in (legacy cipher)";
            return;
        }
        if (s->config.qualificationPeer) {
            if (!s->config.community)
                return;
            // Ignore upload requests until a library has been explicitly published.
            switch (type) {
            case 0x1fb8:
            case 0x1fae: case 0x1fd6:
                if (s->shares.empty() && !s->library) return;
                break;
            case 0x1fc2: case 0x1fcc: case 0x1fa4:
            case 0x177a: case 0x138a: case 0x138b: case 0x13f6: case 0x13ed: break;
            case 0x238e:
                if (!s->roomsRequested) return;
                break;
            case 0x1bbc: case 0x1bc6: case 0x1bd0:
                if (s->browseId.empty()) return;
                break;
            default: return;
            }
        }
        switch (type) {
        case 0x177a: {
            SecondaryEvent hit{Kind::SearchHit};
            hit.searchId = data.number(4);
            if (!s->searches.count(hit.searchId))
                return;
            const auto now = std::chrono::steady_clock::now();
            if (now - s->resultsSince >= 1s) {
                s->resultsSince = now;
                s->searchResults = 0;
            }
            if (s->searchResults >= 2048) // A popular search is answered by hundreds at once.
                return;
            ++s->searchResults;
            const auto ip = data.bytes(4);
            std::uint32_t address = 0;
            for (unsigned char byte : ip)
                address = (address << 8) | byte;
            if (blocklist.contains(address))
                return;
            hit.peerId = hex(ip, true);
            hit.peerId += hex(data.bytes(2), true);
            data.bytes(5);
            hit.path = data.text(2048);
            hit.legacyHash = hex(data.bytes(20));
            hit.size = data.number(4);
            data.audio(hit);
            const auto line = data.number(1);
            hit.lineType = static_cast<int>(line);
            hit.metadata += (hit.metadata.empty() ? "" : " · ") + std::string("Line ") + std::to_string(line);
            std::uint32_t ping = 0;
            for (unsigned char byte : data.bytes(4))
                ping = (ping << 8) | byte;
            if (blocklist.contains(ping))
                return;
            hit.user = data.text(96);
            hit.text = data.textBounded(512);
            emit(std::move(hit));
            break;
        }
        case 0x1bbc: {
            SecondaryEvent row{Kind::BrowseEntry};
            row.peerId = data.text(96);
            row.user = data.text(96);
            if (row.peerId.rfind("WinMX ", 0) == 0)
                row.peerId.erase(0, 6);
            if (s->config.community) {
                if (++s->browseRows > maxBrowseRows) {
                    endBrowse(s);
                    SecondaryEvent notice{Kind::Notice};
                    notice.text = "Browse stopped at " + std::to_string(maxBrowseRows) + " files";
                    emit(std::move(notice));
                    return;
                }
                if (!sameAddress(row.peerId, s->browseId) || row.user != s->browseUser) {
                    std::lock_guard lock(mutex);
                    if (!sameAddress(row.peerId, s->browseId))
                        ++status.otherAddress;
                    if (row.user != s->browseUser)
                        ++status.otherName;
                    return;
                }
            }
            row.path = data.text(2048);
            row.legacyHash = hex(data.bytes(20));
            if (!data.rest.empty()) {
                row.size = data.number(4);
                if (!data.rest.empty())
                    data.audio(row);
            }
            data.finish();
            emit(std::move(row));
            break;
        }
        case 0x1bc6:
        case 0x1bd0: {
            if (s->config.community && type == 0x1bc6)
                endBrowse(s);
            s->browseId.clear();
            SecondaryEvent event{type == 0x1bc6 ? Kind::BrowseEnd : Kind::BrowseError};
            emit(std::move(event));
            break;
        }
        case 0x13f6:
        case 0x13ed: {
            const bool incoming = type == 0x13f6;
            const auto messageId = incoming ? std::string(data.bytes(12)) : std::string{};
            const auto address = data.text(18);
            if (address.rfind("WinMX ", 0) != 0)
                throw std::invalid_argument("invalid PM routing prefix");
            SecondaryEvent message{incoming ? Kind::PrivateMessage : Kind::PrivateReceipt};
            message.peerId = address.substr(6);
            message.user = data.text(96);
            message.text = data.formatted(incoming ? 1000 : 512);
            data.finish();
            if (!validDirectoryPeer(message.peerId, message.user) || message.text.empty())
                throw std::invalid_argument("invalid PM routing identity or text");
            if (s->config.community && blockedPeer(message.peerId))
                return;
            if (incoming) {
                // Preserve the 12-byte binary token for the receipt. It need not be printable.
                send(s, 0x144f, address + '\0' + message.user + '\0' + messageId + std::string("SENT\0", 5));
                if (active != s)
                    return;
                const auto key = address + '\0' + message.user + '\0' + messageId;
                if (std::find(s->recentMessages.begin(), s->recentMessages.end(), key) != s->recentMessages.end())
                    return;
                if (s->recentMessages.size() == 256)
                    s->recentMessages.pop_front();
                s->recentMessages.push_back(key);
            }
            emit(std::move(message));
            break;
        }
        case 0x138a:
        case 0x138b: {
            SecondaryEvent info{type == 0x138a ? Kind::Whois : Kind::WhoisFailed};
            info.peerId = data.text(32);
            if (info.peerId.rfind("WinMX ", 0) == 0)
                info.peerId.erase(0, 6);
            info.user = data.text(96);
            if (type == 0x138a) {
                const auto line = data.number(2);
                const auto seconds = data.number(4);
                const auto files = data.number(2);
                info.lineType = static_cast<int>(line);
                info.seconds = seconds;
                info.users = files;
                info.metadata = data.text(512);
                info.text = "Line " + std::to_string(line) + ", online " + std::to_string(seconds) +
                            " s, " + std::to_string(files) + " files. " + info.metadata;
                data.finish();
            } else {
                info.text = "Whois unavailable";
            }
            emit(std::move(info));
            break;
        }
        case 0x1fc2:
        case 0x1fd6: {
            SecondaryEvent transfer{type == 0x1fc2 ? Kind::DownloadReady : Kind::UploadReady};
            transfer.localUser = data.text(96);
            transfer.peerId = data.text(32);
            if (transfer.peerId.rfind("WinMX ", 0) == 0)
                transfer.peerId.erase(0, 6);
            transfer.user = data.text(96);
            transfer.path = data.text(2048);
            const auto address = data.number(4);
            const auto port = data.number(2);
            data.finish();
            if (s->config.community) {
                if (!validDirectoryPeer(transfer.peerId, transfer.user) || blockedPeer(transfer.peerId))
                    return;
                asio::ip::address_v4::bytes_type bytes{};
                for (unsigned i = 0; i < 4; ++i)
                    bytes[i] = static_cast<unsigned char>(address >> (8 * i));
                Endpoint route{asio::ip::address_v4(bytes).to_string(),
                               static_cast<std::uint16_t>(port), EncryptionPolicy::AllowUnencrypted};
                // The receiver still has to match this with a transfer it asked for.
                const bool usable = publicWpnDataRoute(route) && (blocklist.size() || TestNetwork::current()) && !blocklist.contains(route.host);
                if (type == 0x1fd6) {
                    if (!usable || !offers(s, transfer.path))
                        return;
                    transfer.dataEndpoint = route;
                } else if (!port) {
                    transfer.incomingRequested = true;
                } else if (usable) {
                    transfer.dataEndpoint = route;
                } else {
                    transfer.kind = Kind::DownloadFailed;
                    transfer.text = "Blocked or unusable address";
                }
                emit(std::move(transfer));
                break;
            }
            if (address == 0x0100007f && port && !blocklist.contains("127.0.0.1"))
                transfer.dataEndpoint = Endpoint{"127.0.0.1", static_cast<std::uint16_t>(port),
                                                 EncryptionPolicy::AllowUnencrypted};
            transfer.incomingRequested = type == 0x1fc2 && !port && !blocklist.contains("127.0.0.1");
            transfer.text = transfer.dataEndpoint ? "Loopback data endpoint" :
                            !port ? "Peer requires incoming data" : "Nonlocal data endpoint rejected";
            emit(std::move(transfer));
            break;
        }
        case 0x1fcc:
        case 0x1fa4:
        case 0x1fae:
        case 0x1fb8: {
            SecondaryEvent transfer{type == 0x1fcc ? Kind::DownloadQueued :
                         type == 0x1fa4 ? Kind::DownloadFailed :
                         type == 0x1fae ? Kind::UploadFailed : Kind::UploadRequested};
            transfer.peerId = data.text(32);
            if (transfer.peerId.rfind("WinMX ", 0) == 0)
                transfer.peerId.erase(0, 6);
            transfer.user = data.text(96);
            transfer.path = data.text(2048);
            if (s->config.community && (!validDirectoryPeer(transfer.peerId, transfer.user) ||
                blockedPeer(transfer.peerId) || (type == 0x1fb8 && !offers(s, transfer.path))))
                return;
            if (type == 0x1fcc) {
                transfer.queuePosition = static_cast<std::uint16_t>(data.number(2));
                transfer.text = "Peer queue position " + std::to_string(*transfer.queuePosition);
                data.bytes(2);
            } else if (type == 0x1fa4) {
                transfer.text = data.text(512);
            } else if (type == 0x1fae) {
                transfer.text = "Primary reported upload failure";
            } else {
                transfer.lineType = static_cast<int>(data.number(2));
                transfer.enterQueue = data.number(1) != 0;
                transfer.text = "Upload requested";
            }
            data.finish();
            emit(std::move(transfer));
            break;
        }
        case 0x238e: {
            SecondaryEvent room{Kind::Room};
            room.users = data.number(4);
            room.capacity = data.number(4);
            room.path = data.text(96);
            room.text = data.formatted(1500);
            if (!s->config.community && !blocklist.contains("127.0.0.1"))
                room.localRoom = decodeRoom(room.path, nullptr);
            emit(std::move(room));
            break;
        }
        default:
            break;
        }
    }

    void refreshStatus(const std::shared_ptr<Session> &s, std::chrono::seconds interval)
    {
        const auto now = std::chrono::steady_clock::now();
        if (now - s->lastStatus <= interval) {
            if (s->statusChanged && !std::exchange(s->statusWaiting, true)) { // Tell the change when it is due.
                s->statusTimer.expires_at(s->lastStatus + interval + 10ms);
                s->statusTimer.async_wait([this, s, interval](const asio::error_code &error) {
                    s->statusWaiting = false;
                    if (!error && active == s && s->online && s->statusChanged)
                        refreshStatus(s, interval);
                });
            }
            return;
        }
        send(s, 0x0384, slotStatus());
        s->lastStatus = now;
        s->statusChanged = false;
        std::lock_guard lock(mutex);
        ++status.refreshes;
    }

    // Real upload slots, in the form other clients show under Status / Server.
    std::string slotStatus() const
    {
        const auto open = freeSlots.load(), all = allSlots.load();
        return std::to_string(9000 + std::min(open, 999u)) + " (" + std::to_string(open) + " of " +
               std::to_string(all) + " available)";
    }

    bool blockedPeer(std::string_view id) const
    {
        unsigned ip = 0;
        const auto parsed = std::from_chars(id.data(), id.data() + 8, ip, 16);
        if (parsed.ec != std::errc{} || parsed.ptr != id.data() + 8)
            return true;
        asio::ip::address_v4::bytes_type bytes{};
        for (unsigned i = 0; i < 4; ++i)
            bytes[i] = static_cast<unsigned char>(ip >> (8 * i));
        return blocklist.contains(asio::ip::address_v4(bytes).to_uint());
    }

    bool query(std::function<void(const std::shared_ptr<Session> &)> action)
    {
        return command(std::move(action), 0, true);
    }

    bool command(std::function<void(const std::shared_ptr<Session> &)> action, std::uint64_t sessionId = 0, bool communityAllowed = false)
    {
        std::uint64_t submittedGeneration;
        {
            std::lock_guard lock(mutex);
            if ((status.community && !communityAllowed) || status.state != State::Online || (sessionId && status.sessionId != sessionId))
                return false;
            submittedGeneration = generation;
        }
        return post([this, submittedGeneration, communityAllowed, action = std::move(action)] {
            auto session = active;
            // Only the worker changes the connection generation.
            if (session && session->online && (!session->config.qualificationPeer ||
                (session->config.community && communityAllowed)) && submittedGeneration == generation)
                action(session);
        });
    }
};

WpnSecondary::WpnSecondary() : impl(std::make_unique<Impl>()) {}
WpnSecondary::~WpnSecondary() = default;

std::optional<std::vector<Endpoint>> parseWpnCaches(std::string_view list)
{
    std::vector<Endpoint> endpoints;
    while (!list.empty()) {
        const auto delimiter = list.find(',');
        const auto entry = list.substr(0, delimiter);
        const auto separator = entry.rfind(':');
        if (separator == entry.npos || !separator || endpoints.size() == 4)
            return std::nullopt;
        auto host = entry.substr(0, separator);
        if (host.front() == '[' && host.back() == ']') {
            host.remove_prefix(1);
            host.remove_suffix(1);
        }
        const auto portText = entry.substr(separator + 1);
        std::uint16_t port = 0;
        const auto result = std::from_chars(portText.data(), portText.data() + portText.size(), port);
        if (result.ec != std::errc{} || result.ptr != portText.data() + portText.size() || !port)
            return std::nullopt;
        endpoints.push_back({std::string(host), port, EncryptionPolicy::AllowUnencrypted});
        if (delimiter == list.npos)
            return endpoints;
        list.remove_prefix(delimiter + 1);
    }
    return std::nullopt;
}

bool WpnSecondary::connectCommunity(std::string nickname, std::uint16_t lineType, WpnBlocklist rules, std::uint16_t dataPort)
{
    if (dataPort && dataPort < 1024) return false;
    if ((!rules.size() && !TestNetwork::current()) || lineType > 10 || !printable(nickname, 64))
        return false;
    SecondaryConfig config;
    config.nickname = std::move(nickname);
    config.lineType = lineType;
    config.incomingPort = dataPort;
    config.inspectCache = true;
    config.offerLimit = 3;
    config.community = true;
    return impl->begin([p = impl.get(), config = std::move(config), rules = std::move(rules)]() mutable {
        p->discoverCommunity(std::move(config), std::move(rules));
    });
}

bool WpnSecondary::connectPrimary(NativeSocket socket, std::string nickname, std::uint16_t lineType, WpnBlocklist rules,
                                  std::uint16_t dataPort)
{
    auto wire = net::adoptNativeSocket(impl->io, socket);
    if (!wire || lineType > 10 || !printable(nickname, 64)) {
        if (wire)
            wire->close();
        return false;
    }
    SecondaryConfig config;
    config.nickname = std::move(nickname);
    config.lineType = lineType;
    config.incomingPort = dataPort;
    config.community = true;
    config.endpoint = {"127.0.0.1", 0, EncryptionPolicy::AllowUnencrypted, {}};
    return impl->begin([p = impl.get(), wire = std::move(wire), config = std::move(config), rules = std::move(rules)]() mutable {
        p->stop({});
        p->blocklist = std::move(rules);
        p->attemptsLeft = 0;
        const auto endpoint = config.endpoint;
        p->startPeer(std::move(config), endpoint, std::move(wire));
    });
}

bool WpnSecondary::connect(SecondaryConfig config)
{
    const auto valid = [](const Endpoint &endpoint) {
        std::error_code error;
        const auto address = asio::ip::make_address(endpoint.host == "localhost" ?
                                                    "127.0.0.1" : endpoint.host, error);
        return !error && address.is_loopback() && endpoint.port &&
               endpoint.encryption == EncryptionPolicy::AllowUnencrypted;
    };
    if (config.community || config.offerLimit || config.inspectCache || config.qualificationPeer || (config.caches.empty() ? !valid(config.endpoint) :
         config.caches.size() > 4 || !std::all_of(config.caches.begin(), config.caches.end(), valid)) ||
        config.lineType > 10 || config.reconnectAttempts > 3 || !printable(config.nickname, 64))
        return false;
    return impl->begin([p = impl.get(), config = std::move(config)]() mutable {
        p->start(std::move(config));
    });
}

void WpnSecondary::setBlocklist(WpnBlocklist list)
{
    asio::post(impl->io, [p = impl.get(), list = std::move(list)]() mutable {
        p->blocklist = std::move(list);
        if (p->active && p->blocklist.contains(p->activeHost))
            p->stop("Disconnected because the active WPN destination is blocked");
    });
}

bool WpnSecondary::qualify(Endpoint cache, std::optional<Endpoint> peer, std::string nickname)
{
    return qualifyCaches({std::move(cache)}, std::move(peer), std::move(nickname));
}

bool WpnSecondary::qualifyCaches(std::vector<Endpoint> caches, std::optional<Endpoint> peer, std::string nickname,
                                 unsigned offerLimit)
{
#if defined(IRONMX_ENABLE_WPN_QUALIFICATION)
    const auto valid = [](const Endpoint &endpoint) {
        return endpoint.port && endpoint.encryption == EncryptionPolicy::AllowUnencrypted && publicV4(endpoint.host);
    };
    if (offerLimit && (offerLimit > 3 || peer || caches.size() != 1 || !printable(nickname, 64)))
        return false;
    if (caches.empty() || caches.size() > (peer ? 1u : 3u))
        return false;
    std::set<std::pair<std::string, std::uint16_t>> unique;
    for (const auto &entry : caches)
        if (!valid(entry) || !unique.emplace(entry.host, entry.port).second)
            return false;
    const auto &cache = caches.front();
    if ((peer && (!valid(*peer) || !printable(nickname, 64) ||
                                  (cache.host == peer->host && cache.port == peer->port))))
        return false;
    SecondaryConfig config;
    config.nickname = std::move(nickname);
    config.caches = std::move(caches);
    config.inspectCache = !peer;
    config.offerLimit = offerLimit;
    config.qualificationPeer = std::move(peer);
    return impl->begin([p = impl.get(), config = std::move(config)]() mutable {
        p->start(std::move(config));
    });
#else
    return false;
#endif
}

bool WpnSecondary::reconnect()
{
    std::optional<SecondaryConfig> config;
    {
        std::lock_guard lock(impl->mutex);
        config = impl->last;
    }
    return config && connect(std::move(*config));
}

void WpnSecondary::disconnect()
{
    asio::post(impl->io, [p = impl.get()] { p->stop("Disconnected"); });
}

SecondaryStats WpnSecondary::stats() const
{
    const bool starting = impl->starting; // Before the state, so that a finished start is seen.
    std::lock_guard lock(impl->mutex);
    auto status = impl->status;
    if (starting) {
        status.state = SecondaryStats::State::Dialing;
        status.diagnostic = "Starting the connection";
        status.sessionId = 0;
        status.assignedName.clear();
        status.retryScheduled = false;
    }
    return status;
}

std::vector<SecondaryEvent> WpnSecondary::drain()
{
    std::lock_guard lock(impl->mutex);
    std::vector<SecondaryEvent> out;
    if (std::exchange(impl->overflow, false)) {
        SecondaryEvent event{Kind::Notice};
        event.text = "WPN event queue filled; older events were dropped";
        out.push_back(std::move(event));
    }
    out.insert(out.end(), std::make_move_iterator(impl->events.begin()),
               std::make_move_iterator(impl->events.end()));
    impl->events.clear();
    return out;
}

std::string wpnKeywordSearchBody(std::uint32_t id, std::uint16_t fileType, std::string_view text)
{
    if (!id || fileType > 3 || !legacyPrintable(text, 512))
        return {};
    std::string payload;
    appendNumber(payload, id, 4);
    // Two numbers of one byte that take two each, then two texts. Primary users read the
    // second one only when the first is empty, so the words go first.
    appendNumber(payload, 0, 2);
    appendNumber(payload, fileType, 2);
    payload.append(text);
    payload.append(2, '\0');
    return payload;
}

bool WpnSecondary::search(std::uint32_t id, std::string text, std::uint16_t fileType)
{
    auto payload = wpnKeywordSearchBody(id, fileType, text);
    if (payload.empty())
        return false;
    return impl->query([p = impl.get(), id, payload = std::move(payload)](const auto &s) {
        if (s->searches.size() >= 64 || !s->searches.insert(id).second) {
            SecondaryEvent event{Kind::Notice};
            event.text = "Duplicate search ID or search limit reached";
            p->emit(std::move(event));
            return;
        }
        p->send(s, 0x1771, payload);
    });
}

bool WpnSecondary::searchHash(std::uint32_t id, std::string hash, std::uint16_t fileType)
{
    if (!id || fileType > 3 || (hash.size() != 32 && hash.size() != 40) ||
        hash.find_first_not_of("0123456789abcdefABCDEF") != hash.npos)
        return false;
    std::string payload;
    appendNumber(payload, id, 4);
    appendNumber(payload, 0, 2);
    appendNumber(payload, fileType, 2);
    for (std::size_t i = 0; i < 32; i += 2) {
        unsigned byte = 0;
        const auto *start = hash.data() + i;
        std::from_chars(start, start + 2, byte, 16);
        payload.push_back(static_cast<char>(byte));
    }
    return impl->query([p = impl.get(), id, payload = std::move(payload)](const auto &s) {
        if (s->searches.size() >= 64 || !s->searches.insert(id).second)
            return;
        p->send(s, 0x1772, payload);
    });
}

bool WpnSecondary::stopSearch(std::uint32_t id)
{
    return impl->query([p = impl.get(), id](const auto &s) {
        if (s->searches.erase(id)) {
            std::string payload;
            appendNumber(payload, id, 4);
            p->send(s, 0x1775, payload);
        }
    });
}

bool WpnSecondary::sendPrivateMessage(std::string id, std::string user, std::string text, std::uint64_t sessionId)
{
    if (!validDirectoryPeer(id, user) || !legacyPrintable(text, 1000))
        return false;
    auto payload = "WinMX " + id + '\0' + user + '\0' + text + '\0';
    return impl->command([p = impl.get(), id, payload = std::move(payload)](const auto &s) {
        if (!s->config.community || !p->blockedPeer(id))
            p->send(s, 0x13ec, payload);
    }, sessionId, true);
}

bool WpnSecondary::whois(std::string id, std::string user)
{
    return validDirectoryPeer(id, user) && impl->query([p = impl.get(), payload = "WinMX " + id + '\0' + user + '\0'](const auto &s) {
        p->send(s, 0x1389, payload);
    });
}

bool WpnSecondary::browse(std::string id, std::string user)
{
    return validDirectoryPeer(id, user) && impl->query([p = impl.get(), id, user, payload = "WinMX " + id + '\0' + user + '\0'](const auto &s) {
        if (s->config.community)
            p->endBrowse(s);
        s->browseRows = 0;
        s->browseId = id;
        s->browseUser = user;
        p->send(s, 0x1b59, payload);
    });
}

bool WpnSecondary::stopBrowse(std::string id, std::string user)
{
    return validDirectoryPeer(id, user) && impl->query([p = impl.get(), payload = "WinMX " + id + '\0' + user + '\0'](const auto &s) {
        s->browseId.clear();
        p->send(s, 0x1b5a, payload);
    });
}

void WpnSecondary::setSlots(unsigned open, unsigned all)
{
    open = std::min(open, all);
    if (impl->freeSlots.exchange(open) == open && impl->allSlots == all)
        return;
    impl->allSlots = all;
    // Tell the network soon, but at most every ten seconds.
    impl->query([p = impl.get()](const auto &s) {
        s->statusChanged = true;
        p->refreshStatus(s, 10s);
    });
}

bool WpnSecondary::listRooms()
{
    return impl->query([p = impl.get()](const auto &s) {
        s->roomsRequested = true;
        p->send(s, 0x238d, std::string_view("\0\0", 2));
    });
}

static std::string transferRequest(std::string_view id, std::string_view user, std::string_view file)
{
    if (!validDirectoryPeer(id, user) || file.empty() || file.size() > 2048 ||
        std::any_of(file.begin(), file.end(), [](unsigned char c) { return c < 32 || c == 127; }) ||
        file.find('"') != file.npos)
        return {};
    return "WinMX " + std::string(id) + '\0' + std::string(user) + '\0' + std::string(file) + '\0';
}

bool WpnSecondary::requestDownload(std::string id, std::string user, std::string file, bool enterQueue)
{
    auto payload = transferRequest(id, user, file);
    if (payload.empty())
        return false;
    payload.push_back(enterQueue ? '\1' : '\0');
    return impl->query([p = impl.get(), id, payload = std::move(payload)](const auto &s) {
        if (!s->config.community || !p->blockedPeer(id))
            p->send(s, 0x1f41, payload);
    });
}

bool WpnSecondary::requestPush(std::string id, std::string user, std::string file, std::uint64_t sessionId)
{
    const auto payload = transferRequest(id, user, file);
    return !payload.empty() && impl->command([p = impl.get(), payload](const auto &s) {
        p->send(s, 0x1f4a, payload);
    }, sessionId, true);
}

bool WpnSecondary::confirmUpload(std::string id, std::string user, std::string file, std::uint64_t sessionId)
{
    const auto payload = transferRequest(id, user, file);
    return !payload.empty() && impl->command([p = impl.get(), payload](const auto &s) {
        p->send(s, 0x1f68, payload);
    }, sessionId, true);
}

bool WpnSecondary::reportUploadQueue(std::string id, std::string user, std::string file,
                                     std::uint16_t position, std::uint64_t sessionId)
{
    auto payload = transferRequest(id, user, file);
    if (payload.empty())
        return false;
    appendNumber(payload, position, 2);
    payload.append(2, '\0');
    return impl->command([p = impl.get(), payload = std::move(payload)](const auto &s) {
        p->send(s, 0x1f5e, payload);
    }, sessionId, true);
}

bool WpnSecondary::rejectUpload(std::string id, std::string user, std::string file, std::uint16_t position,
                                UploadRejection reason, std::uint64_t sessionId)
{
    auto payload = transferRequest(id, user, file);
    if (payload.empty() || (reason != UploadRejection::NotShared && reason != UploadRejection::Busy))
        return false;
    appendNumber(payload, position, 2);
    appendNumber(payload, static_cast<unsigned>(reason), 2);
    return impl->command([p = impl.get(), payload = std::move(payload)](const auto &s) {
        p->send(s, 0x1f54, payload);
    }, sessionId, true);
}

std::vector<WpnShareRecord> prepareWpnShares(const SharedIndex &index)
{
    std::vector<WpnShareRecord> files;
    for (const auto &file : index.files) {
        if (!file.size || file.size > wpnSizeLimit || !legacyPrintable(file.wireName, 2048) || !sharedFileUnchanged(file))
            continue;
        try {
            auto hash = wpnLegacyHash(file.path, file.size);
            if (sharedFileUnchanged(file) && validWpnLegacyIdentity(hash, file.size, true))
                files.push_back({file.wireName, std::move(hash), static_cast<std::uint32_t>(file.size), file.media});
        } catch (const std::runtime_error &) {
            // A file which changed during indexing must not be advertised.
        }
    }
    return files;
}

bool WpnSecondary::publish(std::vector<WpnShareRecord> files, std::uint64_t sessionId)
{
    std::set<std::string> names;
    if (!sessionId || files.size() > maxAnnounced ||
        std::any_of(files.begin(), files.end(), [&names](const auto &file) {
            return !names.insert(file.wireName).second || !legacyPrintable(file.wireName, 2048) || file.wireName.find('"') != file.wireName.npos ||
                   !file.size || file.size > wpnSizeLimit || !validWpnLegacyIdentity(file.legacyHash, file.size, true);
        }))
        return false;
    return impl->command([p = impl.get(), files = std::move(files)](const auto &s) {
        s->library.reset();
        p->announce(s, files);
    }, sessionId, true);
}

bool WpnSecondary::publish(std::shared_ptr<const ShareIndex> library, std::size_t limit, std::uint64_t sessionId)
{
    if (!sessionId)
        return false;
    return impl->command([p = impl.get(), library = std::move(library), limit = std::min(limit, maxAnnounced)](const auto &s) {
        s->library = library;
        try {
            p->announce(s, library && limit ? library->winmxRecords(limit) : std::vector<WpnShareRecord>{});
        } catch (const std::exception &error) {
            SecondaryEvent event{Kind::Notice};
            event.text = "The shared files could not be announced: " + std::string(error.what());
            p->emit(std::move(event));
        }
    }, sessionId, true);
}

} // namespace ironmx
