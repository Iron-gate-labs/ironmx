// WinPy Transfers.py data-socket layouts adapted by Iron Gate Labs, 2026.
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

#include "ironmx/wpn_transfer.h"
#include "ironmx/wpn_secondary.h"
#include "ironmx/wpn_identity.h"
#include "ironmx/settings.h"
#include "ironmx/traffic.h"
#include "tcp_stream.h"

#include <asio.hpp>
#include <openssl/evp.h>

#include <algorithm>
#include <chrono>
#include <deque>
#include <fstream>
#include <condition_variable>
#include <future>
#include <mutex>
#include <map>
#include <set>
#include <thread>
#include <utility>

namespace ironmx {
namespace {

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;
using asio::ip::tcp;
using namespace std::chrono_literals;

constexpr std::uint64_t blockSize = 2040;
constexpr std::uint64_t maxUploadBlock = 65536;
// Requests waiting at one peer. One until it has answered, then as many as keep
// its line busy for about a second and a half, up to half a megabyte.
constexpr std::size_t maxWaiting = 256;

struct Mismatch : std::runtime_error { using std::runtime_error::runtime_error; };

bool validWire(std::string_view value, bool token)
{
    return !value.empty() && value.size() <= (token ? 96u : 2048u) &&
        std::all_of(value.begin(), value.end(), [token](unsigned char c) {
            return c >= 32 && c != 127 && c != '"' && (!token || c > 32);
        });
}

void validate(const Endpoint &endpoint, bool listener)
{
    if ((endpoint.host != "127.0.0.1" && endpoint.host != "localhost") ||
        (!listener && !endpoint.port) || endpoint.encryption != EncryptionPolicy::AllowUnencrypted)
        throw std::invalid_argument("A consented IPv4 loopback WPN endpoint is required");
}

std::string header(ByteRange range)
{
    std::string result;
    for (auto value : {range.begin, range.end})
        for (unsigned i = 0; i < 4; ++i)
            result.push_back(static_cast<char>((value >> (8 * i)) & 255));
    return result;
}

ByteRange decode(std::string_view bytes)
{
    ByteRange range;
    for (unsigned i = 0; i < 4; ++i) {
        range.begin |= static_cast<std::uint64_t>(static_cast<unsigned char>(bytes[i])) << (i * 8);
        range.end |= static_cast<std::uint64_t>(static_cast<unsigned char>(bytes[i + 4])) << (i * 8);
    }
    return range;
}

class Pacer {
public:
    explicit Pacer(unsigned kib) : limit(kib) {}

    void wait(std::size_t bytes, const std::atomic<bool> &cancel)
    {
        if (!limit)
            return;
        Clock::time_point due;
        {
            std::lock_guard lock(mutex);
            const auto duration = std::chrono::duration<double>(bytes / (limit * 1024.0));
            reserved = std::max(reserved, Clock::now()) + std::chrono::duration_cast<Clock::duration>(duration);
            due = reserved;
        }
        while (!cancel && Clock::now() < due)
            std::this_thread::sleep_until(std::min(due, Clock::now() + 40ms));
    }

private:
    unsigned limit;
    std::mutex mutex;
    Clock::time_point reserved;
};

class Wire {
public:
    explicit Wire(const std::atomic<bool> &cancel) : cancel(cancel) {}

    void dial(const Endpoint &endpoint, bool approved = false)
    {
        const bool external = approved && publicWpnDataRoute(endpoint);
        if (!external)
            validate(endpoint, false);
        stream = net::makeTcpStream(io);
        wait([&](auto done) {
            stream->dial(endpoint.host, endpoint.port, !external, [done](std::error_code error) { done(error); });
        }, [&] { stream->close(); });
    }

    void adopt(NativeSocket native)
    {
        tcp::socket socket(io);
        std::error_code error;
        socket.assign(tcp::v4(), static_cast<tcp::socket::native_handle_type>(native), error);
        if (error) {
            closeNativeSocket(native);
            throw std::runtime_error("Could not take over the incoming WPN connection");
        }
        stream = net::adoptTcpStream(io, std::move(socket));
    }

