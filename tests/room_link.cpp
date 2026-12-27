// The channel connection against a host written with plain sockets: signs of life, redirects,
// pieces of frames, and every way in which a connection can end.
#include "ironmx/room_return.h"
#include "winmx_cipher.h"

#include <algorithm>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <thread>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

using namespace ironmx;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
using Kind = RoomEvent::Kind;

namespace {

void require(bool condition, const std::string &what)
{
    if (!condition)
        throw std::runtime_error(what);
}

struct Host {
    int listener = -1, peer = -1;
    std::uint16_t port = 0;
    winmx_cipher::Keys keys{};
    std::vector<std::pair<std::uint16_t, std::string>> login;

    Host()
    {
        listener = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in at{};
        at.sin_family = AF_INET;
        at.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t size = sizeof(at);
        require(!::bind(listener, reinterpret_cast<sockaddr *>(&at), size) && !::listen(listener, 4) &&
                !::getsockname(listener, reinterpret_cast<sockaddr *>(&at), &size), "Listen");
        port = ntohs(at.sin_port);
    }
    ~Host() { drop(); ::close(listener); }

    void drop(bool hard = false)
    {
        if (peer < 0)
            return;
        if (hard) {
            const linger now{1, 0};
            ::setsockopt(peer, SOL_SOCKET, SO_LINGER, &now, sizeof(now));
        }
        ::close(peer);
        peer = -1;
    }

    bool waiting(int fd, int ms) const
    {
        pollfd item{fd, POLLIN, 0};
        return ::poll(&item, 1, ms) == 1;
    }

    void take(void *data, std::size_t count)
    {
        auto *out = static_cast<char *>(data);
        while (count) {
            require(waiting(peer, 5000), "The client sent nothing");
            const auto got = ::recv(peer, out, count, 0);
            require(got > 0, "The client went away");
            out += got;
            count -= static_cast<std::size_t>(got);
        }
    }
    void put(const std::string &bytes) { require(::send(peer, bytes.data(), bytes.size(), MSG_NOSIGNAL) == static_cast<ssize_t>(bytes.size()), "Send"); }

    std::pair<std::uint16_t, std::string> read()
    {
        std::string head(4, '\0');
        take(head.data(), 4);
        winmx_cipher::decrypt(head.data(), 4, keys.receive);
        const auto number = [&](int i) { return static_cast<std::uint16_t>(static_cast<unsigned char>(head[i]) | static_cast<unsigned char>(head[i + 1]) << 8); };
        std::string body(number(2), '\0');
        if (!body.empty())
            take(body.data(), body.size());
        winmx_cipher::decrypt(body.data(), body.size(), keys.receive);
        return {number(0), body};
    }

    std::string frame(std::uint16_t type, const std::string &payload)
    {
        auto bytes = *encodeFrame(LegacyWire::Wpn, type, payload);
        winmx_cipher::encrypt(bytes.data(), bytes.size(), keys.transmit);
        return bytes;
    }
    void write(std::uint16_t type, const std::string &payload = {}) { put(frame(type, payload)); }

    // Up to the login of the client, which is kept.
    void meet()
    {
        require(waiting(listener, 5000), "The client connected");
        peer = ::accept(listener, nullptr, nullptr);
        const int yes = 1;
        ::setsockopt(peer, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof(yes));
        winmx_cipher::Block block{}, theirs{};
        for (std::size_t i = 0; i < block.size(); ++i)
            block[i] = static_cast<unsigned char>(i * 37 + port);
        winmx_cipher::makeBlock(block, winmx_cipher::Role::Server);
        put("1" + std::string(block.begin(), block.end()));
        take(theirs.data(), theirs.size());
        require(winmx_cipher::isBlock(theirs, winmx_cipher::Role::Client), "Key block");
        keys = winmx_cipher::serverKeys(block);
        login.clear();
        do {
            login.push_back(read());
        } while (login.back().first != 0x0064);
    }
    void admit() { meet(); write(0x0066, "1"); write(0x0068, "1"); }

    WinMxRoomEndpoint room(const std::string &name = "Lab", WinMxChatGeneration generation = WinMxChatGeneration::V353) const
    {
        return {{"127.0.0.1", port, EncryptionPolicy::AllowUnencrypted}, name, generation};
    }
};

struct Guest {
    FixtureChatClient client{RoomTransport::Native};
    std::vector<RoomEvent> seen;

