#include "nap_serving.h"
#include "ironmx/traffic.h"

#include <asio.hpp>
#include <algorithm>
#include <charconv>
#include <deque>
#include <fstream>
#include <map>

namespace ironmx {
namespace {

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
using asio::ip::tcp;

constexpr auto legacyPlaceholder = "00000000000000000000000000000000";

std::string lower(std::string value)
{
    for (auto &c : value)
        if (c >= 'A' && c <= 'Z')
            c += 'a' - 'A';
    return value;
}

std::string quotedPath(const std::string &path) { return "\"" + path + "\""; }

class RequestReader : public std::enable_shared_from_this<RequestReader> {
public:
    RequestReader(asio::io_context &io, std::shared_ptr<net::TcpStream> stream, bool numberOnly,
                  std::function<void(std::optional<NapDataRequest>)> completion)
        : socket(std::move(stream)), deadline(io), idle(io), done(std::move(completion)),
          state(numberOnly ? State::Digits : State::Nickname) {}

    void start(std::chrono::milliseconds timeout)
    {
        deadline.expires_after(timeout);
        deadline.async_wait([self = shared_from_this()](std::error_code error) {
            if (!error)
                self->finish(false);
        });
        read();
    }

private:
    enum class State { Nickname, QuotedNick, AfterNick, BeforePath, Path, AfterPath, Digits };
    std::shared_ptr<net::TcpStream> socket;
    asio::steady_timer deadline, idle;
    std::function<void(std::optional<NapDataRequest>)> done;
    State state;
    NapDataRequest request;
    std::string digits;
    char byte = 0;
    bool stopped = false, quiet = false;

    void read()
    {
        socket->read(&byte, 1, true, [self = shared_from_this()](std::error_code error, std::size_t) {
            if (self->stopped)
                return;
            if (error) {
                self->finish(self->quiet && error == asio::error::operation_aborted);
                return;
            }
            self->quiet = false;
            if (self->accept())
                self->read();
            else if (!self->stopped)
                self->finish(false);
        });
    }

    bool accept()
    {
        switch (state) {
        case State::Nickname:
            if (byte == '"' && request.nickname.empty())
                state = State::QuotedNick;
            else if (byte == ' ')
                state = State::BeforePath;
            else if (!appendNickname())
                return false;
            break;
        case State::QuotedNick:
            if (byte == '"')
                state = State::AfterNick;
            else if (!appendNickname())
                return false;
            break;
        case State::AfterNick:
            if (byte != ' ')
                return false;
            state = State::BeforePath;
            break;
        case State::BeforePath:
            if (byte != '"' || !OpenNapSession::validToken(request.nickname))
                return false;
            state = State::Path;
            break;
        case State::Path:
            if (byte == '"')
                state = State::AfterPath;
            else if (static_cast<unsigned char>(byte) >= 32 && byte != 127 && request.file.size() < 512)
                request.file.push_back(byte);
            else
                return false;
            break;
        case State::AfterPath:
            if (byte != ' ' || request.file.empty())
                return false;
            state = State::Digits;
            break;
        case State::Digits:
            if (byte == '\n' || byte == '\0') {
                finish(true);
                return false;
            }
            if (byte < '0' || byte > '9' || digits.size() >= 19)
                return false;
            digits.push_back(byte);
            idle.expires_after(100ms);
            idle.async_wait([self = shared_from_this()](std::error_code error) {
                if (!error && !self->stopped) {
                    self->quiet = true;
                    self->socket->cancelIO();
                }
            });
            break;
        }
        return true;
    }

    bool appendNickname()
    {
        if (byte <= 32 || byte >= 127 || byte == '"' || request.nickname.size() >= 128)
            return false;
        request.nickname.push_back(byte);
        return true;
    }

    void finish(bool valid)
    {
        if (stopped)
            return;
        stopped = true;
        deadline.cancel();
        idle.cancel();
        const auto result = std::from_chars(digits.data(), digits.data() + digits.size(), request.number);
        auto callback = std::move(done);
        if (!valid || result.ec != std::errc{} || request.number > static_cast<std::uint64_t>(INT64_MAX)) {
            socket->close();
            callback(std::nullopt);
        } else {
            callback(std::move(request));
        }
    }
};

struct UploadTicket {
    std::string peer, path, ip;
    unsigned port = 0;
    std::uint64_t id = 0;
    std::uint64_t expected = 0; // Our data-port ticket.
    Clock::time_point expires;
};

class Upload : public std::enable_shared_from_this<Upload> {
public:
    using Update = std::function<void(TransferState, std::uint64_t, std::uint64_t)>;

