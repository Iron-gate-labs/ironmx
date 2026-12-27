#include "ironmx/winmx_chat.h"
#include "ironmx/chat_colours.h"
#include "winmx_cipher.h"
#include "ironmx/wpn_secondary.h"

#include <asio.hpp>

#include <algorithm>
#include <atomic>
#include <deque>
#include <cstdlib>
#include <iostream>
#include <fstream>
#include <functional>
#include <future>
#include <map>
#include <random>
#include <mutex>
#include <set>
#include <stdexcept>
#include <thread>

namespace ironmx {
namespace {

using asio::ip::tcp;
using Kind = RoomEvent::Kind;
using namespace std::chrono_literals;

constexpr std::size_t maxBody = 4096;
constexpr std::size_t maxName = 96;
// For channels on the network.
constexpr std::size_t maxBase = 40, maxTopic = 400;
constexpr int callsPerAddress = 5;
constexpr std::size_t linesAtOnce = 12; // In ten seconds. Every line goes to everybody.
constexpr auto quiet = 60s, gone = 360s;
constexpr auto setup = 15s;        // For each step of a connection.
constexpr auto frameSoon = 8s, frameLate = 120s; // For the rest of a frame, before and after the login.

bool valid(std::string_view value, std::size_t length, bool allowEmpty = false)
{
    return (allowEmpty || !value.empty()) && value.size() <= length &&
           std::all_of(value.begin(), value.end(), [](unsigned char c) { return c >= 32 && c != 127; });
}


// The address form used by whois, browse and private messages on the network.
std::string wpnPeerId(std::string_view address)
{
    if (address.size() != 6 || address.substr(0, 4) == std::string_view("\0\0\0\0", 4))
        return {};
    constexpr std::string_view digits = "0123456789ABCDEF";
    std::string id;
    for (const int at : {3, 2, 1, 0, 5, 4}) {
        const auto byte = static_cast<unsigned char>(address[at]);
        id += digits[byte >> 4];
        id += digits[byte & 15];
    }
    return id;
}

std::string fold(std::string value)
{
    for (auto &c : value)
        if (c >= 'A' && c <= 'Z')
            c += 'a' - 'A';
    return value;
}

std::string z(std::string value)
{
    value.push_back('\0');
    return value;
}

void word(std::string &output, std::size_t value)
{
    output.push_back(static_cast<char>(value & 255));
    output.push_back(static_cast<char>((value >> 8) & 255));
}

std::string roomToken(std::string room, std::uint16_t port)
{
    const auto delimiter = room.rfind('_');
    if (delimiter != room.npos && room.size() - delimiter == 13 &&
        room.find_first_not_of("0123456789ABCDEFabcdef", delimiter + 1) == room.npos)
        return room;

    room += "_0100007F";
    constexpr std::string_view hex = "0123456789ABCDEF";
    for (int shift = 12; shift >= 0; shift -= 4)
        room.push_back(hex[(port >> shift) & 15]);
    return room;
}

std::string wire(const RoomSelf &self)
{
    std::error_code error;
    const auto ip = asio::ip::make_address_v4(self.address, error).to_bytes();
    std::string out(reinterpret_cast<const char *>(ip.data()), ip.size());
    word(out, error ? 0 : self.udpPort);
    return out;
}

// A name on the network ends in three digits, "_" and five digits.
bool networkName(std::string_view name)
{
    if (name.size() < 10 || name.size() > 61 || name[name.size() - 6] != '_')
        return false;
    for (std::size_t i = name.size() - 9; i < name.size(); ++i)
        if (i != name.size() - 6 && (name[i] < '0' || name[i] > '9'))
            return false;
    return true;
}

struct Reader {
    std::string_view bytes;

    bool skip(std::size_t count)
    {
        if (count > bytes.size())
            return false;
        bytes.remove_prefix(count);
        return true;
    }

    bool text(std::string &value, std::size_t max, bool empty = false)
    {
        const auto end = bytes.find('\0');
        if (end == bytes.npos || !valid(bytes.substr(0, end), max, empty))
            return false;
        value.assign(bytes.substr(0, end));
        return skip(end + 1);
    }

    // Received chat may contain legacy colour bytes and may omit a final NUL
    // when the frame length already ends the string. Those bytes must not drop
    // the message. Names and text we send stay on valid().
    bool chatText(std::string &value, std::size_t max, bool empty = false)
    {
        const auto end = bytes.find('\0');
        std::string_view raw;
        std::size_t consume = 0;
        if (end == bytes.npos) {
            if (bytes.size() > max || (!empty && bytes.empty()))
                return false;
            raw = bytes;
            consume = bytes.size();
        } else if (end > max || (!empty && end == 0)) {
            return false;
        } else {
            raw = bytes.substr(0, end);
            consume = end + 1;
        }
        value = cleanChat(raw);
        return skip(consume);
    }

    // A room name can carry colour pairs. Any other control byte is refused,
    // because a roster identity must match the wire bytes exactly.
    bool chatName(std::string &value, std::size_t max)
    {
        const auto end = bytes.find('\0');
        if (end == bytes.npos || !end || end > max)
            return false;
        const auto raw = bytes.substr(0, end);
        if (cleanChat(raw) != raw)
            return false;
        value.assign(raw);
        return skip(end + 1);
    }

    std::uint32_t number(unsigned count)
    {
        std::uint32_t value = 0;
        for (unsigned i = 0; i < count && i < bytes.size(); ++i)
            value |= static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[i])) << (8 * i);
        skip(count);
        return value;
    }

    // [PrimaryIP : 4][PrimaryPort : 2][LineType : 2][SharedFiles : 4]
    bool member(RoomEvent &event)
    {
        if (bytes.size() < 12)
            return false;
        event.peerId = wpnPeerId(bytes.substr(0, 6));
        bytes.remove_prefix(6);
        event.line = static_cast<int>(number(2));
        event.files = number(4);
        return true;
    }
};

class Worker {
public:
    asio::io_context io;
    asio::executor_work_guard<asio::io_context::executor_type> keep{asio::make_work_guard(io)};

    void launch() { thread = std::thread([this] { io.run(); }); }
    void shutdown()
    {
        io.stop();
        if (thread.joinable())
            thread.join();
    }

    bool post(std::function<void()> job)
    {
        if (pending.fetch_add(1) >= 128) {
            --pending;
            return false;
        }
        asio::post(io, [this, job = std::move(job)] {
            --pending;
            job();
        });
        return true;
    }