    // False only when the end of the stream is allowed and was reached.
    bool read(std::string &buffer, bool eofAllowed = false)
    {
        while (input.size() - used < buffer.size()) {
            input.erase(0, used);
            used = 0;
            const auto have = input.size();
            input.resize(have + 65536);
            std::size_t got = 0;
            const bool more = wait([&](auto done) {
                stream->read(input.data() + have, 65536, false, [done, &got](std::error_code error, std::size_t count) {
                    got = count;
                    done(count ? std::error_code{} : error);
                });
            }, [&] { stream->close(); }, eofAllowed);
            input.resize(have + got);
            if (!more)
                return false;
        }
        buffer.assign(input, used, buffer.size());
        used += buffer.size();
        return true;
    }

    bool readable() const { return used < input.size() || stream->readable(); }

    void unread(std::string_view bytes) { input.replace(0, used, bytes); used = 0; }

    void write(std::string data)
    {
        wait([&](auto done) {
            stream->write(std::move(data), [done](std::error_code error, std::size_t) { done(error); });
        }, [&] { stream->close(); });
    }

    void expect(std::string_view expected, const char *message, bool mismatch = false)
    {
        std::string actual(expected.size(), '\0');
        read(actual);
        if (actual != expected) {
            if (mismatch)
                throw Mismatch(message);
            throw std::runtime_error(message);
        }
    }

    // A peer may pause between ranges, so waiting for its next request is longer.
    std::chrono::seconds limit{12};

private:
    asio::io_context io;
    std::shared_ptr<net::TcpStream> stream;
    const std::atomic<bool> &cancel;
    std::string input; // Received, and from "used" on not yet read.
    std::size_t used = 0;