    Upload(asio::io_context &io, SharedFile file, std::shared_ptr<net::TcpStream> socket,
           std::chrono::milliseconds timeout, Update update)
        : io(io), file(std::move(file)), socket(std::move(socket)), timeout(timeout),
          update(std::move(update)), timer(io), pace(io) {}

    void direct(std::uint64_t offset)
    {
        if (!prepare(offset))
            return;
        write(std::to_string(file.size), [self = shared_from_this()] { self->begin(); });
    }

    void push(const UploadTicket &ticket, const std::string &nick)
    {
        deadline();
        socket->dial(ticket.ip, ticket.port, ticket.ip.rfind("127.", 0) == 0, [self = shared_from_this(), nick](std::error_code error) {
            if (self->ended)
                return;
            if (error) {
                self->finish(TransferState::Failed);
                return;
            }
            self->socket->read(&self->greeting, 1, true, [self, nick](std::error_code result, std::size_t) {
                if (self->ended)
                    return;
                if (result || self->greeting != '1') {
                    self->finish(TransferState::Failed);
                    return;
                }
                self->write("SEND", [self, nick] {
                    self->write(nick + ' ' + quotedPath(self->file.wireName) + ' ' + std::to_string(self->file.size),
                        [self] {
                            readNapDataRequest(self->io, self->socket, true, self->timeout,
                                [self](std::optional<NapDataRequest> request) {
                                    if (!request || self->ended) {
                                        self->finish(TransferState::Failed);
                                        return;
                                    }
                                    if (self->prepare(request->number))
                                        self->begin();
                                });
                        });
                });
            });
        });
    }

    void finish(TransferState state)
    {
        if (ended)
            return;
        ended = true;
        timer.cancel();
        pace.cancel();
        socket->close();
        auto keep = shared_from_this();
        auto report = std::move(update);
        report(state, offset, speed());
    }

private:
    asio::io_context &io;
    SharedFile file;
    std::shared_ptr<net::TcpStream> socket;
    std::chrono::milliseconds timeout;
    Update update;
    asio::steady_timer timer, pace;
    std::ifstream input;
    std::uint64_t offset = 0, sent = 0;
    Clock::time_point started, lastUpdate;
    char greeting = 0;
    bool ended = false;

    bool prepare(std::uint64_t wanted)
    {
        if (wanted > file.size || !sharedFileUnchanged(file)) {
            finish(TransferState::Mismatch);
            return false;
        }
        input.open(file.path, std::ios::binary);
        if (!input || !input.seekg(static_cast<std::streamoff>(wanted))) {
            finish(TransferState::Failed);
            return false;
        }
        offset = wanted;
        return true;
    }

    void deadline()
    {
        timer.expires_after(timeout);
        timer.async_wait([self = shared_from_this()](std::error_code error) {
            if (!error)
                self->finish(TransferState::Failed);
        });
    }

    void write(std::string bytes, std::function<void()> complete)
    {
        deadline();
        socket->write(std::move(bytes),
            [self = shared_from_this(), complete = std::move(complete)](std::error_code error, std::size_t) {
                if (self->ended)
                    return;
                if (error)
                    self->finish(TransferState::Failed);
                else
                    complete();
            });
    }

    std::uint64_t speed() const
    {
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started).count();
        return started == Clock::time_point{} || ms <= 0 ? 0 : sent * 1000 / static_cast<std::uint64_t>(ms);
    }

    void begin()
    {
        started = lastUpdate = Clock::now();
        update(TransferState::Sending, offset, 0);
        next();
    }

    void next()
    {
        if (offset == file.size) {
            finish(TransferState::Complete);
            return;
        }
        const auto count = trafficChunk(true, static_cast<std::size_t>(file.size - offset));
        timer.cancel();
        pace.expires_after(trafficDelay(true, count));
        pace.async_wait([self = shared_from_this(), count](std::error_code error) {
            if (error || self->ended)
                return;
            std::string bytes(count, '\0');
            if (!self->input.read(bytes.data(), static_cast<std::streamsize>(count))) {
                self->finish(TransferState::Mismatch);
                return;
            }
            self->write(std::move(bytes), [self, count] {
                countTraffic(Traffic::OpenNapUpload, count);
                self->offset += count;
                self->sent += count;
                if (Clock::now() - self->lastUpdate >= 500ms) {
                    self->lastUpdate = Clock::now();
                    self->update(TransferState::Sending, self->offset, self->speed());
                }
                self->next();
            });
        });
    }
};

} // namespace