    void emit(RoomEvent event)
    {
        std::lock_guard lock(mutex);
        if (events.size() >= 512) {
            events.pop_front();
            dropped = true;
        }
        events.push_back(std::move(event));
    }

    std::vector<RoomEvent> drain()
    {
        std::lock_guard lock(mutex);
        std::vector<RoomEvent> result;
        if (dropped) {
            result.push_back({Kind::Notice, {}, "Room event buffer filled; older events were dropped"});
            dropped = false;
        }
        result.insert(result.end(), std::make_move_iterator(events.begin()), std::make_move_iterator(events.end()));
        events.clear();
        return result;
    }

private:
    std::atomic<unsigned> pending{0};
    std::mutex mutex;
    std::deque<RoomEvent> events;
    std::thread thread;
    bool dropped = false;
};

class Link : public std::enable_shared_from_this<Link> {
public:
    explicit Link(asio::io_context &io) : socket(io), timer(io), frameTimer(io) {}

    tcp::socket socket;
    asio::steady_timer timer;
    std::function<void(std::uint16_t, std::string_view)> packet;
    std::function<void(std::string, RoomEnd)> ended;

    std::string stage = "room login";
    std::chrono::steady_clock::time_point lastIn = std::chrono::steady_clock::now(), lastOut = lastIn;
    std::chrono::steady_clock::duration patience = frameSoon;
    std::uint64_t framesIn = 0, framesOut = 0;
    int error = 0;

    // The caller has had the greeting and sent its key block.
    void answer()
    {
        std::array<unsigned char, 16> block{};
        std::random_device random;
        for (auto &byte : block)
            byte = static_cast<unsigned char>(random());
        winmx_cipher::makeBlock(block, winmx_cipher::Role::Server);
        keys = winmx_cipher::serverKeys(block);
        std::copy(block.begin(), block.end(), handshakeOutput.begin());
        asio::async_write(socket, asio::buffer(handshakeOutput.data(), 16), [self = shared_from_this()](std::error_code error, std::size_t) {
            if (self->handshakeError(error))
                return;
            self->native = true;
            self->read();
        });
    }

    void deadline(std::chrono::steady_clock::duration time = 8s)
    {
        timer.expires_after(time);
        timer.async_wait([self = shared_from_this(), turn = ++waiting](std::error_code error) {
            if (!error && turn == self->waiting)
                self->close("Timed out during " + self->stage, self->stage == "room TCP connection" ? RoomEnd::Unreachable : RoomEnd::Refused);
        });
    }
    // A timer that has just run out can no longer be cancelled, so its turn is over instead.
    void admitted()
    {
        ++waiting;
        timer.cancel();
        patience = frameLate;
    }

    void read() { headerStart(); }

    void handshake(winmx_cipher::Role role, std::function<void()> ready)
    {
        using winmx_cipher::Role;
        stage = role == Role::Client ? "room greeting" : "room key exchange";
        winmx_cipher::Block block{};
        try {
            std::random_device random;
            for (auto &byte : block)
                byte = static_cast<unsigned char>(random());
        } catch (const std::exception &) {
            close("Could not seed the WinMX chat handshake");
            return;
        }
        winmx_cipher::makeBlock(block, role);
        auto self = shared_from_this();
        if (role == Role::Server) {
            keys = winmx_cipher::serverKeys(block);
            handshakeOutput[0] = 0x31;
            std::copy(block.begin(), block.end(), handshakeOutput.begin() + 1);
            asio::async_write(socket, asio::buffer(handshakeOutput), [self, ready](std::error_code error, std::size_t) {
                if (!self->handshakeError(error))
                    self->readKey(Role::Client, ready);
            });
        } else {
            std::copy(block.begin(), block.end(), handshakeOutput.begin());
            asio::async_read(socket, asio::buffer(greeting), [self, ready](std::error_code error, std::size_t) {
                if (self->handshakeError(error))
                    return;
                if (self->greeting[0] != 0x31) {
                    self->close("Unexpected WinMX room greeting");
                    return;
                }
                self->stage = "room key exchange";
                asio::async_write(self->socket, asio::buffer(self->handshakeOutput.data(), 16),
                    [self, ready](std::error_code result, std::size_t) {
                        if (!self->handshakeError(result))
                            self->readKey(Role::Server, ready);
                    });
            });
        }
    }

    bool send(std::uint16_t type, std::string value)
    {
        if (closed || value.size() > maxBody)
            return false;
        if (output.size() >= 400) { // A full channel with its names, and some talk.
            asio::post(socket.get_executor(), [self = shared_from_this()] {
                self->close("Room peer could not keep up", RoomEnd::Lost);
            });
            return false;
        }
        lastOut = std::chrono::steady_clock::now();
        ++framesOut;
        output.push_back(*encodeFrame(LegacyWire::Wpn, type, value));
        if (native)
            winmx_cipher::encrypt(output.back().data(), output.back().size(), keys.transmit);
        if (output.size() == 1)
            write();
        return true;
    }

    void close(std::string why, RoomEnd end = RoomEnd::Broken)
    {
        if (closed)
            return;
        closed = true;
        timer.cancel();
        frameTimer.cancel();
        std::error_code ignored;
        socket.close(ignored);
        auto notify = std::move(ended);
        if (notify)
            notify(std::move(why), end);
    }

private:
    asio::steady_timer frameTimer;
    std::deque<std::string> output;
    std::array<char, 4> header{};
    std::string body;
    bool closed = false;
    bool native = false;
    std::uint64_t waiting = 0, frame = 0; // The present turn of each timer.
    winmx_cipher::Keys keys{};
    winmx_cipher::Block handshakeInput{};
    std::array<unsigned char, 17> handshakeOutput{};
    std::array<unsigned char, 1> greeting{};

    bool handshakeError(const std::error_code &error)
    {
        if (error)
            broken("WinMX key exchange failed", error);
        return closed;
    }

    // The other side ended it, or the network did.
    void broken(const std::string &what, const std::error_code &result)
    {
        const bool ended = result == asio::error::eof;
        error = ended ? 0 : result.value();
        close(ended ? what : what + ": " + result.message(), ended ? RoomEnd::Closed : RoomEnd::Lost);
    }