    RoomEvent wait(Kind kind, const std::string &text = {}, std::chrono::milliseconds time = 5s)
    {
        for (const auto until = Clock::now() + time; Clock::now() < until; std::this_thread::sleep_for(5ms)) {
            for (auto &event : client.drain())
                seen.push_back(std::move(event));
            for (auto it = seen.begin(); it != seen.end(); ++it)
                if (it->kind == kind && it->text.find(text) != it->text.npos && (kind != Kind::Status || it->end != RoomEnd::None)) {
                    auto found = *it;
                    seen.erase(it);
                    return found;
                }
        }
        throw std::runtime_error("No event " + std::to_string(static_cast<int>(kind)) + " " + text);
    }
    void enter(Host &host) { require(client.connect(host.room(), "Nick111_12345"), "Connect"); host.admit(); wait(Kind::Joined); }
};

void alive()
{
    Host host;
    Guest guest;
    guest.client.setPace(400ms, 1500ms);
    guest.enter(host);
    // A reader who never writes gives signs of life by itself.
    for (int i = 0; i < 3; ++i) {
        const auto frame = host.read();
        require(frame.first == 0xfde8 && frame.second.empty(), "A sign of life of the client");
    }
    require(guest.client.joined(), "A host that never sends signs of life is not given up");
    // Hosts of today put something into theirs.
    std::this_thread::sleep_for(150ms);
    host.write(0xfde8, std::string("\xe8\xfd\0\0", 4));
    const auto asked = Clock::now();
    require(host.read().first == 0xfde8 && Clock::now() - asked < 200ms, "An answer to a sign of life with contents");
    // A host that answers every answer must not start an endless exchange.
    int answers = 0;
    for (const auto until = Clock::now() + 1s; Clock::now() < until;) {
        host.write(0xfde8, std::string(1, '\0'));
        if (host.waiting(host.peer, 10) && host.read().first == 0xfde8)
            ++answers;
    }
    require(answers >= 1 && answers <= 12, "Answers stay rare: " + std::to_string(answers));
    // Now the host falls silent without closing, as after a power cut.
    const auto end = guest.wait(Kind::Status);
    const auto stats = guest.client.stats();
    require(end.end == RoomEnd::Silent && stats.keepalivesIn > 3 && stats.keepalivesOut > 3, "A silent host is noticed");
}

void pieces()
{
    Host host;
    Guest guest;
    require(guest.client.connect(host.room(), "Nick111_12345"), "Connect");
    host.meet();
    std::string all; // One after the other, since the cipher goes on from frame to frame.
    all += host.frame(0x0066, "1");
    all += host.frame(0x0068, "1");
    all += host.frame(0x012c, std::string("Topic\0", 6));
    all += host.frame(0x3400, std::string(75, '\x01')); // Extensions of some hosts.
    all += host.frame(0x9904, "#c%d#");
    for (const char c : all) { // One byte in each packet.
        host.put(std::string(1, c));
        std::this_thread::sleep_for(200us);
    }
    guest.wait(Kind::Joined);
    guest.wait(Kind::Topic, "Topic");
    std::string many; // A hundred lines at once, cut in the middle of a header.
    for (int i = 0; i < 100; ++i)
        many += host.frame(0x00d2, std::string("\x03\x02<Ann\x03\x02> \x03\x01line ") + std::to_string(i) + '\0');
    host.put(many.substr(0, many.size() - 42));
    std::this_thread::sleep_for(100ms);
    host.put(many.substr(many.size() - 42));
    guest.wait(Kind::Formatted, "line 0");
    const auto last = guest.wait(Kind::Formatted, "line 99");
    require(last.text.find("\x03\x02<Ann") == 0, "Colours arrive");
    // Things we cannot read must not end the connection.
    host.write(0x0072, "no zero");
    host.write(0x00c9, "");
    host.write(0x0074, std::string("Old\0", 4));
    host.write(0x4242, std::string(3000, 'x'));
    host.write(0x00d2, std::string("still here\0", 11));
    guest.wait(Kind::Formatted, "still here");
    require(guest.client.stats().framesIn == 0 || guest.client.joined(), "Joined");
    require(guest.client.send("answer") && host.read().second.find("answer") == 0, "The cipher is in step in both directions");
    // A slow line: the rest of a frame comes after nine seconds.
    const auto slow = host.frame(0x00d2, std::string("slow line\0", 10));
    host.put(slow.substr(0, 6));
    std::this_thread::sleep_for(9s);
    host.put(slow.substr(6));
    guest.wait(Kind::Formatted, "slow line");
}

void redirects()
{
    const std::string target = "New Place_0100007F1A2B";
    {
        Host host;
        Guest guest;
        guest.enter(host);
        host.write(0x0190, target); // As the original host sends it.
        require(guest.wait(Kind::Redirect).text == target, "Without a zero at the end");
        host.write(0x0190, target + std::string("\0\x01\x02", 3));
        require(guest.wait(Kind::Redirect).text == target, "With a zero and more after it");
        host.write(0x0190, "\x03\x04New \x03\x02Place_0100007F1A2B");
        require(guest.wait(Kind::Redirect).text == target, "With colours");
        host.write(0x0190, std::string("M\xfcnchen!_0100007F1A2B"));
        require(guest.wait(Kind::Redirect).text == "M\xfcnchen!_0100007F1A2B", "Letters of old character sets stay");
        host.write(0x0190);
        host.write(0x0190, std::string(3000, 'x'));
        require(guest.wait(Kind::Redirect).text.empty() && guest.wait(Kind::Redirect).text.empty(), "Unreadable ones have no destination");
        require(guest.client.joined(), "The connection stays until we go");
    }
    for (const auto generation : {WinMxChatGeneration::V353, WinMxChatGeneration::V331}) { // Before we are in.
        Host host;
        Guest guest;
        require(guest.client.connect(host.room("Lab", generation), "Nick111_12345"), "Connect");
        host.meet();
        if (generation == WinMxChatGeneration::V353)
            host.write(0x00d2, std::string("This channel has moved\0", 23));
        else // System lines have another form for old clients.
            host.write(0x00cb, std::string("\0This channel has moved\0", 24));
        host.write(0x0190, target);
        host.drop();
        guest.wait(generation == WinMxChatGeneration::V353 ? Kind::Formatted : Kind::Server, "has moved");
        require(guest.wait(Kind::Redirect).text == target, "Instead of the login");
        require(guest.wait(Kind::Status).end == RoomEnd::Refused, "Then it closes");
    }
    // The next host hears where we come from, and gets the same name.
    Host next;
    Guest guest;
    auto room = next.room("New Place");
    room.arrivedByRedirect = true;
    room.redirectedFrom = "Lab_0100007F0001";
    require(guest.client.connect(room, "Nick111_12345"), "Connect");
    next.admit();
    guest.wait(Kind::Joined);
    require(next.login.size() == 3 && next.login[0].first == 0x13ed && next.login[1] == std::pair<std::uint16_t, std::string>{0x13ee, std::string("Lab_0100007F0001\0", 17)} &&
            next.login[2].second.find("New Place_0100007F") == 0 && next.login[2].second.find("Nick111_12345") != std::string::npos, "The login after a redirect");
    next.write(0x0072, std::string("Ann111_11111\0", 13) + std::string(13, '\0'));
    next.write(0x00d2, "\x03\x04hello");
    guest.wait(Kind::User);
    require(guest.wait(Kind::Formatted).text == "\x03\x04hello" && guest.client.send("hi") && next.read().second.find("hi") == 0, "The channel works");
}

void endings()
{
    {
        Host host;
        Guest guest;
        guest.enter(host);
        host.drop();
        require(guest.wait(Kind::Status).end == RoomEnd::Closed && !guest.client.joined(), "Closed by the host");
        guest.enter(host); // The same object can connect again.
        host.drop(true);
        const auto end = guest.wait(Kind::Status);
        require(end.end == RoomEnd::Lost && guest.client.stats().error == ECONNRESET, "Reset");
        guest.enter(host);
        guest.client.disconnect();
        require(guest.wait(Kind::Status).end == RoomEnd::Left, "Left");
        require(guest.client.connect(host.room(), "Nick111_12345"), "Connect");
        host.meet();
        host.drop();
        require(guest.wait(Kind::Status).end == RoomEnd::Refused, "Not let in");
    }
    std::uint16_t closed = 0;
    { Host gone; closed = gone.port; }
    Guest guest;
    require(guest.client.connect({{"127.0.0.1", closed, EncryptionPolicy::AllowUnencrypted}, "Lab", WinMxChatGeneration::V353}, "Nick111_12345"), "Connect");
    require(guest.wait(Kind::Status).end == RoomEnd::Unreachable, "Nobody there");
}

void plan()
{
    using Hop = RoomReturn::Hop;
    const auto t = Clock::now();
    RoomReturn plan;
    plan.begin("A_1");
    require(!plan.ended(RoomEnd::Unreachable, false, false, t), "A first join that fails is not repeated");
    plan.entered(t);
    long total = 0;
    auto now = t + 10min;
    require(plan.ended(RoomEnd::Lost, false, true, now)->count() == 5, "First pause");
    for (unsigned i = 1; i < RoomReturn::most; ++i) {
        const auto wait = plan.ended(i % 2 ? RoomEnd::Unreachable : RoomEnd::Refused, false, false, now);
        require(wait && wait->count() > total / 2, "Longer pauses");
        total += wait->count();
    }
    require(!plan.ended(RoomEnd::Unreachable, false, false, now) && total < 600, "Then it ends");
    plan.begin("A_1");
    for (const auto end : {RoomEnd::Left, RoomEnd::Closed}) {
        plan.entered(t);
        require(!plan.ended(end, end == RoomEnd::Closed, false, now), "Not after leaving, a kick or a ban");
    }
    plan.entered(t);
    require(!plan.ended(RoomEnd::Closed, false, true, now), "Not when the host closes right after our own line");
    plan.entered(t);
    require(plan.ended(RoomEnd::Closed, false, false, now) && !plan.ended(RoomEnd::Refused, false, false, now), "Not into a host that put us out");
    plan.begin("A_1");
    plan.entered(t);
    require(plan.ended(RoomEnd::Closed, false, false, now).has_value(), "Back after a host's restart");
    plan.entered(now);
    require(!plan.ended(RoomEnd::Closed, false, false, now + 5s), "Not when it puts us out again at once");
    plan.begin("A_1");
    plan.entered(t);
    plan.ended(RoomEnd::Lost, false, false, now);
    plan.entered(now);
    require(plan.ended(RoomEnd::Lost, false, false, now + 3min)->count() == 5, "A good stay starts the pauses anew");

    plan.begin("A_1");
    require(plan.redirect("a_1", t) == Hop::Loop, "To itself");
    require(plan.redirect("B_1", t) == Hop::Go && plan.redirect("A_1", t) == Hop::Loop, "Back and forth");
    require(plan.redirect("C_1", t) == Hop::Go && plan.redirect("D_1", t) == Hop::Go && plan.redirect("E_1", t) == Hop::TooMany, "A long chain");
    plan.begin("A_1");
    require(plan.redirect("A_2", t) == Hop::Go, "The same name at another port");
    plan.entered(t);
    require(plan.redirect("A_1", t + 10s) == Hop::Loop, "Back at once");
    require(plan.redirect("A_1", t + 2h) == Hop::Go, "The channel moves back hours later");

    require(tellsRemoval("\x03\x02Nick111 was kicked by Op", "Nick111_12345") && tellsRemoval("Banned user NICK111_12345 for 5 minutes.", "Nick111_12345") &&
            tellsRemoval("You have been banned", "Nick111_12345") && !tellsRemoval("Other222 was kicked by Op", "Nick111_12345") &&
            !tellsRemoval("Nick111: good evening", "Nick111_12345"), "Words of a host");
}

} // namespace

int main(int argc, char **argv)
{
    const std::string name = argc > 1 ? argv[1] : "";
    try {
        if (name == "alive") alive();
        else if (name == "pieces") pieces();
        else if (name == "redirects") redirects();
        else if (name == "endings") endings();
        else if (name == "plan") plan();
        else throw std::runtime_error("alive, pieces, redirects, endings or plan");
        std::cout << name << " passed\n";
    } catch (const std::exception &error) {
        std::cerr << name << ": " << error.what() << '\n';
        return 1;
    }
}
