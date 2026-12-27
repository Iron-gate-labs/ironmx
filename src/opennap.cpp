#include "ironmx/opennap.h"
#include "ironmx/share_index.h"
#include "ironmx/legacy_frame.h"
#include "ironmx/settings.h"

#include "nap_download.h"
#include "nap_serving.h"
#include "ironmx/traffic.h"
#include "tcp_stream.h"

#include <asio/executor_work_guard.hpp>
#include <asio/post.hpp>
#include <asio/steady_timer.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <deque>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <string_view>
#include <thread>

namespace ironmx {
namespace {

using Kind = NapEvent::Kind;
using Clock = std::chrono::steady_clock;

bool printable(std::string_view value, std::size_t limit = 1024)
{
    return !value.empty() && value.size() <= limit &&
           std::all_of(value.begin(), value.end(), [](unsigned char c) { return c >= 32 && c < 127; });
}

bool validQuoted(std::string_view value)
{
    // File names and descriptions may hold Windows-1252 characters.
    return !value.empty() && value.size() <= 1024 && std::all_of(value.begin(), value.end(), [](unsigned char c) {
        return c >= 32 && c != 127 && c != '"';
    });
}

std::string lower(std::string value)
{
    for (auto &c : value)
        if (c >= 'A' && c <= 'Z')
            c += 'a' - 'A';
    return value;
}

std::string clean(std::string value)
{
    for (auto &c : value)
        if (static_cast<unsigned char>(c) < 32 || c == 127)
            c = ' ';
    return value;
}

bool number(std::string_view text, std::uint64_t &value)
{
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
    return parsed.ec == std::errc{} && parsed.ptr == text.data() + text.size();
}

class Fields {
public:
    explicit Fields(std::string_view value) : remaining(value) {}

    std::string take(bool quote = false)
    {
        trim();
        if (remaining.empty() || (remaining.front() == '"') != quote)
            return {};
        if (quote)
            remaining.remove_prefix(1);
        const auto end = remaining.find(quote ? '"' : ' ');
        if (quote && (end == remaining.npos ||
                     (end + 1 < remaining.size() && remaining[end + 1] != ' '))) {
            remaining = {};
            return {};
        }
        auto field = std::string(remaining.substr(0, end));
        remaining.remove_prefix(end == remaining.npos ? remaining.size() : end + (quote ? 1 : 0));
        return field;
    }

    bool integer(std::uint64_t &value) { return number(take(), value); }

    std::string tail()
    {
        trim();
        return clean(std::string(remaining));
    }

private:
    void trim()
    {
        const auto first = remaining.find_first_not_of(' ');
        remaining.remove_prefix(first == remaining.npos ? remaining.size() : first);
    }
    std::string_view remaining;
};

std::string ipv4(std::uint64_t value)
{
    if (value > UINT32_MAX)
        return {};
    // Napster's decimal IPv4 value is the address as read by a little-endian host.
    return std::to_string(value & 255) + '.' + std::to_string((value >> 8) & 255) + '.' +
           std::to_string((value >> 16) & 255) + '.' + std::to_string(value >> 24);
}

} // namespace

struct OpenNapSession::Impl {
    struct Wire {
        explicit Wire(asio::io_context &io) : stream(net::makeTcpStream(io)), bodyTimer(io) {}
        std::shared_ptr<net::TcpStream> stream;
        asio::steady_timer bodyTimer;
        std::array<char,4> header{};
        std::string payload;
        std::deque<std::string> output;
    };

    explicit Impl(std::int64_t id, std::filesystem::path directory)
        : profileId(id), profileDirectory(std::move(directory)), worker([this] { io.run(); }) {}

    ~Impl()
    {
        asio::post(io, [this] {
            stop(ConnectionState::Offline, "Disconnected");
            guard.reset();
        });
        worker.join();
    }

    const std::int64_t profileId;
    const std::filesystem::path profileDirectory;
    mutable std::mutex mutex;
    SessionStatus snapshot;
    std::array<FeatureSupport,8> features{};
    std::vector<NapEvent> events;
    std::atomic<std::size_t> onServer{0};
    void publish(std::vector<SharedFile> files, std::uint64_t largest);
    bool overflow = false;
    std::atomic<unsigned> queued{0};
    bool online = false;
    bool extended = false;
    bool slavaMetadata = false;
    bool slavaSearch = false;
    Endpoint target;
    NapConnectOptions login;
    unsigned retries = 0;
    std::string searchId, browsePeer;
    unsigned resultCount = 0, browseCount = 0, channelCount = 0, sourceCount = 0;
    unsigned searchLimit = 0;
    std::map<std::uint16_t, Clock::time_point> pending;
    std::map<std::string, std::string> rooms;
    std::set<std::string> joining, leaving;
    std::shared_ptr<Wire> wire;
    struct ActiveDownload {
        std::shared_ptr<NapDownload> engine;
        bool push = false, reported = false;
        std::uint64_t ticket = 0;
    };
    std::map<std::int64_t, ActiveDownload> downloads;
    std::deque<std::pair<std::int64_t, bool>> downloadQueue;
    std::shared_ptr<DataPort> port;
    std::uint16_t announced = 0; // The port the server was told.
    std::shared_ptr<const WpnBlocklist> rules;
    TransferPreferences limits;
    std::set<std::string> refused; // Ignored users never receive files.
    std::unique_ptr<NapServing> serving;
    asio::io_context io;
    asio::executor_work_guard<asio::io_context::executor_type> guard{asio::make_work_guard(io)};
    asio::steady_timer connectTimer{io}, requestTimer{io};
    std::thread worker;