    template<class Start, class Close>
    bool wait(Start start, Close close, bool eofAllowed = false)
    {
        if (cancel)
            throw std::runtime_error("Transfer cancelled");
        io.restart();
        asio::steady_timer timer(io);
        const auto deadline = Clock::now() + limit;
        std::error_code result;
        bool expired = false, finished = false;
        std::function<void(std::error_code)> tick;
        tick = [&](std::error_code error) {
            // The timer may already be due when the operation ends. Cancelling
            // it is then too late, and waiting on would hang the connection.
            if (error || finished)
                return;
            if (cancel || Clock::now() >= deadline) {
                expired = true;
                close();
                return;
            }
            timer.expires_after(50ms);
            timer.async_wait(tick);
        };
        timer.expires_after(50ms);
        timer.async_wait(tick);
        start([&](std::error_code error) {
            result = error;
            finished = true;
            timer.cancel();
        });
        io.run();
        if (expired)
            throw std::runtime_error(cancel ? "Transfer cancelled" : "Connection timed out");
        if (eofAllowed && result == asio::error::eof)
            return false;
        if (result)
            throw std::runtime_error(result == asio::error::connection_refused ? "Connection refused" :
                                     result == asio::error::connection_reset ? "Connection reset by peer" :
                                     result == asio::error::eof || result == asio::error::broken_pipe ? "Disconnected" : "Connection failed: " + result.message());
        return true;
    }
};

std::string sha256(const fs::path &file, const std::atomic<bool> &cancel)
{
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> context(EVP_MD_CTX_new(), EVP_MD_CTX_free);
    if (!context || EVP_DigestInit_ex(context.get(), EVP_sha256(), nullptr) != 1)
        throw std::runtime_error("Could not initialise SHA-256");
    std::ifstream input(file, std::ios::binary);
    std::array<char, 65536> buffer{};
    while (input.read(buffer.data(), buffer.size()) || input.gcount()) {
        if (cancel)
            return {};
        if (EVP_DigestUpdate(context.get(), buffer.data(), static_cast<std::size_t>(input.gcount())) != 1)
            throw std::runtime_error("Could not calculate SHA-256");
    }
    unsigned char digest[32];
    unsigned length = 0;
    if (!input.eof() || input.bad() || EVP_DigestFinal_ex(context.get(), digest, &length) != 1 || length != sizeof digest)
        throw std::runtime_error("Could not verify the completed file");
    constexpr std::string_view hex = "0123456789abcdef";
    std::string result;
    for (const auto byte : digest) {
        result += hex[byte >> 4];
        result += hex[byte & 15];
    }
    return result;
}

void pace(bool uploading, std::size_t bytes, const std::atomic<bool> &cancel)
{
    const auto due = Clock::now() + trafficDelay(uploading, bytes);
    while (!cancel && Clock::now() < due)
        std::this_thread::sleep_until(std::min(due, Clock::now() + 40ms));
}

bool upload(Wire &wire, const SharedFile &file, unsigned rate, const std::atomic<bool> &cancel,
            const WpnProgress &progress)
{
    std::ifstream input(file.path, std::ios::binary);
    if (!input || !sharedFileUnchanged(file))
        throw std::runtime_error("The shared file changed");
    Pacer pacer(rate);
    std::string request(8, '\0');
    std::uint64_t sent = 0;
    bool reachedEnd = false;
    while (true) {
        wire.limit = 60s;
        const bool more = wire.read(request, true);
        wire.limit = 30s;
        if (!more)
            return reachedEnd;
        auto range = decode(request);
        if (range.end < range.begin || range.end - range.begin > maxUploadBlock)
            throw std::runtime_error("Invalid WPN upload range");
        range.begin = std::min(range.begin, file.size);
        range.end = std::min(range.end, file.size);
        if (range.begin == range.end) {
            wire.write(header(range));
            return reachedEnd || range.end == file.size;
        }
        std::string block(static_cast<std::size_t>(range.end - range.begin), '\0');
        input.seekg(static_cast<std::streamoff>(range.begin));
        if (!sharedFileUnchanged(file) || !input.read(block.data(), static_cast<std::streamsize>(block.size())))
            throw std::runtime_error("The shared file changed");
        pacer.wait(block.size(), cancel);
        pace(true, block.size(), cancel);
        wire.write(header(range) + block);
        countTraffic(Traffic::WinMxUpload, block.size());
        sent += block.size();
        reachedEnd = reachedEnd || range.end == file.size;
        if (progress)
            progress({0, TransferState::Sending, sent, file.size, range.end, "Sending"});
    }
}

void requireUpload(const SharedFile &file)
{
    if (!validWire(file.wireName, false) || !file.size || file.size > wpnSizeLimit || !sharedFileUnchanged(file))
        throw std::invalid_argument("WPN upload requires an unchanged, explicitly shared file");
}

// Wait on a loopback data port for one matching peer. Console use only.
NativeSocket awaitPeer(DataPort &port, DataPort::Direction direction, const std::string &user,
                       const std::string &file, const std::atomic<bool> &cancel)
{
    std::promise<NativeSocket> arrived;
    auto socket = arrived.get_future();
    const auto ticket = port.expect(DataPort::Network::WinMx, direction, user, file,
                                    [&arrived](NativeSocket value) { arrived.set_value(value); });
    const auto deadline = Clock::now() + 12s;
    while (!cancel && Clock::now() < deadline)
        if (socket.wait_for(40ms) == std::future_status::ready)
            return socket.get();
    port.forget(ticket);
    if (socket.wait_for(0ms) == std::future_status::ready)
        return socket.get();
    throw std::runtime_error(cancel ? "Transfer cancelled" : "The other user did not answer in time");
}

} // namespace

bool serveWpnSocket(NativeSocket socket, SharedFile file, unsigned outgoingKiB,
                    const std::atomic<bool> &cancel, WpnProgress progress)
{
    Wire wire(cancel);
    wire.adopt(socket);
    requireUpload(file);
    wire.write(std::to_string(file.size));
    return upload(wire, file, outgoingKiB, cancel, progress);
}

void serveWpnFile(Endpoint bind, std::string requester, SharedFile file, unsigned outgoingKiB,
                  const std::atomic<bool> &cancel, std::function<void(std::uint16_t)> listening, WpnProgress progress)
{
    validate(bind, true);
    if (!validWire(requester, true))
        throw std::invalid_argument("Invalid WPN requester");
    requireUpload(file);
    DataPort port(bind.port, true);
    if (listening)
        listening(port.port());
    const auto name = file.wireName;
    serveWpnSocket(awaitPeer(port, DataPort::Direction::Get, requester, name, cancel), std::move(file),
                   outgoingKiB, cancel, std::move(progress));
}

bool pushWpnFile(Endpoint peer, std::string uploader, SharedFile file, unsigned outgoingKiB,
                 const std::atomic<bool> &cancel, std::optional<Endpoint> approved, WpnProgress progress)
{
    if (approved && ((peer.host != "127.0.0.1" && !publicWpnDataRoute(peer)) || approved->host != peer.host || approved->port != peer.port))
        throw std::invalid_argument("WPN push destination changed");
    if (!validWire(uploader, true))
        throw std::invalid_argument("Invalid WPN uploader");
    requireUpload(file);
    Wire wire(cancel);
    wire.dial(peer, approved.has_value());
    wire.expect("1", "Invalid WPN push greeting");
    // The size follows the name. WinMXWorld's transport page and its capture show it.
    wire.write("SEND" + uploader + " \"" + file.wireName + "\" " + std::to_string(file.size));
    wire.expect("M", "Invalid WPN push mode");
    return upload(wire, file, outgoingKiB, cancel, progress);
}

namespace {

struct Lock {
    fs::path path;
    explicit Lock(const fs::path &value)
    {
        if (!fs::create_directory(value))
            throw std::runtime_error("The partial file is already in use");
        path = value;
    }
    ~Lock()
    {
        std::error_code ignored;
        fs::remove(path, ignored);
    }
};

std::vector<ByteRange> remaining(const TransferGroup &group)
{
    std::vector<ByteRange> result;
    std::uint64_t cursor = 0;
    for (const auto &range : group.completed) {
        if (range.begin < cursor || range.end <= range.begin || range.end > group.size)
            throw std::runtime_error("Invalid persisted WPN ranges");
        if (cursor < range.begin)
            result.push_back({cursor, range.begin});
        cursor = range.end;
    }
    if (cursor < group.size)
        result.push_back({cursor, group.size});
    return result;
}

// What one source is asking for: everything before "next" has been requested.
struct Claim {
    std::uint64_t next = 0, end = 0;
};

struct Run {
    Settings settings;
    const std::atomic<bool> &cancel;
    WpnProgress progress;
    Pacer pacer;
    std::mutex mutex;
    std::condition_variable changed;
    TransferEntry item;
    fs::path part, destination;
    std::fstream output;
    std::vector<ByteRange> gaps, written;
    std::vector<Claim *> claims;
    std::set<std::int64_t> failed;
    std::uint64_t chunk = blockSize;
    unsigned active = 0;