    void readKey(winmx_cipher::Role expected, std::function<void()> ready)
    {
        auto self = shared_from_this();
        asio::async_read(socket, asio::buffer(handshakeInput),
            [self, expected, ready](std::error_code error, std::size_t) {
                if (self->handshakeError(error))
                    return;
                if (!winmx_cipher::isBlock(self->handshakeInput, expected)) {
                    self->close("Invalid WinMX room key block");
                    return;
                }
                if (expected == winmx_cipher::Role::Server) {
                    auto keys = winmx_cipher::serverKeys(self->handshakeInput);
                    self->keys = {keys.receive, keys.transmit};
                }
                self->native = true;
                self->stage = "room admission";
                ready();
            });
    }

    void headerStart()
    {
        socket.async_read_some(asio::buffer(header), [self = shared_from_this()](std::error_code error, std::size_t n) {
            if (self->closed)
                return;
            if (error) {
                self->broken("Room socket closed", error);
                return;
            }
            self->frameTimer.expires_after(self->patience);
            self->frameTimer.async_wait([self, turn = ++self->frame](std::error_code timeout) {
                if (!timeout && turn == self->frame)
                    self->close("Incomplete room frame timed out", RoomEnd::Lost);
            });
            if (n == self->header.size()) {
                self->readBody();
                return;
            }
            asio::async_read(self->socket, asio::buffer(self->header.data() + n, self->header.size() - n),
                [self](std::error_code result, std::size_t) {
                    if (result)
                        self->broken("Incomplete room header", result);
                    else
                        self->readBody();
                });
        });
    }

    void readBody()
    {
        if (closed)
            return;
        if (native)
            winmx_cipher::decrypt(header.data(), header.size(), keys.receive);
        const auto decoded = decodeHeader(LegacyWire::Wpn, header);
        if (!decoded || decoded->length > maxBody) {
            close("Room frame violates the payload limit");
            return;
        }
        body.resize(decoded->length);
        const auto deliver = [self = shared_from_this(), type = decoded->type] {
            ++self->frame;
            self->frameTimer.cancel();
            if (self->closed)
                return;
            ++self->framesIn;
            self->lastIn = std::chrono::steady_clock::now();
            if (self->native)
                winmx_cipher::decrypt(self->body.data(), self->body.size(), self->keys.receive);
            self->packet(type, self->body);
            if (!self->closed)
                self->headerStart();
        };
        if (body.empty())
            deliver();
        else
            asio::async_read(socket, asio::buffer(body), [self = shared_from_this(), deliver]
                (std::error_code error, std::size_t) {
                    if (error)
                        self->broken("Incomplete room payload", error);
                    else
                        deliver();
                });
    }

    void write()
    {
        asio::async_write(socket, asio::buffer(output.front()),
            [self = shared_from_this()](std::error_code error, std::size_t) {
                if (self->closed)
                    return;
                if (error) {
                    self->broken("Could not send room frame", error);
                    return;
                }
                self->output.pop_front();
                if (!self->output.empty())
                    self->write();
            });
    }
};

struct Member {
    std::shared_ptr<Link> link;
    std::string name;
    bool v353 = false;
    std::uint32_t ip = 0;
    std::string where = std::string(6, '\0'); // As the user states it: address and port.
    std::uint16_t line = 0;
    std::uint32_t files = 0;
    std::deque<std::chrono::steady_clock::time_point> recent;
};

// A connection on its way to the thread that serves it.
struct Handed {
    explicit Handed(NativeSocket value) : socket(value) {}
    Handed(const Handed &) = delete;
    Handed &operator=(const Handed &) = delete;
    ~Handed() { if (socket != -1) closeNativeSocket(socket); }
    NativeSocket release() { return std::exchange(socket, -1); }
    NativeSocket socket;
};

} // namespace

struct FixtureRoomHost::Impl {
    Worker work;
    tcp::acceptor listener{work.io};
    asio::steady_timer beat{work.io};
    RoomHostConfig config;
    std::map<Link *, Member> members;
    std::map<std::string, std::uint32_t> banned; // Name, and the address it had. 0 when it was not here.
    std::set<std::string> muted;
    std::ofstream log;
    std::atomic<bool> running{false};
    std::atomic<unsigned> present{0};

    // What the primary connection holds on to. It can live longer than we do.
    struct Gate {
        std::mutex mutex;
        Impl *host = nullptr;
    };
    const std::shared_ptr<Gate> gate = std::make_shared<Gate>();

    const bool native;

    explicit Impl(RoomTransport mode) : native(mode == RoomTransport::Native)
    {
        gate->host = this;
        work.launch();
    }
    ~Impl()
    {
        {
            std::lock_guard lock(gate->mutex);
            gate->host = nullptr;
        }
        work.shutdown();
    }

    bool onNetwork() const { return config.self.has_value(); }

    // Names on the network carry a number that is new at every login.
    std::string person(const std::string &name) const { return fold(onNetwork() && name.size() > 6 ? name.substr(0, name.size() - 6) : name); }
    std::string shown(const std::string &name) const { return onNetwork() && networkName(name) ? name.substr(0, name.size() - 6) : name; }

    std::string entry(const std::string &name, const std::string &where, std::uint16_t line, std::uint32_t files, bool ranked, char rank = 0) const
    {
        auto body = z(name) + where;
        word(body, line);
        word(body, files & 0xffff);
        word(body, files >> 16);
        if (ranked)
            body.push_back(rank);
        return body;
    }
    std::string entry(const Member &member, bool ranked) const { return entry(member.name, member.where, member.line, member.files, ranked); }
    RoomEvent selfEvent(Kind kind, const std::string &name) const
    {
        RoomEvent event{kind, name, config.self->name, 1};
        event.peerId = wpnPeerId(wire(*config.self));
        event.line = config.self->lineType;
        event.files = config.self->files;
        return event;
    }
    std::string selfEntry(bool ranked) const
    {
        return entry(config.self->name, wire(*config.self), config.self->lineType, config.self->files, ranked, 1);
    }

    RoomEvent seen(Kind kind, const Member &member, std::string text) const
    {
        RoomEvent event{kind, member.name, std::move(text), 0};
        event.peerId = wpnPeerId(member.where);
        event.line = member.line;
        event.files = member.files;
        event.entered = true;
        return event;
    }

    void accept()
    {
        auto link = std::make_shared<Link>(work.io);
        listener.async_accept(link->socket, [this, link](std::error_code error) {
            if (!running)
                return;
            if (error) {
                if (error != asio::error::operation_aborted)
                    work.emit({Kind::Notice, {}, "Room listener accept failed: " + error.message()});
                if (error != asio::error::operation_aborted)
                    stop();
                return;
            }
            if (members.size() < config.capacity + 8) {
                admit(link, 0);
                if (native)
                    link->handshake(winmx_cipher::Role::Server, [link] { link->read(); });
                else
                    link->read();
            } else {
                link->close("Too many incoming room connections");
            }
            accept();
        });
    }