    bool post(std::function<void()> action);
    bool command(std::function<void()> action);
    void emit(NapEvent event);
    void setState(ConnectionState state, std::string detail,
                  ConnectionSecurity security = ConnectionSecurity::Unknown);
    void setSupport(NapFeature feature, FeatureSupport support = FeatureSupport::Supported);
    void start();
    void stop(ConnectionState state, std::string detail);
    void transportFailure(const std::string &reason);
    void readHeader(const std::shared_ptr<Wire> &current);
    void readBody(const std::shared_ptr<Wire> &current, const FrameHeader &header);
    void writeNext(const std::shared_ptr<Wire> &current);
    void send(std::uint16_t type, std::string payload = {});
    bool request(std::uint16_t response);
    void complete(std::uint16_t response);
    void scheduleRequestTimer();
    void packet(std::uint16_t type, std::string payload);
    void files(std::uint16_t type, Fields fields);
    void room(std::uint16_t type, Fields fields);
    std::string roomKey(const std::string &name) const;
    void notices(std::uint16_t type, std::string payload);
    void downloadReply(std::uint16_t type, Fields fields);
    void startDownload(std::int64_t id, bool push);
    void askForPush(std::int64_t id);
    void arrived(std::int64_t id, NativeSocket socket);
    void forget(ActiveDownload &item);
    bool usableAddress(const std::string &ip, std::uint64_t port) const;
    void advanceDownloads();
    void changeInactiveDownload(std::int64_t id, TransferState state);
    void uploadOffer(std::uint16_t type, Fields fields);
};

bool OpenNapSession::Impl::post(std::function<void()> action)
{
    if (queued.fetch_add(1) >= 128) {
        --queued;
        return false;
    }
    asio::post(io, [this, action = std::move(action)] {
        --queued;
        try {
            action();
        } catch (const std::exception &) {
            emit(NapEvent(Kind::Notice, {}, {}, "A local session operation failed"));
        }
    });
    return true;
}

bool OpenNapSession::Impl::command(std::function<void()> action)
{
    {
        std::lock_guard lock(mutex);
        if (snapshot.state != ConnectionState::Connected)
            return false;
    }
    return post([this, action = std::move(action)] {
        if (online)
            action();
        else
            emit(NapEvent(Kind::Notice, {}, {}, "Command cancelled because the session disconnected"));
    });
}

void OpenNapSession::Impl::emit(NapEvent event)
{
    std::lock_guard lock(mutex);
    constexpr std::size_t maxEvents = 65536; // A long file list can arrive at once.
    if (events.size() == maxEvents) {
        overflow = true;
        if (event.kind != Kind::State)
            return;
        events.erase(events.begin());
    }
    events.push_back(std::move(event));
}

void OpenNapSession::Impl::setState(ConnectionState state, std::string detail, ConnectionSecurity security)
{
    NapEvent event(Kind::State);
    {
        std::lock_guard lock(mutex);
        snapshot = {state, security, std::move(detail)};
        event.status = snapshot;
    }
    emit(std::move(event));
}

void OpenNapSession::Impl::setSupport(NapFeature feature, FeatureSupport support)
{
    std::lock_guard lock(mutex);
    features[static_cast<std::size_t>(feature)] = support;
}

void OpenNapSession::Impl::start()
{
    setState(ConnectionState::Connecting, "Resolving and connecting");
    {
        std::lock_guard lock(mutex);
        features.fill(FeatureSupport::Unknown);
    }
    wire = std::make_shared<Wire>(io);
    const auto current = wire;
    connectTimer.expires_after(login.timeout);
    connectTimer.async_wait([this, current](std::error_code error) {
        if (!error && current == wire)
            transportFailure("Connection or login timed out");
    });
    current->stream->dial(target.host, target.port, login.loopbackOnly,
        [this, current](std::error_code error) {
            if (current != wire)
                return;
            if (error) {
                transportFailure("Connection failed: " + error.message());
                return;
            }
            setState(ConnectionState::Connecting, "Authenticating over unencrypted TCP",
                     ConnectionSecurity::Unencrypted);
            announced = port ? port->advertised() : 0;
            send(2, login.username + " " + login.password + " " + std::to_string(announced) +
                 " \"IronMX 0.13\" " + std::to_string(std::min(login.lineType, 10u)));
            if (!retries)
                login.password.clear();
            readHeader(current);
        });
}

void OpenNapSession::Impl::stop(ConnectionState state, std::string detail)
{
    online = false;
    onServer = 0;
    downloadQueue.clear();
    if (serving) {
        serving.reset();
    }
    // Connected transfers no longer need the server. Those still negotiating do.
    std::vector<std::shared_ptr<NapDownload>> negotiating;
    for (auto &[id, item] : downloads)
        if (item.engine->waiting())
            negotiating.push_back(item.engine);
    for (const auto &item : negotiating)
        item->pause("Server session ended");
    if (wire) {
        wire->stream->close();
        wire->bodyTimer.cancel();
        wire.reset();
    }
    connectTimer.cancel();
    requestTimer.cancel();
    pending.clear();
    searchId.clear();
    browsePeer.clear();
    rooms.clear();
    joining.clear();
    leaving.clear();
    extended = false;
    slavaMetadata = false;
    slavaSearch = false;
    if (state != ConnectionState::Connecting)
        login.password.clear();
    setState(state, std::move(detail));
}

void OpenNapSession::Impl::transportFailure(const std::string &reason)
{
    if (!retries) {
        stop(ConnectionState::Failed, reason);
        return;
    }
    const auto delay = 1u << (login.reconnectAttempts - retries);
    --retries;
    stop(ConnectionState::Connecting, reason + "; retrying in " + std::to_string(delay) + " s");
    connectTimer.expires_after(std::chrono::seconds(delay));
    connectTimer.async_wait([this](std::error_code error) {
        if (!error)
            start();
    });
}

void OpenNapSession::Impl::readHeader(const std::shared_ptr<Wire> &current)
{
    current->stream->read(current->header.data(), current->header.size(), false,
        [this, current](std::error_code error, std::size_t received) {
            if (current != wire)
                return;
            if (error) {
                transportFailure("Server socket closed: " + error.message());
                return;
            }
            const auto parse = [this, current] {
                const auto header = decodeHeader(LegacyWire::OpenNap, current->header);
                if (!header) {
                    stop(ConnectionState::Failed, "Server frame exceeds the 2048-byte limit");
                    return;
                }
                readBody(current, *header);
            };
            current->bodyTimer.expires_after(login.timeout);
            current->bodyTimer.async_wait([this, current](std::error_code error) {
                if (!error && current == wire)
                    stop(ConnectionState::Failed, "Incomplete server frame timed out");
            });
            if (received == current->header.size()) {
                parse();
            } else {
                current->stream->read(current->header.data() + received, current->header.size() - received,
                    true, [this, current, parse](std::error_code remainder, std::size_t) {
                        if (current != wire)
                            return;
                        if (remainder)
                            transportFailure("Server socket closed mid-header");
                        else
                            parse();
                    });
            }
        });
}

void OpenNapSession::Impl::readBody(const std::shared_ptr<Wire> &current, const FrameHeader &header)
{
    const auto dispatch = [this, current, header] {
        current->bodyTimer.cancel();
        packet(header.type, std::move(current->payload));
        if (current == wire)
            readHeader(current);
    };
    current->payload.assign(header.length, '\0');
    if (!header.length) {
        dispatch();
        return;
    }
    current->stream->read(current->payload.data(), header.length, true,
        [this, current, dispatch](std::error_code error, std::size_t) {
            if (current != wire)
                return;
            if (error)
                transportFailure("Server socket closed mid-packet");
            else
                dispatch();
        });
}

void OpenNapSession::Impl::send(std::uint16_t type, std::string payload)
{
    const auto current = wire;
    if (!current)
        return;
    auto frame = encodeFrame(LegacyWire::OpenNap, type, payload);
    if (!frame || current->output.size() >= 128) {
        emit(NapEvent(Kind::Notice, {}, {}, "Packet rejected by the local output limit"));
        return;
    }
    current->output.push_back(std::move(*frame));
    if (current->output.size() == 1)
        writeNext(current);
}

void OpenNapSession::Impl::writeNext(const std::shared_ptr<Wire> &current)
{
    current->stream->write(std::move(current->output.front()),
        [this, current](std::error_code error, std::size_t) {
            if (current != wire)
                return;
            if (error) {
                transportFailure("Could not send to server: " + error.message());
                return;
            }
            current->output.pop_front();
            if (!current->output.empty())
                writeNext(current);
        });
}

bool OpenNapSession::Impl::request(std::uint16_t response)
{
    const bool resultRequest = response == 202 || response == 213 || response == 217;
    if ((resultRequest && (pending.count(202) || pending.count(213) || pending.count(217))) ||
        !pending.emplace(response, Clock::now() + login.timeout).second) {
        emit(NapEvent(Kind::Notice, {}, {}, "A request of this type is already in progress"));
        return false;
    }
    scheduleRequestTimer();
    return true;
}

void OpenNapSession::Impl::complete(std::uint16_t response)
{
    if (pending.erase(response))
        scheduleRequestTimer();
}

void OpenNapSession::Impl::scheduleRequestTimer()
{
    requestTimer.cancel();
    if (pending.empty())
        return;
    const auto next = std::min_element(pending.begin(), pending.end(),
        [](const auto &a, const auto &b) { return a.second < b.second; });
    const auto current = wire;
    requestTimer.expires_at(next->second);
    requestTimer.async_wait([this, current](std::error_code error) {
        if (error || current != wire)
            return;
        // The streams carry no client request IDs. Reusing a timed-out
        // request slot could attribute a late reply to a different request.
        stop(ConnectionState::Failed, "Request timed out; disconnected to clear outstanding replies");
    });
}

void OpenNapSession::Impl::files(std::uint16_t type, Fields fields)
{
    if (type == 202 && pending.count(202)) {
        complete(202);
        emit(NapEvent(Kind::SearchDone, std::move(searchId)));
        searchId.clear();
        setSupport(NapFeature::Search);
    } else if (type == 213 && pending.count(213) && lower(fields.take()) == lower(browsePeer)) {
        complete(213);
        emit(NapEvent(Kind::BrowseDone, std::move(browsePeer)));
        browsePeer.clear();
        setSupport(NapFeature::Browse);
    } else if (type == 201 || type == 212) {
        const bool searchResult = type == 201;
        if (searchResult ? !pending.count(202) || resultCount >= searchLimit :
                           !pending.count(213) || browseCount >= maxAnnounced)
            return;
        auto peer = searchResult ? std::string{} : fields.take();
        auto path = fields.take(true);
        auto hash = fields.take();
        std::uint64_t size = 0, bitrate = 0, frequency = 0, seconds = 0;
        if (!fields.integer(size) || !fields.integer(bitrate) || !fields.integer(frequency) ||
            !fields.integer(seconds) || !validQuoted(path) || !OpenNapSession::validToken(hash))
            return;
        if (searchResult)
            peer = fields.take();
        if (!OpenNapSession::validToken(peer) || (!searchResult && lower(peer) != lower(browsePeer)))
            return;
        NapEvent event(searchResult ? Kind::SearchHit : Kind::BrowseHit);
        event.hit = NapHit{searchResult ? searchId : browsePeer,
                           {"opennap", profileId, std::move(peer), std::move(path), std::move(hash)}, size};
        const auto small = [](std::uint64_t value) { return value < 100000000 ? static_cast<std::uint32_t>(value) : 0; };
        event.hit->media = {small(bitrate), small(frequency), small(seconds)};
        std::uint64_t address, speed;
        if (searchResult && fields.integer(address) && fields.integer(speed)) {
            event.hit->lineType = speed <= 10 ? static_cast<int>(speed) : -1;
            if (slavaSearch) {
                const auto queue = fields.take();
                if (printable(queue, 24))
                    event.hit->remoteQueue = queue;
                const auto software = fields.take(true);
                if (printable(software, 128))
                    event.hit->clientSoftware = software;
            }
        }
        ++(searchResult ? resultCount : browseCount);
        emit(std::move(event));
    }
}

void OpenNapSession::Impl::room(std::uint16_t type, Fields fields)
{
    const auto name = fields.take();
    const auto key = lower(name);
    if (!OpenNapSession::validToken(name))
        return;
    // OpenNap 0.44 can add a leading # when acknowledging a bare name.
    if (type == 405 && (joining.erase(key) ||
                       (key.front() == '#' && joining.erase(key.substr(1))))) {
        complete(405);
        rooms.emplace(key, name);
        setSupport(NapFeature::Channels);
        emit(NapEvent(Kind::Joined, name));
        return;
    }
    if (!rooms.count(key))
        return;
    if (type == 401) {
        if (leaving.erase(key))
            complete(401);
        rooms.erase(key);
        emit(NapEvent(Kind::Parted, name));
    } else if (type == 410) {
        emit(NapEvent(Kind::Topic, name, {}, fields.tail()));
    } else if (type == 409) {
        emit(NapEvent(Kind::UsersDone, name));
    } else {
        const auto peer = fields.take();
        if (!OpenNapSession::validToken(peer))
            return;
        if (type == 403)
            emit(NapEvent(Kind::PublicMessage, name, peer, fields.tail()));
        else
        {
            NapEvent event(type == 407 ? Kind::UserLeft : Kind::UserJoined, name, peer);
            event.flag = type == 406; // Entered now, rather than listed.
            std::istringstream rest(fields.tail());
            int line = -1;
            if (rest >> event.files >> line && line >= 0 && line <= 10)
                event.lineType = line;
            emit(std::move(event));
        }
    }
}

std::string OpenNapSession::Impl::roomKey(const std::string &name) const
{
    auto key = lower(name);
    if (!rooms.count(key) && !key.empty() && key.front() != '#' && rooms.count("#" + key))
        key.insert(key.begin(), '#');
    return key;
}

void OpenNapSession::Impl::publish(std::vector<SharedFile> files, std::uint64_t largest)
{
    const auto before = onServer.load();
    const bool published = serving && serving->publish(std::move(files), largest);
    onServer = published ? serving->announced() : 0;
    if (!published || onServer != before)
        emit(NapEvent(Kind::Notice, {}, {}, published ? "Sharing " + std::to_string(onServer) + " files on this server" :
                      "No files are shared on this server"));
}

void OpenNapSession::Impl::notices(std::uint16_t type, std::string payload)
{
    if (type == 621) {
        const auto normalized = lower(payload);
        if (normalized.rfind("version opennap ", 0) == 0 || normalized.rfind("version slavanap ", 0) == 0) {
            extended = true;
            slavaMetadata = normalized.rfind("version slavanap 2.", 0) == 0;
            setSupport(NapFeature::SlavaSearchMetadata,
                       slavaMetadata ? FeatureSupport::Supported : FeatureSupport::Unsupported);
            emit(NapEvent(Kind::Version, {}, {}, clean(payload.substr(8))));
        }
        emit(NapEvent(Kind::Motd, {}, {}, clean(std::move(payload))));
    } else {
        emit(NapEvent(Kind::Notice, {}, {}, clean(std::move(payload))));
    }
}

void OpenNapSession::Impl::packet(std::uint16_t type, std::string payload)
{
    if (!online) {
        if (type == 0 || type == 404) {
            stop(ConnectionState::Failed, "Server rejected authentication");
        } else if (type == 3) {
            online = true;
            connectTimer.cancel();
            setState(ConnectionState::Connected, "Authenticated", ConnectionSecurity::Unencrypted);
            serving = std::make_unique<NapServing>(io,
                [this](std::uint16_t type, std::string body) {
                    if (online)
                        send(type, std::move(body));
                },
                [this](NapEvent event) { emit(std::move(event)); });
            serving->setIdentity(login.username, login.timeout);
            serving->setLimits(limits);
            serving->setPort(port);
            send(214);
            for (const auto &peer : login.watches)
                send(208, peer);
        } else if (type == 621) {
            notices(type, std::move(payload));
        }
        return;
    }

    Fields fields(payload);
    switch (type) {
    case 0: case 404: case 425: case 621:
        // OpenNap answers this to each file above its limit.
        if (constexpr std::string_view limit = "You may only share "; type != 621 && serving && payload.rfind(limit, 0) == 0) {
            std::size_t most = 0;
            const auto *end = payload.data() + payload.size();
            const auto read = std::from_chars(payload.data() + limit.size(), end, most);
            if (read.ec == std::errc{} && std::string_view(read.ptr, static_cast<std::size_t>(end - read.ptr)).substr(0, 6) == " files") {
                if (serving->announced() <= most)
                    break; // The first of these answers said it already.
                serving->setMost(most);
                onServer = serving->announced();
            }
        }
        notices(type, std::move(payload));
        break;
    case 201: case 202: case 212: case 213:
        files(type, fields);
        break;
    case 204: case 206: case 620:
        downloadReply(type, fields);
        break;
    case 501: case 607:
        uploadOffer(type, fields);
        break;
    case 205: {
        const auto peer = fields.take();
        if (OpenNapSession::validToken(peer))
            emit(NapEvent(Kind::PrivateMessage, peer, peer, fields.tail()));
        break;
    }
    case 209: case 210: case 301: case 302: {
        auto peer = fields.take();
        if (!OpenNapSession::validToken(peer))
            break;
        if (type == 210 && pending.count(213) && lower(peer) == lower(browsePeer)) {
            complete(213);
            emit(NapEvent(Kind::BrowseDone, std::move(browsePeer), {}, "Peer is offline"));
            browsePeer.clear();
        }
        NapEvent event(type == 301 ? Kind::WatchAccepted : type == 302 ? Kind::WatchRejected : Kind::Presence,
                       peer);
        event.flag = type == 209;
        if (type != 302)
            setSupport(NapFeature::Presence);
        emit(std::move(event));
        break;
    }
    case 214: {
        NapEvent event(Kind::Statistics);
        if (!fields.integer(event.count) || !fields.integer(event.files) || !fields.integer(event.gigabytes))
            break;
        complete(214);
        setSupport(NapFeature::Statistics);
        emit(std::move(event));
        break;
    }
    case 216: {
        if (!pending.count(217) || sourceCount >= 100)
            break;
        auto peer = fields.take();
        std::uint64_t ip, port, size;
        if (!fields.integer(ip) || !fields.integer(port))
            break;
        auto path = fields.take(true);
        auto hash = fields.take();
        if (!fields.integer(size) || !validQuoted(path) || !OpenNapSession::validToken(peer) ||
            !OpenNapSession::validToken(hash))
            break;
        NapEvent event(Kind::HashSource);
        event.hit = NapHit{"hash-sources", {"opennap", profileId, peer, path, hash}, size};
        ++sourceCount;
        emit(std::move(event));
        break;
    }
    case 217:
        if (pending.count(217)) {
            complete(217);
            setSupport(NapFeature::HashSources);
            emit(NapEvent(Kind::HashSourcesDone));
        }
        break;
    case 401: case 403: case 405: case 406: case 407: case 408: case 409: case 410:
        room(type, fields);
        break;
    case 617:
        if (pending.count(617)) {
            complete(617);
            setSupport(NapFeature::Channels);
            emit(NapEvent(Kind::ChannelsDone));
        }
        break;
    case 618: {
        if (!pending.count(617) || channelCount >= 1000)
            break;
        NapEvent event(Kind::Channel, fields.take());
        if (!OpenNapSession::validToken(event.target) || !fields.integer(event.count))
            break;
        event.message = fields.tail();
        ++channelCount;
        emit(std::move(event));
        break;
    }
    case 604: {
        // <nick> "<level>" <seconds online> "<channels>" "<status>" <shared> <downloads> <uploads> <link> "<client>"
        NapEvent event(Kind::Whois, fields.take());
        const auto level = fields.take(true);
        std::uint64_t seconds = 0, shared = 0, downloading = 0, uploading = 0, link = 0;
        fields.integer(seconds);
        const auto channels = fields.take(true), status = fields.take(true);
        fields.integer(shared);
        fields.integer(downloading);
        fields.integer(uploading);
        fields.integer(link);
        const auto client = clean(fields.take(true));
        if (!OpenNapSession::validToken(event.target))
            break;
        event.flag = true;
        event.count = seconds;
        event.files = shared;
        event.lineType = link <= 10 ? static_cast<int>(link) : -1;
        event.message = clean(level) + ", " + clean(status) + ", client " + client + ", " + std::to_string(downloading) +
                        " downloads, " + std::to_string(uploading) + " uploads" +
                        (channels.empty() ? std::string{} : ", channels: " + clean(channels));
        emit(std::move(event));
        break;
    }
    case 605: {
        NapEvent event(Kind::Whois, fields.take());
        event.message = "Offline";
        if (OpenNapSession::validToken(event.target))
            emit(std::move(event));
        break;
    }
    case 824: {
        const auto channel = fields.take(), peer = fields.take();
        auto text = clean(fields.take(true));
        if (rooms.count(lower(channel)) && OpenNapSession::validToken(peer) && !text.empty())
            emit(NapEvent(Kind::Action, channel, peer, std::move(text)));
        break;
    }
    case 750:
        if (payload.empty())
            send(750, login.username);
        break;
    default:
        break;
    }
}

bool OpenNapSession::Impl::usableAddress(const std::string &ip, std::uint64_t number) const
{
    // A server decides which address we are told to dial. Keep it to ordinary
    // public peers that are not blocked, or to loopback on a loopback session.
    if (!number || number > 65535)
        return false;
    if (wire && wire->stream->loopback())
        return ip.rfind("127.", 0) == 0;
    return number >= 1024 && net::publicV4(ip) && !(rules && rules->contains(ip));
}

void OpenNapSession::Impl::forget(ActiveDownload &item)
{
    if (item.ticket && port)
        port->forget(item.ticket);
    item.ticket = 0;
}

void OpenNapSession::Impl::askForPush(std::int64_t id)
{
    const auto found = downloads.find(id);
    if (found == downloads.end())
        return;
    auto &item = found->second;
    const auto active = item.engine;
    if (!port) {
        active->pause("Both users are firewalled. Open an incoming TCP port to receive this file");
        return;
    }
    const auto &identity = active->entry().sources.front().identity;
    item.push = true;
    forget(item);
    item.ticket = port->expect(DataPort::Network::OpenNap, DataPort::Direction::Send, identity.peer, identity.remotePath,
        [this, id](NativeSocket socket) { asio::post(io, [this, id, socket] { arrived(id, socket); }); });
    send(500, identity.peer + " \"" + identity.remotePath + "\"");
    active->waitForEndpoint();
    NapEvent event(Kind::Transfer, {}, {}, "Waiting for incoming connection");
    event.groupId = id;
    event.transferState = TransferState::Connecting;
    event.count = active->entry().sources.front().offset;
    event.totalBytes = active->entry().group.size;
    emit(std::move(event));
}

void OpenNapSession::Impl::arrived(std::int64_t id, NativeSocket native)
{
    auto stream = net::adoptNativeSocket(io, native);
    if (!stream)
        return;
    const auto found = downloads.find(id);
    if (found == downloads.end()) {
        stream->close();
        return;
    }
    found->second.ticket = 0;
    const auto active = found->second.engine;
    readNapDataRequest(io, stream, true, login.timeout, [active, stream](std::optional<NapDataRequest> request) {
        if (request && !active->acceptPush(stream, request->number))
            stream->close();
    });
}

void OpenNapSession::Impl::downloadReply(std::uint16_t type, Fields fields)
{
    const auto peer = fields.take();
    std::uint64_t address = 0, remote = 0;
    if (type == 204 && (!fields.integer(address) || !fields.integer(remote)))
        return;
    const auto path = fields.take(true);
    const auto found = std::find_if(downloads.begin(), downloads.end(), [&](const auto &item) {
        const auto &identity = item.second.engine->entry().sources.front().identity;
        return item.second.engine->waiting() && lower(peer) == lower(identity.peer) && path == identity.remotePath;
    });
    if (found == downloads.end())
        return;
    const auto id = found->first;
    const auto active = found->second.engine;
    if (type != 204) {
        active->pause(type == 620 ? "Busy (remote queue full)" : "File or user unavailable");
        return;
    }
    if (found->second.push)
        return;
    if (lower(fields.take()) != lower(active->entry().sources.front().identity.legacyHash)) {
        active->mismatch("Remote file identifier changed");
        return;
    }
    if (!remote) {
        askForPush(id);
        return;
    }
    const auto ip = ipv4(address);
    if (!usableAddress(ip, remote)) {
        active->pause("Blocked or unusable address");
        return;
    }
    setSupport(NapFeature::DirectDownload);
    active->connect(ip, static_cast<unsigned>(remote), login.username);
    NapEvent event(Kind::Transfer, {}, {}, "Connecting to remote user");
    event.groupId = id;
    event.transferState = TransferState::Connecting;
    event.count = active->entry().sources.front().offset;
    event.totalBytes = active->entry().group.size;
    emit(std::move(event));
}

void OpenNapSession::Impl::uploadOffer(std::uint16_t type, Fields fields)
{
    if (!serving)
        return;
    auto peer = fields.take();
    if (!OpenNapSession::validToken(peer) || (type == 607 && refused.count(lower(peer))))
        return;
    std::string ip;
    std::uint64_t address = 0, remote = 0;
    if (type == 501) {
        if (!fields.integer(address) || !fields.integer(remote))
            return;
        ip = ipv4(address);
        if (!usableAddress(ip, remote))
            return;
    }
    auto path = fields.take(true);
    if (validQuoted(path))
        serving->offer(std::move(peer), std::move(path), std::move(ip), static_cast<unsigned>(remote));
}

void OpenNapSession::Impl::startDownload(std::int64_t id, bool push)
{
    const auto reject = [this, id](std::string text) {
        NapEvent event(Kind::Transfer, {}, {}, std::move(text));
        event.groupId = id;
        event.transferState = TransferState::Failed;
        emit(std::move(event));
    };
    if (profileDirectory.empty()) {
        reject("This session has no profile");
        return;
    }
    Settings database(profileDirectory);
    const auto entries = database.transferQueue();
    const auto match = std::find_if(entries.begin(), entries.end(),
        [id](const TransferEntry &entry) { return entry.group.id == id; });
    if (match == entries.end() || match->sources.size() != 1) {
        reject("Select a single-source transfer");
        return;
    }
    const auto &source = match->sources.front();
    const auto &identity = source.identity;
    if (identity.serverId != profileId || identity.protocol != "opennap" || source.end ||
        source.state == TransferState::Complete ||
        source.state == TransferState::Mismatch || !match->group.integritySha256.empty() ||
        source.offset > match->group.size ||
        !OpenNapSession::validToken(identity.peer) || !validQuoted(identity.remotePath) ||
        !OpenNapSession::validToken(identity.legacyHash)) {
        reject("This transfer is unavailable to the selected OpenNap session");
        return;
    }
    if (downloads.count(id) || std::any_of(downloadQueue.begin(), downloadQueue.end(),
                                           [id](const auto &entry) { return entry.first == id; }))
        return;
    // Requests that only wait in someone else's queue do not use a local place.
    const auto running = std::count_if(downloads.begin(), downloads.end(),
        [](const auto &item) { return !item.second.engine->waiting(); });
    const bool samePeer = std::any_of(downloads.begin(), downloads.end(), [&](const auto &item) {
        const auto &other = item.second.engine->entry().sources.front().identity;
        return lower(other.peer) == lower(identity.peer) && other.remotePath == identity.remotePath;
    });
    if (static_cast<unsigned>(running) >= limits.downloads || downloads.size() >= 32 || samePeer) {
        if (downloadQueue.size() >= 500) {
            reject("The download queue is full");
            return;
        }
        database.checkpointTransfer(id, source.id, TransferState::Queued, source.offset);
        downloadQueue.emplace_back(id, push);
        NapEvent event(Kind::Transfer, {}, {}, "Locally queued");
        event.groupId = id;
        event.count = source.offset;
        event.totalBytes = match->group.size;
        emit(std::move(event));
        return;
    }

    auto active = std::make_shared<NapDownload>(io, *match, login.timeout,
        [this, id, sourceId = source.id, total = match->group.size]
        (TransferState state, std::uint64_t offset, std::uint64_t rate, std::string message) {
            const bool terminal = state != TransferState::Receiving;
            const auto found = downloads.find(id);
            if (found != downloads.end()) {
                if (terminal && found->second.reported && online)
                    send(219);
                if (!terminal && !found->second.reported) {
                    if (online)
                        send(218);
                    found->second.reported = true;
                }
            }

            try {
                Settings(profileDirectory).checkpointTransfer(id, sourceId, state, offset);
            } catch (const std::exception &) {
                message += "; could not persist transfer checkpoint";
            }
            NapEvent event(Kind::Transfer, {}, {}, std::move(message));
            event.groupId = id;
            event.transferState = state;
            event.count = offset;
            event.totalBytes = total;
            event.bytesPerSecond = rate;
            emit(std::move(event));
            if (terminal && found != downloads.end()) {
                forget(found->second);
                downloads.erase(id);
                if (online && !downloadQueue.empty())
                    asio::post(io, [this] { advanceDownloads(); });
            }
        });
    try {
        active->prepare([&] {
            const auto current = database.transferQueue();
            const auto updated = std::find_if(current.begin(), current.end(),
                [id](const TransferEntry &entry) { return entry.group.id == id; });
            return updated != current.end() && updated->sources.size() == 1 &&
                   updated->sources.front().id == source.id &&
                   updated->sources.front().offset == source.offset &&
                   updated->sources.front().state == source.state;
        });
        database.checkpointTransfer(id, source.id, TransferState::Connecting, source.offset);
    } catch (const std::exception &error) {
        reject(error.what());
        return;
    }
    downloads[id].engine = active;
    if (push) {
        askForPush(id);
        return;
    }
    active->waitForEndpoint();
    NapEvent event(Kind::Transfer, {}, {}, "Waiting for network reply...");
    event.groupId = id;
    event.transferState = TransferState::Connecting;
    event.count = source.offset;
    event.totalBytes = match->group.size;
    emit(std::move(event));
    send(203, identity.peer + " \"" + identity.remotePath + "\"");
}

void OpenNapSession::Impl::advanceDownloads()
{
    // One pass. A file that still has to wait goes back to the end of the queue.
    for (auto pending = std::exchange(downloadQueue, {}); online && !pending.empty(); pending.pop_front()) {
        try {
            startDownload(pending.front().first, pending.front().second);
        } catch (const std::exception &) {
            emit(NapEvent(Kind::Notice, {}, {}, "Could not start a queued local download"));
        }
    }
}

void OpenNapSession::Impl::changeInactiveDownload(std::int64_t id, TransferState state)
{
    const auto pending = std::find_if(downloadQueue.begin(), downloadQueue.end(),
        [id](const auto &entry) { return entry.first == id; });
    if (pending != downloadQueue.end())
        downloadQueue.erase(pending);
    if (profileDirectory.empty() || id <= 0)
        return;
    Settings database(profileDirectory);
    for (const auto &item : database.transferQueue()) {
        if (item.group.id != id || item.sources.size() != 1)
            continue;
        const auto &source = item.sources.front();
        if (source.identity.serverId != profileId || source.state == TransferState::Complete ||
            source.state == TransferState::Mismatch)
            return;
        database.checkpointTransfer(id, source.id, state, source.offset);
        NapEvent event(Kind::Transfer, {}, {}, state == TransferState::Cancelled ? "Cancelled" : "Paused");
        event.groupId = id;
        event.transferState = state;
        event.count = source.offset;
        event.totalBytes = item.group.size;
        emit(std::move(event));
        return;
    }
}

OpenNapSession::OpenNapSession(std::int64_t id, std::filesystem::path path)
    : impl(std::make_unique<Impl>(id, std::move(path))) {}

OpenNapSession::~OpenNapSession() = default;

bool OpenNapSession::validToken(const std::string &value)
{
    return printable(value, 128) && value.find_first_of(" \"") == value.npos;
}

bool OpenNapSession::connectTo(const Endpoint &endpoint)
{
    return connectTo(endpoint, {});
}

bool OpenNapSession::connectTo(const Endpoint &endpoint, NapConnectOptions options)
{
    if (endpoint.encryption != EncryptionPolicy::AllowUnencrypted) {
        impl->emit(NapEvent(Kind::Notice, {}, {}, "OpenNap cannot satisfy RequireEncryption"));
        return false;
    }
    if (endpoint.port == 0 || !printable(endpoint.host, 253) || !validToken(options.username) ||
        !validToken(options.password) || options.reconnectAttempts > 3 ||
        options.timeout < std::chrono::milliseconds(100) || options.timeout > std::chrono::minutes(2) ||
        options.watches.size() > 128 ||
        !std::all_of(options.watches.begin(), options.watches.end(), validToken)) {
        impl->emit(NapEvent(Kind::Notice, {}, {}, "Invalid endpoint, credentials or connection options"));
        return false;
    }
    {
        std::lock_guard lock(impl->mutex);
        if (impl->snapshot.state == ConnectionState::Connecting ||
            impl->snapshot.state == ConnectionState::Connected)
            return false;
        impl->snapshot = {ConnectionState::Connecting, ConnectionSecurity::Unknown, "Starting connection"};
    }
    if (impl->post([p = impl.get(), endpoint, options = std::move(options)]() mutable {
            p->target = endpoint;
            p->login = std::move(options);
            p->retries = p->login.loopbackOnly ? p->login.reconnectAttempts : 0;
            p->start();
        }))
        return true;
    impl->setState(ConnectionState::Failed, "Session command queue is full");
    return false;
}

void OpenNapSession::disconnect()
{
    asio::post(impl->io, [p = impl.get()] { p->stop(ConnectionState::Offline, "Disconnected"); });
}

SessionStatus OpenNapSession::status() const
{
    std::lock_guard lock(impl->mutex);
    return impl->snapshot;
}

std::vector<NapEvent> OpenNapSession::drainEvents()
{
    std::lock_guard lock(impl->mutex);
    std::vector<NapEvent> result;
    result.swap(impl->events);
    if (impl->overflow) {
        impl->overflow = false;
        result.emplace_back(Kind::Notice, "", "", "Session event buffer was full; some events were dropped");
    }
    return result;
}

FeatureSupport OpenNapSession::support(NapFeature feature) const
{
    std::lock_guard lock(impl->mutex);
    return impl->features.at(static_cast<std::size_t>(feature));
}

bool OpenNapSession::search(const std::string &id, const std::string &query)
{
    return search({id, query, false, 100});
}

bool OpenNapSession::search(const NapSearch &request)
{
    return validQuoted(request.keywords) && printable(request.id, 128) && request.limit &&
        request.limit <= 100 && impl->command([p = impl.get(), request] {
            if (request.anyMedia && !p->extended) {
                p->emit(NapEvent(Kind::Notice, {}, {}, "Any-media search needs a documented OpenNap or SlavaNap version"));
                return;
            }
            if (!p->request(202))
                return;
            p->searchId = request.id;
            p->resultCount = 0;
            p->searchLimit = request.limit;
            p->slavaSearch = request.slavaMetadata && p->slavaMetadata;
            if (request.slavaMetadata && !p->slavaSearch)
                p->emit(NapEvent(Kind::Notice, {}, {}, "SlavaNap 2.x metadata unavailable; using baseline search"));
            p->emit(NapEvent(Kind::ResultsStarted, request.id));
            p->send(200, "FILENAME CONTAINS \"" + request.keywords + "\" MAX_RESULTS " +
                         std::to_string(request.limit) + (request.anyMedia ? " TYPE any" : "") +
                         (p->slavaSearch ? " SHOW_QUEUE SHOW_SOFTWARE" : ""));
        });
}

bool OpenNapSession::browse(const std::string &peer)
{
    return validToken(peer) && impl->command([p = impl.get(), peer] {
        if (p->request(213)) {
            p->browsePeer = peer;
            p->browseCount = 0;
            p->emit(NapEvent(Kind::ResultsStarted, peer));
            p->send(211, peer);
        }
    });
}

bool OpenNapSession::listChannels()
{
    return impl->command([p = impl.get()] {
        if (p->request(617)) {
            p->channelCount = 0;
            p->send(617);
        }
    });
}

bool OpenNapSession::requestStatistics()
{
    return impl->command([p = impl.get()] { p->send(214); });
}

bool OpenNapSession::joinRoom(const std::string &room)
{
    return validToken(room) && impl->command([p = impl.get(), room] {
        if (p->rooms.size() >= 32) {
            p->emit(NapEvent(Kind::Notice, {}, {}, "At most 32 joined channels per server"));
            return;
        }
        auto key = p->roomKey(room);
        if (!p->rooms.count(key) && p->request(405)) {
            p->joining.insert(std::move(key));
            p->send(400, room);
        }
    });
}

bool OpenNapSession::leaveRoom(const std::string &room)
{
    return validToken(room) && impl->command([p = impl.get(), room] {
        auto key = p->roomKey(room);
        if (p->rooms.count(key) && p->request(401)) {
            p->leaving.insert(key);
            p->send(401, p->rooms.at(key));
        }
    });
}

bool OpenNapSession::sendMessage(const std::string &room, const std::string &message)
{
    return validToken(room) && printable(message) && impl->command([p = impl.get(), room, message] {
        if (const auto found = p->rooms.find(p->roomKey(room)); found != p->rooms.end())
            p->send(402, found->second + ' ' + message);
        else
            p->emit(NapEvent(Kind::Notice, room, {}, "Join the channel before sending"));
    });
}

bool OpenNapSession::sendPrivate(const std::string &peer, const std::string &message)
{
    return validToken(peer) && printable(message) && impl->command([p = impl.get(), peer, message] {
        p->send(205, peer + ' ' + message);
        NapEvent sent(Kind::PrivateMessage, peer, p->login.username, message);
        sent.flag = true;
        p->emit(std::move(sent));
    });
}

bool OpenNapSession::watch(const std::string &peer, bool enabled)
{
    return validToken(peer) && impl->command([p = impl.get(), peer, enabled] {
        auto &watches = p->login.watches;
        const auto found = std::find_if(watches.begin(), watches.end(),
            [&peer](const auto &entry) { return lower(entry) == lower(peer); });
        if (enabled && found == watches.end() && watches.size() < 128)
            watches.push_back(peer);
        if (!enabled && found != watches.end())
            watches.erase(found);
        p->send(enabled ? 207 : 303, peer);
    });
}

bool OpenNapSession::findSources(const std::string &legacyHash, std::uint64_t size)
{
    return validToken(legacyHash) &&
        impl->command([p = impl.get(), legacyHash, size] {
            if (p->request(217)) {
                p->sourceCount = 0;
                p->send(215, legacyHash + ' ' + std::to_string(size));
            }
        });
}

bool OpenNapSession::startDownload(std::int64_t groupId)
{
    return groupId > 0 && impl->command([p = impl.get(), groupId] { p->startDownload(groupId, false); });
}

bool OpenNapSession::startPushDownload(std::int64_t groupId)
{
    return groupId > 0 && impl->command([p = impl.get(), groupId] { p->startDownload(groupId, true); });
}

void OpenNapSession::cancelDownload(std::int64_t groupId)
{
    impl->post([p = impl.get(), groupId] {
        if (const auto found = p->downloads.find(groupId); found != p->downloads.end()) {
            const auto active = found->second.engine;
            active->cancel();
        } else {
            p->changeInactiveDownload(groupId, TransferState::Cancelled);
        }
    });
}

bool OpenNapSession::publishLibrary(std::vector<SharedFile> files, std::uint64_t largest)
{
    if (files.size() > maxAnnounced)
        return false;
    return impl->command([p = impl.get(), files = std::move(files), largest]() mutable { p->publish(std::move(files), largest); });
}

bool OpenNapSession::publishLibrary(std::shared_ptr<const ShareIndex> library, std::size_t limit, std::uint64_t largest)
{
    return library && impl->command([p = impl.get(), library = std::move(library), limit = std::min(limit, maxAnnounced), largest] {
        try {
            p->publish(library->openNapFiles(limit, largest), largest);
        } catch (const std::exception &error) {
            p->emit(NapEvent(Kind::Notice, {}, {}, "The shared files could not be announced: " + std::string(error.what())));
        }
    });
}

std::size_t OpenNapSession::announcedFiles() const { return impl->onServer; }

bool OpenNapSession::unpublishLibrary()
{
    return impl->command([p = impl.get()] {
        if (p->serving) {
            p->serving->unpublish();
            p->onServer = 0;
            p->emit(NapEvent(Kind::Notice, {}, {}, "Library unpublished on this session"));
        }
    });
}

void OpenNapSession::cancelUpload(std::uint64_t transferId)
{
    impl->post([p = impl.get(), transferId] {
        if (p->serving)
            p->serving->cancelUpload(transferId);
    });
}

void OpenNapSession::startUpload(std::uint64_t transferId)
{
    impl->post([p = impl.get(), transferId] {
        if (p->serving)
            p->serving->startUpload(transferId);
    });
}

void OpenNapSession::setTransferPreferences(const TransferPreferences &preferences)
{
    impl->post([p = impl.get(), preferences] {
        p->limits = preferences;
        if (p->serving)
            p->serving->setLimits(preferences);
        if (p->online)
            p->advanceDownloads();
    });
}

void OpenNapSession::setDataPort(std::shared_ptr<DataPort> port)
{
    impl->post([p = impl.get(), port = std::move(port)] {
        const std::uint16_t announce = port ? port->advertised() : 0;
        if (p->port == port) { // A router can give the same port another number outside.
            if (std::exchange(p->announced, announce) != announce && p->online)
                p->send(703, std::to_string(announce));
            return;
        }
        p->announced = announce;
        for (auto &[id, item] : p->downloads)
            p->forget(item);
        p->port = port;
        if (p->serving)
            p->serving->setPort(port);
        if (p->online)
            p->send(703, std::to_string(announce));
    });
}

void OpenNapSession::setRules(std::shared_ptr<const WpnBlocklist> rules)
{
    impl->post([p = impl.get(), rules = std::move(rules)] { p->rules = rules; });
}

void OpenNapSession::setRefused(std::vector<std::string> users)
{
    impl->post([p = impl.get(), users = std::move(users)] {
        p->refused.clear();
        for (const auto &user : users)
            p->refused.insert(lower(user));
    });
}

bool OpenNapSession::whois(const std::string &peer)
{
    return validToken(peer) && impl->command([p = impl.get(), peer] { p->send(603, peer); });
}

bool OpenNapSession::sendAction(const std::string &room, const std::string &message)
{
    return validToken(room) && validQuoted(message) && impl->command([p = impl.get(), room, message] {
        if (const auto found = p->rooms.find(p->roomKey(room)); found != p->rooms.end())
            p->send(824, found->second + " \"" + message + '"');
    });
}

void OpenNapSession::pauseDownload(std::int64_t groupId)
{
    impl->post([p = impl.get(), groupId] {
        std::vector<std::shared_ptr<NapDownload>> chosen;
        for (const auto &[id, item] : p->downloads)
            if (!groupId || id == groupId)
                chosen.push_back(item.engine);
        for (const auto &item : chosen)
            item->pause("Paused");
        if (chosen.empty())
            p->changeInactiveDownload(groupId, TransferState::Paused);
    });
}

} // namespace ironmx