    Run(const fs::path &profile, const std::atomic<bool> &cancel, WpnProgress progress, unsigned rate)
        : settings(profile), cancel(cancel), progress(std::move(progress)), pacer(rate) {}

    void load(std::int64_t id)
    {
        auto list = settings.transferQueue();
        const auto found = std::find_if(list.begin(), list.end(), [id](const auto &row) { return row.group.id == id; });
        if (found == list.end() || found->sources.empty() || !found->group.size ||
            found->group.size > wpnSizeLimit || std::any_of(found->sources.begin(), found->sources.end(),
                [](const auto &source) { return source.identity.protocol != "wpn"; }))
            throw std::invalid_argument("Select a WPN file of a size that WinMX can transfer");
        item = std::move(*found);
    }

    void open(const fs::path &work)
    {
        part = work / "payload.partial";
        const auto type = fs::symlink_status(part);
        if (!fs::exists(type)) {
            if (!item.group.completed.empty())
                throw std::runtime_error("The recorded partial file is missing");
            std::ofstream create(part, std::ios::binary);
            if (!create)
                throw std::runtime_error("Could not create partial file");
        } else if (!fs::is_regular_file(type) || fs::hard_link_count(part) != 1 ||
                   fs::file_size(part) > item.group.size ||
                   (!item.group.completed.empty() && fs::file_size(part) < item.group.completed.back().end)) {
            throw std::runtime_error("The partial file does not match its checkpoints");
        }
        output.open(part, std::ios::in | std::ios::out | std::ios::binary);
        if (!output)
            throw std::runtime_error("Could not open partial file");
    }

    std::uint64_t completed() const
    {
        std::uint64_t total = 0;
        for (const auto &range : written)
            total += range.end - range.begin;
        return total;
    }

    // Callers hold the mutex.
    void report(std::int64_t id, TransferState state, ByteRange position, std::uint64_t bytes, std::string detail)
    {
        settings.updateWpnSource(item.group.id, id, state, position);
        if (progress)
            progress({id, state, bytes, item.group.size, completed(), std::move(detail)});
    }