    void admit(const std::shared_ptr<Link> &link, std::uint32_t ip)
    {
        auto *key = link.get();
        auto &member = members[key];
        member.link = link;
        member.ip = ip;
        link->ended = [this, key](std::string reason, RoomEnd) { leave(key, std::move(reason)); };
        link->packet = [this, key](std::uint16_t type, std::string_view payload) {
            packet(members.at(key), type, payload);
        };
        link->deadline();
    }

    // The primary connection has somebody who asks for this channel. Whoever does not
    // fit is closed without a word, as the original does it.
    void called(const std::shared_ptr<Handed> &caller, std::uint32_t ip)
    {
        const auto from = std::count_if(members.begin(), members.end(), [&](const auto &item) { return item.second.ip == ip; });
        if (!running || !onNetwork() || members.size() >= config.capacity + 8 || users() >= config.capacity || from >= callsPerAddress ||
            std::any_of(banned.begin(), banned.end(), [&](const auto &ban) { return ban.second && ban.second == ip; }))
            return;
        auto link = std::make_shared<Link>(work.io);
        std::error_code error;
        const auto socket = caller->release();
        link->socket.assign(tcp::v4(), static_cast<tcp::socket::native_handle_type>(socket), error);
        if (error) {
            closeNativeSocket(socket);
            return;
        }
        admit(link, ip);
        link->answer();
    }

    void beats()
    {
        beat.expires_after(5s);
        beat.async_wait([this](std::error_code error) {
            if (error || !running)
                return;
            const auto now = std::chrono::steady_clock::now();
            std::vector<std::shared_ptr<Link>> silent;
            broadcast([&](const Member &member) {
                if (now - member.link->lastIn > gone)
                    silent.push_back(member.link);
                else if (now - member.link->lastOut > quiet)
                    member.link->send(0xfde8, {});
            });
            for (const auto &link : silent)
                link->close("Nothing was heard any more");
            beats();
        });
    }

    void stop()
    {
        const bool wasRunning = running.exchange(false);
        std::error_code ignored;
        listener.close(ignored);
        beat.cancel();
        while (!members.empty()) {
            auto link = members.begin()->second.link;
            link->close("Room host stopped");
        }
        present = 0;
        if (log.is_open())
            log.close();
        if (wasRunning)
            work.emit({Kind::Status, {}, "Room stopped"});
    }

    template <class Fn>
    void broadcast(Fn send)
    {
        for (const auto &[link, member] : members)
            if (!member.name.empty())
                send(member);
    }

    unsigned users() const { return present; }
    void count()
    {
        present = static_cast<unsigned>(std::count_if(members.begin(), members.end(), [](const auto &item) { return !item.second.name.empty(); })) + onNetwork();
    }

    void leave(Link *key, std::string reason)
    {
        auto found = members.find(key);
        if (found == members.end())
            return;
        const auto member = std::move(found->second);
        members.erase(found);
        if (member.name.empty())
            return;
        count();
        broadcast([&](const Member &peer) {
            if (native || peer.v353)
                peer.link->send(0x0073, z(member.name) + member.where);
        });
        work.emit(seen(Kind::Left, member, std::move(reason)));
    }

    bool nameAllowed(const std::string &name, const Member &except) const
    {
        if (banned.count(person(name)) || (onNetwork() && !networkName(name)))
            return false;
        // On the network the number at the end makes no difference between two names.
        const auto same = [&](const std::string &other) {
            return onNetwork() ? other.size() == name.size() && person(other) == person(name) : fold(other) == fold(name);
        };
        if (onNetwork() ? same(config.self->name) : native && fold(name) == "room host")
            return false;
        return std::none_of(members.begin(), members.end(), [&](const auto &item) {
            return &item.second != &except && !item.second.name.empty() && same(item.second.name);
        });
    }

    // On the network the address at the end of the name is not compared. A router can give us another one.
    bool nameOfRoom(const std::string &room) const
    {
        return onNetwork() ? room.size() >= 14 && room.compare(0, room.size() - 13, config.room) == 0 : room == config.room;
    }

    void join(Member &member, Reader fields)
    {
        std::string room, name, where;
        const bool form = fields.text(room, maxName) && fields.bytes.size() > 12;
        if (form)
            where = fields.bytes.substr(2, 6);
        const auto line = static_cast<std::uint16_t>(form ? fields.number(2) : 0);
        if (form)
            fields.skip(6);
        const auto files = form ? fields.number(4) : 0;
        if (!form || !fields.text(name, maxName) || !fields.bytes.empty() || !nameOfRoom(room) || !nameAllowed(name, member) ||
            users() >= config.capacity) {
            auto link = member.link;
            link->close("Room join was rejected");
            return;
        }

        member.link->admitted();
        member.link->send(0x0066, native ? std::string(1, '\0') : std::string{});
        if (member.v353)
            member.link->send(0x0068, native ? std::string(1, '\0') : std::string{});
        member.link->send(0x012c, z(config.topic));
        member.where = where;
        member.line = std::min<std::uint16_t>(line, 10);
        member.files = files;
        if (onNetwork())
            member.link->send(member.v353 ? 0x0072 : 0x006f, selfEntry(member.v353));
        else
            member.link->send(0x0078, z(config.motd));
        broadcast([&](const Member &peer) { member.link->send(member.v353 ? 0x0072 : 0x006f, entry(peer, member.v353)); });
        if (!config.motd.empty() && onNetwork())
            member.link->send(0x0078, z(config.motd));
        member.name = name;
        count();
        // Everybody hears of the new user. On the network the user does as well, and takes it
        // as the sign of being in.
        broadcast([&](const Member &peer) {
            if (&peer == &member && !onNetwork())
                peer.link->send(peer.v353 ? 0x0072 : 0x006f, entry(member, peer.v353));
            else
                peer.link->send(peer.v353 ? 0x0071 : 0x006e, entry(member, peer.v353));
        });
        work.emit(seen(Kind::User, member, "Room guest joined"));
    }

    // False when somebody sends more than people do.
    bool within(Member &member)
    {
        const auto now = std::chrono::steady_clock::now();
        while (!member.recent.empty() && now - member.recent.front() > 10s)
            member.recent.pop_front();
        member.recent.push_back(now);
        if (!native || member.recent.size() <= linesAtOnce)
            return true;
        auto link = member.link;
        link->close("Too many lines at once");
        return false;
    }