void readNapDataRequest(asio::io_context &io, std::shared_ptr<net::TcpStream> socket, bool numberOnly,
                        std::chrono::milliseconds timeout,
                        std::function<void(std::optional<NapDataRequest>)> done)
{
    std::make_shared<RequestReader>(io, std::move(socket), numberOnly, std::move(done))->start(timeout);
}

struct NapServing::Impl : std::enable_shared_from_this<NapServing::Impl> {
    struct Active {
        UploadTicket ticket;
        std::shared_ptr<Upload> upload; // Empty while waiting for the downloader.
    };

    asio::io_context &io;
    WireSend wire;
    std::function<void(NapEvent)> events;
    std::shared_ptr<DataPort> port;
    asio::steady_timer expiry, publishingTimer;
    struct Announced { SharedFile file; std::uint64_t place = 0; };
    std::map<std::string, Announced> files;
    std::uint64_t place = 0;
    std::size_t most = maxAnnounced;
    std::deque<UploadTicket> queue;
    std::map<std::uint64_t, Active> active;
    std::deque<std::pair<std::uint16_t, std::string>> publishing;
    std::string nickname;
    std::chrono::milliseconds timeout{12000};
    TransferPreferences limits;
    std::uint64_t nextId = 0;
    bool running = true;

    Impl(asio::io_context &context, WireSend send, std::function<void(NapEvent)> receive)
        : io(context), wire(std::move(send)), events(std::move(receive)), expiry(context), publishingTimer(context) {}

    void event(const UploadTicket &ticket, TransferState state, std::uint64_t bytes = 0, std::uint64_t rate = 0)
    {
        NapEvent result(NapEvent::Kind::Upload, ticket.path, ticket.peer);
        result.transferId = ticket.id;
        result.transferState = state;
        result.count = bytes;
        if (const auto file = files.find(ticket.path); file != files.end())
            result.totalBytes = file->second.file.size;
        result.bytesPerSecond = rate;
        events(std::move(result));
    }

    unsigned held(const std::string &peer) const
    {
        const auto key = lower(peer);
        unsigned count = 0;
        for (const auto &[id, item] : active)
            count += lower(item.ticket.peer) == key;
        return count;
    }

    void forget(UploadTicket &ticket)
    {
        if (ticket.expected && port)
            port->forget(ticket.expected);
        ticket.expected = 0;
    }

    void end(std::uint64_t id, TransferState state, std::uint64_t bytes = 0, std::uint64_t rate = 0)
    {
        const auto found = active.find(id);
        if (found == active.end())
            return;
        forget(found->second.ticket);
        event(found->second.ticket, state, bytes, rate);
        active.erase(found);
        advance();
    }

    // Tell the downloader to come, and expect exactly that user and file.
    void accept(UploadTicket ticket)
    {
        ticket.expires = Clock::now() + std::chrono::seconds(90);
        const auto id = ticket.id;
        if (port)
            ticket.expected = port->expect(DataPort::Network::OpenNap, DataPort::Direction::Get, ticket.peer, ticket.path,
                [self = weak_from_this(), context = &io, id](NativeSocket native) {
                    asio::post(*context, [self, id, native] {
                        if (auto item = self.lock())
                            item->arrived(id, native);
                        else
                            closeNativeSocket(native);
                    });
                });
        wire(608, ticket.peer + ' ' + quotedPath(ticket.path));
        event(ticket, TransferState::Connecting);
        active.emplace(id, Active{std::move(ticket), {}});
        expire();
    }

    void arrived(std::uint64_t id, NativeSocket native)
    {
        auto stream = net::adoptNativeSocket(io, native);
        const auto found = active.find(id);
        if (!stream || found == active.end() || found->second.upload) {
            if (stream)
                stream->close();
            return;
        }
        found->second.ticket.expected = 0;
        auto upload = prepare(found->second, stream);
        readNapDataRequest(io, stream, true, timeout, [upload](std::optional<NapDataRequest> request) {
            if (request)
                upload->direct(request->number);
            else
                upload->finish(TransferState::Failed);
        });
    }

    std::shared_ptr<Upload> prepare(Active &item, std::shared_ptr<net::TcpStream> socket)
    {
        const auto id = item.ticket.id;
        item.upload = std::make_shared<Upload>(io, files.at(item.ticket.path).file, std::move(socket), timeout,
            [self = shared_from_this(), id, announced = false]
            (TransferState state, std::uint64_t bytes, std::uint64_t rate) mutable {
                if (state == TransferState::Sending && !announced) {
                    announced = true;
                    self->wire(220, {});
                }
                if (state == TransferState::Sending) {
                    if (const auto found = self->active.find(id); found != self->active.end())
                        self->event(found->second.ticket, state, bytes, rate);
                    return;
                }
                if (announced)
                    self->wire(221, {});
                self->end(id, state, bytes, rate);
            });
        return item.upload;
    }