    // Callers hold the mutex.
    bool take(Claim &own)
    {
        if (cancel)
            return false;
        if (!gaps.empty()) {
            auto &gap = gaps.front();
            own = {gap.begin, std::min(gap.end, gap.begin + chunk)};
            gap.begin = own.end;
            if (gap.begin == gap.end)
                gaps.erase(gaps.begin());
            return true;
        }
        // Nothing is left over, so take half of what the busiest source has not yet
        // asked for. Otherwise the slowest one would hold up the end of the file.
        const auto busiest = std::max_element(claims.begin(), claims.end(), [](const auto *a, const auto *b) {
            return a->end - a->next < b->end - b->next;
        });
        if (busiest == claims.end() || (*busiest)->end - (*busiest)->next < 16 * blockSize)
            return false;
        auto &other = **busiest;
        const auto middle = other.next + (other.end - other.next) / blockSize / 2 * blockSize;
        own = {middle, other.end};
        other.end = middle;
        return true;
    }

    // Callers hold the mutex.
    void giveBack(ByteRange range)
    {
        if (range.begin >= range.end)
            return;
        gaps.push_back(range);
        std::sort(gaps.begin(), gaps.end(), [](const auto &a, const auto &b) { return a.begin < b.begin; });
        std::vector<ByteRange> merged;
        for (const auto &gap : gaps)
            if (!merged.empty() && gap.begin <= merged.back().end)
                merged.back().end = std::max(merged.back().end, gap.end);
            else
                merged.push_back(gap);
        gaps = std::move(merged);
    }

    void remember(ByteRange range)
    {
        written.push_back(range);
        std::sort(written.begin(), written.end(), [](const auto &a, const auto &b) { return a.begin < b.begin; });
        std::vector<ByteRange> merged;
        for (const auto &item : written)
            if (!merged.empty() && item.begin <= merged.back().end)
                merged.back().end = std::max(merged.back().end, item.end);
            else
                merged.push_back(item);
        written = std::move(merged);
    }