    void packet(Member &member, std::uint16_t type, std::string_view payload)
    {
        Reader fields{payload};
        if (member.name.empty()) {
            if (type == 0x13ed)
                member.v353 = true;
            else if (type == 0x0064)
                join(member, fields);
            else if (type != 0x13ee || !onNetwork()) { // That one says from which channel a redirected user comes.
                auto link = member.link;
                link->close("Unexpected pre-join room frame");
            }
            return;
        }
        if (type == 0x0065) {
            if (!within(member) || fields.bytes.size() < 13)
                return;
            const auto line = static_cast<std::uint16_t>(fields.number(2));
            const std::string where(fields.bytes.substr(0, 6));
            fields.skip(6);
            const auto files = fields.number(4);
            std::string next;
            if (!fields.text(next, maxName) || !fields.bytes.empty() || !nameAllowed(next, member))
                return;
            const auto old = z(member.name) + member.where;
            const auto before = std::exchange(member.name, next);
            member.line = std::min<std::uint16_t>(line, 10);
            member.where = where;
            member.files = files;
            if (muted.erase(person(before)))
                muted.insert(person(member.name));
            broadcast([&](const Member &peer) { peer.link->send(peer.v353 ? 0x0074 : 0x0070, old + entry(member, peer.v353)); });
            auto event = seen(Kind::Rename, member, member.name);
            event.name = before;
            work.emit(std::move(event));
        } else if (type == 0x00c8 || type == 0x00ca || (member.v353 && type == 0x1450)) {
            if (!within(member))
                return;
            const bool action = type == 0x00ca;
            const bool raw = type == 0x1450;
            std::string text;
            // 3.31 text is 0x00C8 plus one rank byte. 3.53 text is 0x1450 alone, from the
            // original without a zero at the end.
            if (!fields.chatText(text, 1000) || fields.bytes.size() > ((action || raw) ? 0u : 1u))
                return;
            if (muted.count(person(member.name))) {
                work.emit({Kind::Notice, member.name, "Muted room message suppressed"});
                return;
            }
            if (raw && text[0] == '/') { // A command. It may hold a password, so it is never relayed.
                const auto word = text.substr(0, text.find(' '));
                if ((word == "/me" || word == "/action" || word == "/emote") && text.size() > word.size() + 1)
                    publish(member.name, text.substr(word.size() + 1), true);
                else
                    member.link->send(0x00cb, std::string(1, '\0') + z("This room does not know that command"));
                return;
            }
            publish(member.name, text, action);
        }
    }

    void publish(const std::string &name, const std::string &text, bool action)
    {
        const auto who = shown(name);
        // Client-supplied rank is ignored. Only the local host operator moderates.
        broadcast([&](const Member &peer) {
            if (action) {
                peer.link->send(0x00cb, z(who) + z(text));
            } else if (native) {
                peer.link->send(0x00c9, z(who) + z(text) + '\1');
            } else if (peer.v353) {
                peer.link->send(0x00d2, z(who + ": " + text));
            } else {
                const auto strings = z(who) + z(text);
                std::string out;
                word(out, strings.size());
                peer.link->send(0x00c9, out + strings);
            }
        });
        if (log.is_open()) {
            log << (action ? "* " : "") << who << (action ? " " : ": ") << text << '\n' << std::flush;
            if (!log) {
                log.close();
                work.emit({Kind::Notice, {}, "Room log could not be written"});
            }
        }
        work.emit({action ? Kind::Action : Kind::Message, who, text});
    }

    void moderate(RoomModeration action, const std::string &name)
    {
        const auto key = person(name);
        if (onNetwork() && key == person(config.self->name))
            return;
        if (action == RoomModeration::Unban) {
            banned.erase(key);
            banned.erase(fold(name)); // Somebody can type it without the number.
        } else if (action == RoomModeration::Unmute)
            muted.erase(key);
        else if (action == RoomModeration::Mute) {
            if (muted.size() < 1024)
                muted.insert(key);
        } else {
            const auto found = std::find_if(members.begin(), members.end(), [&](const auto &entry) {
                return fold(entry.second.name) == fold(name);
            });
            if (action == RoomModeration::Ban) {
                if (banned.size() >= 1024 && !banned.count(key)) {
                    work.emit({Kind::Notice, name, "Room ban list is full"});
                    return;
                }
                banned[key] = found == members.end() ? 0 : found->second.ip;
            }
            if (found != members.end()) {
                auto link = found->second.link;
                link->close("Removed by local room operator");
            }
        }
        work.emit({Kind::Notice, name, "Local room moderation applied"});
    }

    void begin(const RoomHostConfig &next)
    {
        if (running)
            throw std::runtime_error("A room is already running");
        config = next;
        if (!config.logFile.empty()) {
            const auto type = std::filesystem::symlink_status(config.logFile);
            if (std::filesystem::exists(type) && !std::filesystem::is_regular_file(type))
                throw std::runtime_error("Room log path must be a regular file");
            log.open(config.logFile, std::ios::app | std::ios::binary);
            if (!log)
                throw std::runtime_error("Could not open room log");
        }
        banned.clear();
        muted.clear();
    }

    // Runs a job on the worker and waits for it. Its error is thrown here.
    template <class Job>
    auto wait(Job job)
    {
        using Result = decltype(job());
        auto result = std::make_shared<std::promise<Result>>();
        auto future = result->get_future();
        if (!work.post([this, result, job = std::move(job)] {
                try {
                    result->set_value(job());
                } catch (...) {
                    const auto error = std::current_exception();
                    if (!running)
                        stop();
                    result->set_exception(error);
                }
            }))
            throw std::runtime_error("Room host command queue is full");
        return future.get();
    }
};

FixtureRoomHost::FixtureRoomHost(RoomTransport mode) : impl(std::make_unique<Impl>(mode)) {}
FixtureRoomHost::~FixtureRoomHost() = default;