    void expire()
    {
        auto next = Clock::time_point::max();
        for (const auto &[id, item] : active)
            if (!item.upload)
                next = std::min(next, item.ticket.expires);
        expiry.cancel();
        if (next == Clock::time_point::max())
            return;
        expiry.expires_at(next);
        expiry.async_wait([self = shared_from_this()](std::error_code error) {
            if (error)
                return;
            std::vector<std::uint64_t> late;
            for (const auto &[id, item] : self->active)
                if (!item.upload && Clock::now() >= item.ticket.expires)
                    late.push_back(id);
            for (const auto id : late)
                self->end(id, TransferState::Failed);
            self->expire();
        });
    }

    void advance()
    {
        while (running && !queue.empty() && active.size() < limits.uploads) {
            const auto next = std::find_if(queue.begin(), queue.end(),
                [this](const auto &ticket) { return held(ticket.peer) < limits.perUser; });
            if (next == queue.end())
                return;
            auto ticket = std::move(*next);
            queue.erase(next);
            accept(std::move(ticket));
        }
    }

    void offer(std::string peer, std::string path, std::string ip, unsigned remote)
    {
        const auto file = files.find(path);
        if (file == files.end() || !sharedFileUnchanged(file->second.file))
            return;
        const auto key = lower(peer);
        const auto same = [&](const UploadTicket &ticket) { return lower(ticket.peer) == key && ticket.path == path; };
        if (remote) {
            // OpenNap 0.44 emits 607 first for push too. Only after our 608
            // does it send 501 with the downloader's listening endpoint.
            for (auto &[id, item] : active)
                if (!item.upload && same(item.ticket)) {
                    forget(item.ticket);
                    item.ticket.ip = std::move(ip);
                    item.ticket.port = remote;
                    const auto ticket = item.ticket;
                    prepare(item, net::makeTcpStream(io))->push(ticket, nickname);
                    return;
                }
            return;
        }
        for (const auto &[id, item] : active)
            if (same(item.ticket)) {
                if (!item.upload) // Asked again before connecting, so answer again.
                    wire(608, peer + ' ' + quotedPath(path));
                return;
            }
        const auto waiting = std::count_if(queue.begin(), queue.end(), [&](const auto &item) { return lower(item.peer) == key; });
        if (std::any_of(queue.begin(), queue.end(), same))
            return;
        const bool open = active.size() < limits.uploads && queue.empty() && held(peer) < limits.perUser;
        if (!open && (held(peer) + waiting >= limits.perUser || queue.size() >= limits.queueLimit || !limits.uploads)) {
            wire(619, peer + ' ' + quotedPath(path) + ' ' + std::to_string(limits.perUser));
            return;
        }
        queue.push_back({std::move(peer), std::move(path), {}, 0, ++nextId, 0, {}});
        event(queue.back(), TransferState::Queued);
        advance();
    }

    void publishNext()
    {
        if (publishing.empty() || !running)
            return;
        // Yield between small bursts to preserve the server/control buffer.
        for (unsigned i = 0; i < 8 && !publishing.empty(); ++i) {
            wire(publishing.front().first, std::move(publishing.front().second));
            publishing.pop_front();
        }
        if (!publishing.empty()) {
            publishingTimer.expires_after(100ms);
            publishingTimer.async_wait([self = shared_from_this()](std::error_code error) {
                if (!error)
                    self->publishNext();
            });
        }
    }

    // Nobody can have this file any longer.
    void withdraw(const std::string &path)
    {
        for (auto it = queue.begin(); it != queue.end();) {
            if (it->path != path) {
                ++it;
                continue;
            }
            event(*it, TransferState::Cancelled);
            it = queue.erase(it);
        }
        std::vector<std::uint64_t> waiting;
        std::vector<std::shared_ptr<Upload>> uploads;
        for (const auto &[id, item] : active)
            if (item.ticket.path == path)
                item.upload ? uploads.push_back(item.upload) : waiting.push_back(id);
        for (const auto id : waiting)
            end(id, TransferState::Cancelled);
        for (const auto &upload : uploads)
            upload->finish(TransferState::Cancelled);
        files.erase(path);
    }

    void clearShares()
    {
        publishingTimer.cancel();
        publishing.clear();
        for (const auto &ticket : std::exchange(queue, {}))
            event(ticket, TransferState::Cancelled);
        std::vector<std::shared_ptr<Upload>> uploads;
        std::vector<std::uint64_t> waiting;
        for (const auto &[id, item] : active)
            if (item.upload)
                uploads.push_back(item.upload);
            else
                waiting.push_back(id);
        for (const auto id : waiting)
            end(id, TransferState::Cancelled);
        for (const auto &upload : uploads)
            upload->finish(TransferState::Cancelled);
        expiry.cancel();
        files.clear();
    }
};