    // One source, from connecting to its last block. Answers come in the order of
    // the requests, so several may be waiting at the peer.
    void download(const TransferSource &source, const WpnLink &link)
    {
        struct Request {
            ByteRange range;
            bool compare = false;  // Already saved. Checks that this peer has the same file.
            bool followed = false; // Sent together with an earlier request.
        };
        std::deque<Request> waiting;
        Claim own;
        ByteRange unsaved{}; // Written to the file, not yet recorded in the profile.
        std::uint64_t moved = 0;
        bool proven = false; // This peer has answered requests that were sent together.
        auto lastCheckpoint = Clock::now();
        // After a crash this much is fetched again. A large file on a fast line would otherwise
        // have to wait for the disk many times each second.
        const auto checkpointSize = std::clamp<std::uint64_t>(item.group.size / 128, 1024 * 1024, 16 * 1024 * 1024);

        // These four need the mutex.
        const auto checkpoint = [&] {
            if (unsaved.begin == unsaved.end)
                return;
            output.flush();
            if (!output) {
                output.clear();
                throw std::runtime_error("Could not write the partial file");
            }
            settings.updateWpnSource(item.group.id, source.id, TransferState::Receiving,
                                     {unsaved.end, std::max(own.end, unsaved.end)}, unsaved);
            unsaved.begin = unsaved.end;
            lastCheckpoint = Clock::now();
        };
        const auto ask = [&](std::string &text, ByteRange range, bool compare) {
            waiting.push_back({range, compare, !text.empty()});
            text += header(range);
        };
        const auto next = [&](std::string &text) {
            if (own.next == own.end) {
                if (!take(own))
                    return false;
                // If this continues saved data, compare the block before it first.
                const auto before = std::find_if(written.begin(), written.end(),
                    [&](const auto &range) { return range.end == own.next; });
                if (before != written.end()) {
                    ask(text, {own.next - std::min(blockSize, own.next - before->begin), own.next}, true);
                    return true;
                }
            }
            const ByteRange block{own.next, std::min(own.end, own.next + blockSize)};
            own.next = block.end;
            ask(text, block, false);
            return true;
        };
        const auto store = [&](ByteRange block, const std::string &data) {
            output.seekp(static_cast<std::streamoff>(block.begin));
            output.write(data.data(), static_cast<std::streamsize>(data.size()));
            if (!output) {
                output.clear();
                throw std::runtime_error("Could not write the partial file");
            }
            if (block.begin != unsaved.end) {
                checkpoint();
                unsaved = {block.begin, block.begin};
            }
            unsaved.end = block.end;
            moved += block.end - block.begin;
            remember(block);
            if (unsaved.end - unsaved.begin >= checkpointSize || Clock::now() - lastCheckpoint >= 1s)
                checkpoint();
            if (progress)
                progress({source.id, TransferState::Receiving, moved, item.group.size, completed(), "Receiving"});
        };

        try {
            Wire wire(cancel);
            if (link.socket)
                wire.adopt(*link.socket);
            {
                std::lock_guard lock(mutex);
                claims.push_back(&own);
                report(source.id, TransferState::Connecting, {source.offset, source.offset}, 0, "Waiting for the other user");
            }
            if (!validWire(source.identity.remotePath, false) || !validWire(link.localName, true))
                throw std::runtime_error("Invalid WPN download request");
            const auto size = std::to_string(item.group.size);
            bool sizeMayFollow = false;
            if (link.socket) {
                wire.write("M");
                sizeMayFollow = true;
            } else {
                wire.dial(*link.dial, true);
                wire.expect("1", "Invalid WPN data greeting");
                wire.write("GET" + link.localName + " \"" + source.identity.remotePath + "\" M");
                wire.expect(size, "Peer reported a different file size", true);
            }

            std::string head(8, '\0'), data, saved;
            double window = 1, rate = 0;
            std::uint64_t counted = 0;
            auto measured = Clock::now();
            while (true) {
                std::string requests;
                while (waiting.size() < static_cast<std::size_t>(window)) {
                    const auto from = waiting.size();
                    {
                        std::lock_guard lock(mutex);
                        if (!next(requests))
                            break;
                    }
                    std::size_t bytes = 0;
                    for (auto i = from; i < waiting.size(); ++i)
                        bytes += static_cast<std::size_t>(waiting[i].range.end - waiting[i].range.begin);
                    // With a limit set, ask in small steps instead of saving up a batch, and
                    // go on asking while nothing has arrived. The first two stay together.
                    const auto before = Clock::now();
                    pacer.wait(bytes, cancel);
                    pace(false, bytes, cancel);
                    if (Clock::now() - before > 1ms && (proven || window < 2 || waiting.size() > 1)) {
                        wire.write(std::exchange(requests, {}));
                        if (wire.readable())
                            break;
                    }
                }
                if (!requests.empty())
                    wire.write(std::move(requests));
                if (waiting.empty())
                    break;

                const auto request = waiting.front();
                const auto expected = header(request.range);
                wire.read(head);
                if (std::exchange(sizeMayFollow, false) && head != expected) {
                    // An uploader that connects to us names the size after the file.
                    std::string text = ' ' + size;
                    wire.unread(head);
                    std::string actual(text.size(), '\0');
                    wire.read(actual);
                    if (actual != text)
                        throw Mismatch("Peer reported a different file size");
                    wire.read(head);
                }
                if (head != expected)
                    throw Mismatch("Peer replied with a different byte range");
                data.resize(static_cast<std::size_t>(request.range.end - request.range.begin));
                wire.read(data);
                countTraffic(Traffic::WinMxDownload, data.size());
                waiting.pop_front();
                if (request.followed) {
                    proven = true;
                    wire.limit = 30s;
                }

                const auto now = Clock::now();
                counted += data.size();
                if (const auto seconds = std::chrono::duration<double>(now - measured).count(); seconds >= 0.25) {
                    const auto current = static_cast<double>(counted) / seconds;
                    rate = rate > 0 ? (rate + current) / 2 : current;
                    counted = 0;
                    measured = now;
                }
                if (!link.oneAtATime) {
                    const auto most = !proven ? 2.0 : rate > 0 ? std::clamp(rate * 1.5 / blockSize, 4.0, double(maxWaiting)) : 64.0;
                    window = std::min(window + 1, most);
                }

                std::lock_guard lock(mutex);
                if (request.compare) {
                    saved.resize(data.size());
                    output.seekg(static_cast<std::streamoff>(request.range.begin));
                    if (!output.read(saved.data(), static_cast<std::streamsize>(saved.size()))) {
                        output.clear();
                        throw std::runtime_error("Could not read resume overlap");
                    }
                    if (saved != data)
                        throw Mismatch("Peer bytes differ from the saved overlap");
                } else {
                    store(request.range, data);
                }
            }
            std::lock_guard lock(mutex);
            checkpoint();
            claims.erase(std::find(claims.begin(), claims.end(), &own));
            report(source.id, cancel ? TransferState::Cancelled : TransferState::Paused, {own.end, own.end}, moved, "Range saved");
        } catch (const std::exception &error) {
            std::lock_guard lock(mutex);
            if (const auto mine = std::find(claims.begin(), claims.end(), &own); mine != claims.end())
                claims.erase(mine);
            failed.insert(source.id);
            // Perhaps this client cannot take several requests. Then try again without.
            const bool simpler = !cancel && !link.oneAtATime && waiting.size() > 1 && !proven;
            const auto state = cancel ? TransferState::Cancelled :
                               !simpler && dynamic_cast<const Mismatch *>(&error) ? TransferState::Mismatch : TransferState::Paused;
            // Give what this source did not deliver to the others.
            giveBack({own.next, own.end});
            for (const auto &request : waiting)
                if (!request.compare)
                    giveBack(request.range);
            try {
                checkpoint();
                settings.updateWpnSource(item.group.id, source.id, state, {unsaved.end, unsaved.end});
            } catch (const std::exception &) {
                // The transfer still stops. Its last saved checkpoint stays valid.
            }
            if (progress) {
                WpnTransferProgress last{source.id, state, moved, item.group.size, completed(), error.what()};
                last.askOneAtATime = simpler;
                progress(last);
            }
        }
    }
};

// Links for the console: stored loopback routes only, each used once.
std::vector<WpnLink> storedLinks(Run &run, const WpnTransferLimits &limits)
{
    std::vector<WpnLink> links;
    std::map<std::string, unsigned> perPeer;
    for (const auto &source : run.item.sources) {
        auto peer = source.identity.peer;
        for (auto &c : peer)
            if (c >= 'A' && c <= 'Z')
                c += 'a' - 'A';
        const auto route = run.settings.wpnRoute(source.identity.serverId);
        if (source.state == TransferState::Mismatch || !route || route->endpoint.host != "127.0.0.1" ||
            perPeer[peer] >= limits.sourcesPerPeer || links.size() >= limits.sources)
            continue;
        ++perPeer[peer];
        links.push_back({source.id, route->endpoint, {}, route->username});
    }
    return links;
}

} // namespace

bool runWpnGroup(const fs::path &profile, std::int64_t id, WpnTransferLimits limits,
                 const std::atomic<bool> &cancel, WpnProgress progress)
{
    if (!limits.sources || limits.sources > 32 || !limits.sourcesPerPeer || limits.sourcesPerPeer > 8)
        throw std::invalid_argument("Choose a valid number of simultaneous WPN sources");
    Run run(profile, cancel, std::move(progress), limits.incomingKiB);
    run.load(id);
    run.destination = fs::u8path(run.item.group.destination);
    if (!run.destination.is_absolute() || fs::exists(fs::symlink_status(run.destination)))
        throw std::invalid_argument("The destination file already exists");
    auto work = run.destination;
    work += fs::u8path(".ironmx-wpn-" + std::to_string(id));
    if (fs::create_directory(work)) {
#ifndef _WIN32
        fs::permissions(work, fs::perms::owner_all);
#endif
    }
    if (!fs::is_directory(fs::symlink_status(work)))
        throw std::runtime_error("Invalid WPN staging directory");
    {
        Lock lock(work / "in-use");
        run.load(id);
        if (run.item.sources.size() > 1 && run.item.group.integritySha256.empty() &&
            !validWpnLegacyIdentity(run.item.group.approvedLegacyWpnHash, run.item.group.size))
            throw std::logic_error("WPN group downloads require an approved identity policy");
        run.open(work);
        run.gaps = remaining(run.item.group);
        run.written = run.item.group.completed;

        struct Workers : std::vector<std::thread> {
            // Never leave a worker running past this call, also after an error.
            ~Workers() { join(); }
            void join()
            {
                for (auto &worker : *this)
                    worker.join();
                clear();
            }
        } workers;
        bool offered = false;
        while (!cancel) {
            auto links = limits.links ? limits.links() : offered ? std::vector<WpnLink>{} : storedLinks(run, limits);
            if (!limits.links && !offered && links.empty() && !run.gaps.empty())
                throw std::runtime_error("No source is available. Use Find Sources Now, or Retry.");
            std::unique_lock guard(run.mutex);
            if (!offered) {
                std::uint64_t left = 0;
                for (const auto &gap : run.gaps)
                    left += gap.end - gap.begin;
                const auto parts = std::max<std::size_t>(1, links.size());
                const auto share = (left + parts - 1) / parts;
                run.chunk = std::clamp<std::uint64_t>((share + blockSize - 1) / blockSize, 1, 512) * blockSize;
                offered = true;
            }
            for (auto &link : links) {
                // A link may name a source added after this run began.
                if (limits.links)
                    run.item.sources = [&] {
                        auto list = run.settings.transferQueue();
                        for (auto &entry : list)
                            if (entry.group.id == id)
                                return std::move(entry.sources);
                        return std::vector<TransferSource>{};
                    }();
                const auto source = std::find_if(run.item.sources.begin(), run.item.sources.end(),
                    [&](const auto &entry) { return entry.id == link.sourceId; });
                if (source == run.item.sources.end() || source->state == TransferState::Mismatch) {
                    if (link.socket)
                        closeNativeSocket(*link.socket);
                    if (run.progress)
                        run.progress({link.sourceId, TransferState::Mismatch, 0, run.item.group.size, run.completed(),
                                      "This source sent different data before"});
                    continue;
                }
                ++run.active;
                workers.emplace_back([&run, source = *source, link] {
                    run.download(source, link);
                    std::lock_guard lock(run.mutex);
                    --run.active;
                    run.changed.notify_all();
                });
            }
            if (!run.active && (links.empty() || run.gaps.empty()))
                break;
            run.changed.wait_for(guard, 100ms);
        }
        workers.join();
        if (cancel || run.completed() != run.item.group.size)
            return false;
        run.output.close();
        if (!run.output)
            throw std::runtime_error("Could not close partial file");
        const auto checksum = !run.item.group.approvedLegacyWpnHash.empty();
        const auto lower = [](std::string value) {
            for (auto &c : value)
                if (c >= 'A' && c <= 'F')
                    c += 'a' - 'A';
            return value;
        };
        const auto digest = lower(checksum ? run.item.group.approvedLegacyWpnHash : run.item.group.integritySha256);
        const auto actual = lower(checksum ? wpnLegacyHash(run.part, run.item.group.size, [&] { return cancel.load(); }) :
                                  digest.empty() ? std::string{} : sha256(run.part, cancel));
        if (cancel)
            return false;
        if (actual != digest) {
            run.settings.invalidateWpnRanges(id);
            if (run.progress)
                for (const auto &source : run.item.sources)
                    run.progress({source.id, TransferState::Mismatch, 0, run.item.group.size, 0,
                                  checksum ? "WinMX hash mismatch; kept unpublished" : "Completed file failed SHA-256; kept unpublished"});
            return false;
        }
        fs::create_hard_link(run.part, run.destination);
        for (const auto &source : run.item.sources)
            if (!run.failed.count(source.id) && source.state != TransferState::Mismatch)
                run.report(source.id, TransferState::Complete, {source.offset, source.end.value_or(source.offset)},
                           run.item.group.size, checksum ? "Download complete (legacy hash matched)" :
                           digest.empty() ? "Download complete (unverified)" : "Download complete (SHA-256 verified)");
        std::error_code ignored;
        fs::remove(run.part, ignored);
    }
    std::error_code ignored;
    fs::remove(work, ignored);
    return true;
}

bool receiveWpnPush(const fs::path &profile, std::int64_t groupId, Endpoint bind, unsigned incomingKiB,
                    const std::atomic<bool> &cancel, WpnProgress progress, std::function<void(std::uint16_t)> listening)
{
    validate(bind, true);
    TransferSource source;
    std::string localName;
    {
        Settings settings(profile);
        for (const auto &entry : settings.transferQueue())
            if (entry.group.id == groupId && !entry.sources.empty())
                source = entry.sources.front();
        if (const auto route = settings.wpnRoute(source.identity.serverId))
            localName = route->username;
    }
    if (!source.id || localName.empty())
        throw std::invalid_argument("Select a queued WPN file");
    DataPort port(bind.port, true);
    if (listening)
        listening(port.port());
    std::vector<WpnLink> links;
    links.push_back({source.id, {}, awaitPeer(port, DataPort::Direction::Send, source.identity.peer,
                                              source.identity.remotePath, cancel), localName});
    return runWpnGroup(profile, groupId, {incomingKiB, 1, 1, [&links] { return std::exchange(links, {}); }},
                       cancel, std::move(progress));
}

} // namespace ironmx