std::uint16_t FixtureRoomHost::start(RoomHostConfig config)
{
    if (config.encryption != EncryptionPolicy::AllowUnencrypted || !valid(config.room, impl->native ? maxName - 13 : maxName) ||
        !valid(config.topic, 1000, true) || !valid(config.motd, 1000, true) ||
        !config.capacity || config.capacity > 48)
        throw std::invalid_argument("Room hosting requires legacy transport consent, a room name and capacity 1–48");

    config.self.reset();
    return impl->wait([p = impl.get(), config = std::move(config)] {
        p->begin(config);
        p->listener.open(tcp::v4());
        p->listener.bind({asio::ip::address_v4::loopback(), config.port});
        p->listener.listen();
        p->running = true;
        const auto port = p->listener.local_endpoint().port();
        if (p->native)
            p->config.room = roomToken(config.room, port);
        p->count();
        p->accept();
        if (p->native)
            p->beats();
        p->work.emit({Kind::Status, p->config.room, std::string(p->native ? "Native WinMX room token on 127.0.0.1:" :
                        "Cleartext fixture listening on 127.0.0.1:") + std::to_string(port)});
        return port;
    });
}

void FixtureRoomHost::open(RoomHostConfig config)
{
    if (!impl->native || config.encryption != EncryptionPolicy::AllowUnencrypted || !valid(config.room, maxBase) ||
        !valid(config.topic, maxTopic, true) || !valid(config.motd, 1000, true) || config.capacity < 2 || config.capacity > 48)
        throw std::invalid_argument("A channel needs a name of up to 40 letters, a topic of up to 400 and room for 2 to 48 users");
    if (!config.self || !networkName(config.self->name))
        throw std::invalid_argument("A channel on the network needs a primary connection");
    impl->wait([p = impl.get(), config = std::move(config)] {
        p->begin(config);
        p->running = true;
        p->count();
        p->beats();
        p->work.emit({Kind::Status, config.room, "Open for calls from the network"});
        p->work.emit(p->selfEvent(Kind::User, config.self->name));
        return true;
    });
}

DataPort::Sessions FixtureRoomHost::calls()
{
    return [gate = impl->gate](NativeSocket socket, const DataPort::Block &, const std::string &address) {
        auto caller = std::make_shared<Handed>(socket);
        std::error_code error;
        const auto ip = asio::ip::make_address_v4(address, error);
        std::lock_guard lock(gate->mutex);
        if (auto *host = gate->host; host && host->running && !error)
            host->work.post([host, caller, ip = ip.to_uint()] { host->called(caller, ip); });
    };
}

void FixtureRoomHost::setSelf(RoomSelf self)
{
    if (!networkName(self.name))
        return;
    impl->work.post([p = impl.get(), self = std::move(self)] {
        if (!p->running || !p->onNetwork())
            return;
        const auto before = p->config.self->name;
        const auto old = z(before) + wire(*p->config.self);
        p->config.self = self;
        p->work.emit(p->selfEvent(Kind::Rename, before));
        p->broadcast([&](const Member &peer) { peer.link->send(peer.v353 ? 0x0074 : 0x0070, old + p->selfEntry(peer.v353)); });
    });
}

unsigned FixtureRoomHost::users() const { return impl->users(); }

void FixtureRoomHost::stop()
{
    asio::post(impl->work.io, [p = impl.get()] { p->stop(); });
}

bool FixtureRoomHost::setRoomText(std::string topic, std::string motd)
{
    if (!impl->running || !valid(topic, impl->config.self ? maxTopic : 1000, true) || !valid(motd, 1000, true))
        return false;
    return impl->work.post([p = impl.get(), topic = std::move(topic), motd = std::move(motd)]() mutable {
        if (!p->running)
            return;
        const bool topicChanged = topic != p->config.topic;
        const bool motdChanged = motd != p->config.motd;
        p->config.topic = std::move(topic);
        p->config.motd = std::move(motd);
        p->broadcast([&](const Member &peer) {
            if (topicChanged)
                peer.link->send(0x012c, z(p->config.topic));
            if (motdChanged)
                peer.link->send(0x0078, z(p->config.motd));
        });
        if (topicChanged)
            p->work.emit({Kind::Topic, {}, p->config.topic});
        if (motdChanged)
            p->work.emit({Kind::Motd, {}, p->config.motd});
    });
}

bool FixtureRoomHost::send(std::string message)
{
    return impl->running && valid(message, 1000) &&
           impl->work.post([p = impl.get(), message = std::move(message)] {
               if (p->running)
                   p->publish(p->onNetwork() ? p->config.self->name : "Room Host", message, false);
           });
}

bool FixtureRoomHost::moderate(RoomModeration action, std::string name)
{
    return impl->running && valid(name, maxName) &&
           impl->work.post([p = impl.get(), action, name = std::move(name)] {
               if (p->running)
                   p->moderate(action, name);
           });
}

std::vector<RoomEvent> FixtureRoomHost::drain() { return impl->work.drain(); }

struct FixtureChatClient::Impl {
    Worker work;
    std::shared_ptr<Link> active;
    std::atomic<bool> entered{false};
    std::atomic<bool> connecting{false};
    std::atomic<WinMxChatGeneration> generation{WinMxChatGeneration::V331};
    asio::steady_timer beat{work.io};
    std::chrono::steady_clock::duration quiet = ironmx::quiet, gone = ironmx::gone;
    std::chrono::steady_clock::time_point joinedAt{};
    mutable std::mutex mutex;
    RoomStats shown;
    std::uint64_t keepalivesIn = 0, keepalivesOut = 0, ignored = 0;

    const bool native;

    explicit Impl(RoomTransport mode) : native(mode == RoomTransport::Native) { work.launch(); }
    ~Impl() { work.shutdown(); }