NapServing::NapServing(asio::io_context &io, WireSend wire, std::function<void(NapEvent)> events)
    : impl(std::make_shared<Impl>(io, std::move(wire), std::move(events))) {}

NapServing::~NapServing()
{
    impl->running = false;
    impl->clearShares();
}

void NapServing::setPort(std::shared_ptr<DataPort> port)
{
    for (auto &[id, item] : impl->active)
        impl->forget(item.ticket);
    impl->port = std::move(port);
}

bool NapServing::publish(std::vector<SharedFile> files, std::uint64_t largest)
{
    auto &p = *impl;
    std::map<std::string, SharedFile *> next;
    std::vector<SharedFile *> order;
    for (auto &file : files) {
        if (order.size() == p.most)
            break;
        if (file.wireName.find_first_of("\"\r\n") != std::string::npos || file.wireName.size() > 512 ||
            !file.size || file.size > largest || !next.emplace(file.wireName, &file).second)
            continue;
        order.push_back(&file);
    }
    std::vector<std::string> gone;
    for (const auto &[path, old] : p.files) {
        const auto now = next.find(path);
        if (now == next.end() || now->second->size != old.file.size || now->second->modified != old.file.modified)
            gone.push_back(path);
    }
    for (const auto &path : gone) {
        p.withdraw(path);
        p.publishing.emplace_back(102, path); // The known server finds it only without quotes.
    }
    for (auto *file : order) {
        const auto path = file->wireName;
        const auto [entry, added] = p.files.try_emplace(path);
        entry->second.file = std::move(*file);
        if (!added)
            continue;
        entry->second.place = ++p.place;
        const auto &published = entry->second.file;
        p.publishing.emplace_back(100, quotedPath(path) + ' ' + legacyPlaceholder + ' ' +
                                       std::to_string(published.size) + ' ' + std::to_string(published.media.bitrate) + ' ' +
                                       std::to_string(published.media.frequency) + ' ' + std::to_string(published.media.seconds));
    }
    p.publishNext();
    return !p.files.empty();
}

void NapServing::setMost(std::size_t files)
{
    auto &p = *impl;
    if (files >= p.most)
        return;
    p.most = files;
    // The server refused the later ones, so nothing has to be withdrawn.
    p.publishing.erase(std::remove_if(p.publishing.begin(), p.publishing.end(), [](const auto &item) { return item.first == 100; }), p.publishing.end());
    std::vector<std::pair<std::uint64_t, std::string>> places;
    for (const auto &[path, file] : p.files)
        places.emplace_back(file.place, path);
    std::sort(places.begin(), places.end());
    for (auto i = files; i < places.size(); ++i)
        p.withdraw(places[i].second);
}

std::size_t NapServing::announced() const { return impl->files.size(); }

void NapServing::unpublish()
{
    impl->wire(110, {});
    impl->clearShares();
}

void NapServing::offer(std::string peer, std::string path, std::string ip, unsigned port)
{
    impl->offer(std::move(peer), std::move(path), std::move(ip), port);
}

void NapServing::startUpload(std::uint64_t transferId)
{
    const auto found = std::find_if(impl->queue.begin(), impl->queue.end(),
        [transferId](const auto &item) { return item.id == transferId; });
    if (found == impl->queue.end())
        return;
    auto ticket = std::move(*found);
    impl->queue.erase(found);
    impl->accept(std::move(ticket));
}

void NapServing::cancelUpload(std::uint64_t transferId)
{
    const auto found = std::find_if(impl->queue.begin(), impl->queue.end(),
        [transferId](const auto &item) { return !transferId || item.id == transferId; });
    if (found != impl->queue.end()) {
        impl->event(*found, TransferState::Cancelled);
        impl->queue.erase(found);
        return;
    }
    for (const auto &[id, item] : impl->active)
        if (!transferId || id == transferId) {
            if (const auto upload = item.upload)
                upload->finish(TransferState::Cancelled);
            else
                impl->end(id, TransferState::Cancelled);
            return;
        }
}

void NapServing::setLimits(const TransferPreferences &limits)
{
    impl->limits = limits;
    impl->advance();
}

void NapServing::setIdentity(std::string username, std::chrono::milliseconds timeout)
{
    impl->nickname = std::move(username);
    impl->timeout = timeout;
}

} // namespace ironmx