    void publish(const Link &link)
    {
        const auto now = std::chrono::steady_clock::now();
        const auto seconds = [&](auto since) { return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::seconds>(now - since).count()); };
        std::lock_guard lock(mutex);
        shown = {entered ? seconds(joinedAt) : 0, seconds(link.lastIn), link.framesIn, link.framesOut, keepalivesIn, keepalivesOut, ignored, link.error};
    }

    // Hosts close a connection that says nothing for six minutes, and routers forget it even
    // sooner. So a reader who never writes has to give a sign of life as well.
    void beats()
    {
        beat.expires_after(std::min<std::chrono::steady_clock::duration>(quiet / 4, 5s));
        beat.async_wait([this](std::error_code error) {
            const auto link = active;
            if (error || !entered || !link)
                return;
            const auto now = std::chrono::steady_clock::now();
            publish(*link);
            // Only a host that sends signs of life can be missed. One that never does may just have nothing to say.
            if (keepalivesIn && now - link->lastIn > gone) {
                link->close("Nothing was heard from the host for " + std::to_string(std::chrono::duration_cast<std::chrono::seconds>(gone).count()) + " seconds", RoomEnd::Silent);
                return;
            }
            if (now - link->lastOut >= quiet) {
                ++keepalivesOut;
                link->send(0xfde8, {});
            }
            beats();
        });
    }

    // A full channel name, as the original sends it without a zero at the end. Colours do not belong to it.
    static std::string destination(std::string_view payload)
    {
        const auto name = plainChat(payload.substr(0, payload.find('\0')));
        return valid(name, maxName) ? name : std::string{};
    }

    void packet(const std::shared_ptr<Link> &link, std::uint16_t type, std::string_view payload)
    {
        if (active != link)
            return;
        if (!entered && native && std::getenv("IRONMX_WPN_COUNTS"))
            std::clog << "Admission frame type=" << type << " length=" << payload.size() << std::endl;
        // WinPy Chat.ReceiveData accepts the bounded native frame by type.
        // Do not interpret unknown acknowledgement data as text or permissions.
        if (type == 0x0066 && (native || payload.empty()) && !entered) {
            link->admitted();
            joinedAt = std::chrono::steady_clock::now();
            entered = true;
            connecting = false;
            if (native)
                beats();
            work.emit({Kind::Joined, {}, native ? "Joined native WinMX room (legacy cipher)" : "Joined cleartext WinMX frame fixture"});
            return;
        }
        // A host can send somebody elsewhere, or say why not, instead of letting them in.
        if (!entered && !(native && (type == 0x0190 || type == 0x00d2 || type == 0x00d3 || type == 0x00cb)))
            return;

        Reader fields{payload};
        std::string name, text;
        const auto newer = generation == WinMxChatGeneration::V353;
        switch (type) {
        case 0x0068:
            if (newer && (payload.empty() || (native && payload == std::string_view("\0", 1))))
                work.emit({Kind::Notice, {}, "Peer advertised 3.53 frames"});
            break;
        case 0x006e: case 0x006f: case 0x0071: case 0x0072: case 0x0075: {
            const bool ranked = type >= 0x0071;
            RoomEvent user{Kind::User, {}, {}};
            if ((!native && !newer && ranked) || !fields.chatName(user.name, maxName) || !fields.member(user) ||
                fields.bytes.size() != (type == 0x0075 ? 5u : ranked ? 1u : 0u))
                break;
            user.rank = ranked ? static_cast<unsigned char>(fields.bytes.front()) : -1;
            // 0x006F and 0x0072 list people already present.
            user.entered = type != 0x006f && type != 0x0072;
            work.emit(std::move(user));
            break;
        }
        case 0x0073:
            if ((native || newer) && fields.chatName(name, maxName) && fields.bytes.size() == 6)
                work.emit({Kind::Left, name, {}});
            break;
        case 0x0070: case 0x0074:
            if ((newer || type == 0x0070) && fields.chatName(name, maxName) && fields.skip(6)) {
                RoomEvent renamed{Kind::Rename, name, {}};
                if (fields.chatName(renamed.text, maxName) && fields.member(renamed) &&
                    fields.bytes.size() == (type == 0x0074 ? 1u : 0u)) {
                    renamed.rank = type == 0x0074 ? static_cast<unsigned char>(fields.bytes.front()) : -1;
                    work.emit(std::move(renamed));
                }
            }
            break;
        case 0xfde8:
            // Hosts put "00" or the number of the message into it, or nothing. Two sides that
            // answer each other at once would never stop.
            ++keepalivesIn;
            if (native && std::chrono::steady_clock::now() - link->lastOut >= quiet / 4) {
                ++keepalivesOut;
                link->send(type, {});
            }
            break;
        case 0x00c9: {
            const auto deliver = [&](Reader reader, bool prefixed) {
                std::string who, body;
                if (prefixed && !reader.skip(2))
                    return false;
                if (!reader.chatName(who, maxName) || !reader.chatText(body, 1000) || reader.bytes.size() > 1)
                    return false;
                if (prefixed) {
                    const auto inner = static_cast<unsigned char>(payload[0]) |
                                       (static_cast<unsigned char>(payload[1]) << 8);
                    if (inner != static_cast<int>(who.size() + body.size() + 2) &&
                        inner != static_cast<int>(body.size()) && inner != static_cast<int>(body.size() + 1))
                        work.emit({Kind::Notice, {}, "Unrecognized 3.31 inner text length"});
                }
                work.emit({Kind::Message, std::move(who), std::move(body)});
                return true;
            };
            if (!(native && deliver(fields, false)))
                deliver(Reader{payload}, true);
            break;
        }
        case 0x00cb:
            // A room server speaks through an action frame without a user name.
            // The name ">" marks administrator text.
            if (!payload.empty() && payload.front() == '\0') {
                fields.skip(1);
                if (fields.chatText(text, 1500))
                    work.emit({Kind::Server, {}, text});
            } else if (fields.chatName(name, maxName) && fields.chatText(text, 1500) && fields.bytes.size() <= 1) {
                work.emit({name == ">" ? Kind::Admin : Kind::Action, name, text});
            }
            break;
        case 0x00d3:
            if (native && newer && fields.chatText(text, 1500) && fields.bytes.size() <= 1)
                work.emit({Kind::Admin, {}, text});
            break;
        case 0x00d2:
            // 3.53 servers relay participant text here. A colour byte or a
            // trailing rank must not discard the frame.
            if (newer && fields.chatText(text, 1500, true))
                work.emit({Kind::Formatted, {}, text});
            break;
        case 0x0078: case 0x012c:
            if (fields.chatText(text, maxBody, true) && fields.bytes.size() <= 1)
                work.emit({type == 0x0078 ? Kind::Motd : Kind::Topic, {}, text});
            break;
        case 0x012d:
            if (fields.chatText(text, maxName) && fields.bytes.empty())
                work.emit({Kind::Channel, {}, text});
            break;
        case 0x0190:
            work.emit({Kind::Redirect, {}, destination(payload)}); // Empty if it cannot be read.
            break;
        default:
            ++ignored;
            break;
        }
    }

    void connect(WinMxRoomEndpoint room, asio::ip::address address, std::string nickname)
    {
        generation = room.generation;
        auto link = std::make_shared<Link>(work.io);
        active = link;
        keepalivesIn = keepalivesOut = ignored = 0;
        link->ended = [this, own = link.get()](std::string reason, RoomEnd end) {
            publish(*own);
            // Being closed before the login was accepted is how hosts say no. There is no message for it.
            if (!entered && end != RoomEnd::Left && end != RoomEnd::Unreachable)
                end = end == RoomEnd::Closed || own->stage == "room admission" ? RoomEnd::Refused : RoomEnd::Unreachable;
            entered = false;
            connecting = false;
            beat.cancel();
            active.reset();
            RoomEvent event{Kind::Status, {}, std::move(reason)};
            event.end = end;
            work.emit(std::move(event));
        };
        link->packet = [this, peer = std::weak_ptr<Link>(link)](std::uint16_t type, std::string_view payload) {
            if (auto current = peer.lock())
                packet(current, type, payload);
        };
        work.emit({Kind::Status, room.room, native ? "Connecting over the legacy WinMX cipher" : "Connecting to loopback cleartext frame fixture"});
        link->stage = "room TCP connection";
        link->deadline(setup);
        link->socket.async_connect({address, room.endpoint.port},
            [this, link, room = std::move(room), nickname = std::move(nickname)](std::error_code error) {
                if (active != link)
                    return;
                if (error) {
                    link->error = error.value();
                    link->close("Room connect failed: " + error.message(), RoomEnd::Unreachable);
                    return;
                }
                link->socket.set_option(tcp::no_delay(true), error);
                link->socket.set_option(asio::socket_base::keep_alive(true), error);
                link->deadline(setup);
                link->stage = "room admission";
                auto login = [this, link, room = std::move(room), nickname = std::move(nickname)] {
                    link->deadline(setup);
                    auto name = native ? roomToken(room.room, room.endpoint.port) : room.room;
                    if (generation == WinMxChatGeneration::V353)
                        link->send(0x13ed, "1");
                    // 0x13EE is the documented 3.53 notice that this join followed
                    // a redirect. A normal join, including the headless fixture, does not send it.
                    if (room.arrivedByRedirect && generation == WinMxChatGeneration::V353)
                        link->send(0x13ee, z(room.redirectedFrom.empty() ? name : room.redirectedFrom));
                    auto request = z(std::move(name));
                    word(request, room.lineType);
                    asio::error_code error;
                    const auto ip = asio::ip::make_address_v4(room.primary.host, error).to_bytes();
                    request.append(reinterpret_cast<const char *>(ip.data()), ip.size());
                    word(request, error ? 0 : room.primary.udpPort);
                    word(request, room.sharedFiles & 0xffff);
                    word(request, room.sharedFiles >> 16);
                    link->send(0x0064, request + z(nickname));
                    link->read();
                };
                if (native)
                    link->handshake(winmx_cipher::Role::Client, std::move(login));
                else
                    login();
            });
    }
};

FixtureChatClient::FixtureChatClient(RoomTransport mode) : impl(std::make_unique<Impl>(mode)) {}
FixtureChatClient::~FixtureChatClient() = default;

bool FixtureChatClient::connect(WinMxRoomEndpoint room, std::string nickname)
{
    std::error_code error;
    const auto host = room.endpoint.host == "localhost" ? "127.0.0.1" : room.endpoint.host;
    const auto address = asio::ip::make_address(host, error);
    if (room.communityRules) {
        const auto verified = communityRoom(room.room, room.communityRules, room.assignedName);
        if (!impl->native || !verified || verified->endpoint.host != host ||
            verified->endpoint.port != room.endpoint.port)
            return false;
    } else if (!address.is_loopback()) {
        return false;
    }
    if (error || !room.endpoint.port ||
        room.endpoint.encryption != EncryptionPolicy::AllowUnencrypted ||
        !valid(room.room, maxName) || !valid(nickname, maxName) ||
        impl->entered || impl->connecting.exchange(true))
        return false;
    if (impl->work.post([p = impl.get(), room = std::move(room), address, nickname = std::move(nickname)]() mutable {
            p->connect(std::move(room), address, std::move(nickname));
        }))
        return true;
    impl->connecting = false;
    return false;
}

void FixtureChatClient::disconnect()
{
    asio::post(impl->work.io, [p = impl.get()] {
        if (auto link = p->active)
            link->close("Disconnected from room", RoomEnd::Left);
    });
}

bool FixtureChatClient::send(std::string message)
{
    return joined() && valid(message, 1000) && impl->work.post([p = impl.get(), message = std::move(message)] {
        if (!p->entered || !p->active)
            return;
        // A 3.53 client sends all its text as 0x1450. wpnchatd closes the
        // connection of a 3.53 member that sends 0x00C8, and WinPy uses 0x1450.
        // A 3.31 client sends 0x00C8 with one rank byte, 0 for a participant.
        auto body = p->native ? legacyWire(message) : message;
        if (p->generation == WinMxChatGeneration::V353) {
            p->active->send(0x1450, z(std::move(body)));
            return;
        }
        p->active->send(0x00c8, z(std::move(body)) + '\0');
    });
}

bool FixtureChatClient::sendAction(std::string message)
{
    return joined() && impl->generation == WinMxChatGeneration::V331 && valid(message, 1000) &&
           impl->work.post([p = impl.get(), message = std::move(message)] {
               if (p->entered && p->active && p->generation == WinMxChatGeneration::V331)
                   p->active->send(0x00ca, z(message));
           });
}

bool FixtureChatClient::sendCommand(std::string text)
{
    // 3.53 passes typed commands to the room server as raw text.
    return joined() && impl->native && impl->generation == WinMxChatGeneration::V353 && valid(text, 1000) &&
           impl->work.post([p = impl.get(), text = std::move(text)] {
               if (p->entered && p->active)
                   p->active->send(0x1450, z(legacyWire(text)));
           });
}

bool FixtureChatClient::rename(std::string nickname)
{
    return joined() && valid(nickname, maxName) && impl->work.post([p = impl.get(), nickname = std::move(nickname)] {
        if (p->entered && p->active)
            p->active->send(0x0065, std::string(12, '\0') + z(nickname));
    });
}

bool FixtureChatClient::joined() const { return impl->entered; }

RoomStats FixtureChatClient::stats() const
{
    std::lock_guard lock(impl->mutex);
    return impl->shown;
}

void FixtureChatClient::setPace(std::chrono::milliseconds quiet, std::chrono::milliseconds gone)
{
    asio::post(impl->work.io, [p = impl.get(), quiet, gone] {
        p->quiet = quiet;
        p->gone = gone;
    });
}

std::vector<RoomEvent> FixtureChatClient::drain() { return impl->work.drain(); }

} // namespace ironmx
