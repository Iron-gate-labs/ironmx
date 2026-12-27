#include "ironmx/winmx_chat.h"
#include "ironmx/chat_colours.h"
#include "ironmx/wpn_secondary.h"
#include "winmx_cipher.h"

#include <algorithm>
#include <chrono>
#include <functional>
#include <iostream>
#include <stdexcept>
#include <thread>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

using namespace ironmx;
using namespace std::chrono_literals;
using Kind = RoomEvent::Kind;

void require(bool condition, const char *description)
{
    if (!condition)
        throw std::runtime_error(description);
}

template <class Endpoint>
class Events {
public:
    explicit Events(Endpoint &owned) : endpoint(owned) {}

    bool find(Kind kind, const std::string &name, const std::string &text)
    {
        auto batch = endpoint.drain();
        pending.insert(pending.end(), std::make_move_iterator(batch.begin()), std::make_move_iterator(batch.end()));
        const auto event = std::find_if(pending.begin(), pending.end(), [&](const auto &item) {
            return item.kind == kind && (name.empty() || item.name == name) &&
                   (text.empty() || item.text.find(text) != std::string::npos);
        });
        if (event == pending.end())
            return false;
        pending.erase(event);
        return true;
    }

    void wait(Kind kind, const std::string &name = {}, const std::string &text = {})
    {
        const auto until = std::chrono::steady_clock::now() + 4s;
        while (std::chrono::steady_clock::now() < until) {
            if (find(kind, name, text))
                return;
            std::this_thread::sleep_for(10ms);
        }
        throw std::runtime_error("Missing room event #" + std::to_string(static_cast<int>(kind)) +
                                 " name=" + name + " text=" + text);
    }

private:
    Endpoint &endpoint;
    std::vector<RoomEvent> pending;
};

void readExact(int fd, void *data, std::size_t count)
{
    auto *out = static_cast<unsigned char *>(data);
    while (count) {
        const auto got = ::recv(fd, out, count, 0);
        require(got > 0, "Expected a room frame");
        out += got;
        count -= static_cast<std::size_t>(got);
    }
}

std::pair<std::uint16_t, std::string> readFrame(int fd)
{
    unsigned char header[4];
    readExact(fd, header, 4);
    const auto type = static_cast<std::uint16_t>(header[0] | (header[1] << 8));
    const auto length = static_cast<std::uint16_t>(header[2] | (header[3] << 8));
    std::string body(length, '\0');
    if (length)
        readExact(fd, body.data(), length);
    return {type, std::move(body)};
}

void checkRedirectNotice(bool redirected)
{
    const int listener = ::socket(AF_INET, SOCK_STREAM, 0);
    require(listener >= 0, "Open redirect listener");
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    require(::bind(listener, reinterpret_cast<sockaddr *>(&address), sizeof(address)) == 0, "Bind redirect listener");
    require(::listen(listener, 1) == 0, "Listen for a room join");
    socklen_t length = sizeof(address);
    require(::getsockname(listener, reinterpret_cast<sockaddr *>(&address), &length) == 0, "Read listener port");
    WinMxRoomEndpoint endpoint{{"127.0.0.1", ntohs(address.sin_port), EncryptionPolicy::AllowUnencrypted},
                               "Moved", WinMxChatGeneration::V353};
    endpoint.arrivedByRedirect = redirected;
    endpoint.redirectedFrom = "Before";
    FixtureChatClient client(RoomTransport::FrameFixture);
    require(client.connect(endpoint, "Nick"), "Start room join");
    fd_set ready;
    FD_ZERO(&ready);
    FD_SET(listener, &ready);
    timeval wait{2, 0};
    require(::select(listener + 1, &ready, nullptr, nullptr, &wait) == 1, "Room client connected");
    const int peer = ::accept(listener, nullptr, nullptr);
    require(peer >= 0, "Accept room client");
    timeval receive{2, 0};
    ::setsockopt(peer, SOL_SOCKET, SO_RCVTIMEO, &receive, sizeof(receive));
    const auto indicator = readFrame(peer);
    require(indicator.first == 0x13ed && indicator.second == "1", "3.53 indicator");
    const auto second = readFrame(peer);
    if (redirected) {
        require(second.first == 0x13ee && second.second == std::string("Before\0", 7),
                "0x13EE reports the room that sent us");
        require(readFrame(peer).first == 0x0064, "Join follows the redirect report");
    } else {
        require(second.first == 0x0064, "A normal join does not send 0x13EE");
    }
    client.disconnect();
    ::close(peer);
    ::close(listener);
}

void writeExact(int fd, const void *data, std::size_t count)
{
    auto *out = static_cast<const unsigned char *>(data);
    while (count) {
        const auto sent = ::send(fd, out, count, 0);
        require(sent > 0, "Send room bytes");
        out += sent;
        count -= static_cast<std::size_t>(sent);
    }
}

void writeFrame(int fd, std::uint16_t type, const std::string &payload)
{
    auto frame = encodeFrame(LegacyWire::Wpn, type, payload);
    require(static_cast<bool>(frame), "Encode room frame");
    writeExact(fd, frame->data(), frame->size());
}

int acceptClient(int listener)
{
    fd_set ready;
    FD_ZERO(&ready);
    FD_SET(listener, &ready);
    timeval wait{2, 0};
    require(::select(listener + 1, &ready, nullptr, nullptr, &wait) == 1, "Room client connected");
    const int peer = ::accept(listener, nullptr, nullptr);
    require(peer >= 0, "Accept room client");
    timeval receive{2, 0};
    ::setsockopt(peer, SOL_SOCKET, SO_RCVTIMEO, &receive, sizeof(receive));
    return peer;
}

int listenLoopback(std::uint16_t &port)
{
    const int listener = ::socket(AF_INET, SOCK_STREAM, 0);
    require(listener >= 0, "Open room listener");
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    require(::bind(listener, reinterpret_cast<sockaddr *>(&address), sizeof(address)) == 0, "Bind room listener");
    require(::listen(listener, 1) == 0, "Listen for a room client");
    socklen_t length = sizeof(address);
    require(::getsockname(listener, reinterpret_cast<sockaddr *>(&address), &length) == 0, "Read listener port");
    port = ntohs(address.sin_port);
    return listener;
}

void checkCleartextParticipant()
{
    std::uint16_t port = 0;
    const int listener = listenLoopback(port);
    WinMxRoomEndpoint endpoint{{"127.0.0.1", port, EncryptionPolicy::AllowUnencrypted},
                               "Fixture", WinMxChatGeneration::V353};
    FixtureChatClient client(RoomTransport::FrameFixture);
    Events events(client);
    require(client.connect(endpoint, "Client"), "Start cleartext 3.53 client");
    const int peer = acceptClient(listener);
    require(readFrame(peer).first == 0x13ed, "Cleartext 3.53 indicator");
    require(readFrame(peer).first == 0x0064, "Cleartext join");
    writeFrame(peer, 0x0066, {});
    events.wait(Kind::Joined);
    require(client.send("Hello"), "Send cleartext participant text");
    const auto sent = readFrame(peer);
    require(sent.first == 0x1450 && sent.second == std::string("Hello\0", 6),
            "A 3.53 client sends its text as 0x1450");
    writeFrame(peer, 0x00d2, std::string("Ann: hi \x03there\0\xff", 16));
    events.wait(Kind::Formatted, {}, "hi \x03there");
    const std::string strings = std::string("Pat\0", 4) + std::string("ranked\0", 7);
    std::string prefixed(2, '\0');
    prefixed[0] = static_cast<char>(strings.size());
    writeFrame(peer, 0x00c9, prefixed + strings + '\x07');
    events.wait(Kind::Message, "Pat", "ranked");
    client.disconnect();
    ::close(peer);
    ::close(listener);
}

void checkNativeParticipantWire()
{
    std::uint16_t port = 0;
    const int listener = listenLoopback(port);
    WinMxRoomEndpoint endpoint{{"127.0.0.1", port, EncryptionPolicy::AllowUnencrypted},
                               "Lab", WinMxChatGeneration::V353};
    FixtureChatClient client(RoomTransport::Native);
    Events events(client);
    require(client.connect(endpoint, "Nick"), "Start native 3.53 client");
    const int peer = acceptClient(listener);

    winmx_cipher::Block block{};
    winmx_cipher::makeBlock(block, winmx_cipher::Role::Server);
    unsigned char greeting[17];
    greeting[0] = 0x31;
    std::copy(block.begin(), block.end(), greeting + 1);
    writeExact(peer, greeting, sizeof(greeting));
    unsigned char clientBlock[16];
    readExact(peer, clientBlock, sizeof(clientBlock));
    winmx_cipher::Block received{};
    std::copy(std::begin(clientBlock), std::end(clientBlock), received.begin());
    require(winmx_cipher::isBlock(received, winmx_cipher::Role::Client), "Client key block");
    auto keys = winmx_cipher::serverKeys(block);

    const auto readClear = [&] {
        unsigned char header[4];
        readExact(peer, header, sizeof(header));
        std::string coded(reinterpret_cast<char *>(header), sizeof(header));
        winmx_cipher::decrypt(coded.data(), coded.size(), keys.receive);
        const auto type = static_cast<std::uint16_t>(static_cast<unsigned char>(coded[0]) |
                          (static_cast<unsigned char>(coded[1]) << 8));
        const auto size = static_cast<std::uint16_t>(static_cast<unsigned char>(coded[2]) |
                          (static_cast<unsigned char>(coded[3]) << 8));
        std::string body(size, '\0');
        if (size)
            readExact(peer, body.data(), size);
        winmx_cipher::decrypt(body.data(), body.size(), keys.receive);
        return std::pair<std::uint16_t, std::string>{type, std::move(body)};
    };
    const auto writeClear = [&](std::uint16_t type, const std::string &payload) {
        auto frame = encodeFrame(LegacyWire::Wpn, type, payload);
        require(static_cast<bool>(frame), "Encode native room frame");
        winmx_cipher::encrypt(frame->data(), frame->size(), keys.transmit);
        writeExact(peer, frame->data(), frame->size());
    };

    bool sawJoin = false;
    for (int attempt = 0; attempt < 4 && !sawJoin; ++attempt) {
        const auto frame = readClear();
        require(frame.first != 0x1450, "A join must not be sent as raw text");
        sawJoin = frame.first == 0x0064;
    }
    require(sawJoin, "Native join frame");
    writeClear(0x0066, std::string(1, '\0'));
    events.wait(Kind::Joined);
    require(client.send("live message"), "Send native participant text");
    bool sawText = false;
    for (int attempt = 0; attempt < 4 && !sawText; ++attempt) {
        const auto frame = readClear();
        require(frame.first != 0x00c8, "A 3.53 room refuses 0x00C8");
        if (frame.first == 0x1450) {
            require(frame.second == std::string("live message\0", 13),
                    "Native 0x1450 carries the message alone");
            sawText = true;
        }
    }
    require(sawText, "Native client sent 0x1450");
    writeClear(0x00d2, std::string("Ann: hi \x03there\0\xff", 16));
    events.wait(Kind::Formatted, {}, "hi \x03there");

    // The roster carries the network address, speed, file count and coloured name.
    const auto who = std::string("\x03\x04") + "Ann\x03\x02_1";
    const std::string address("\x7f\0\0\x01\x3b\x41", 6);
    writeClear(0x0075, who + '\0' + address + std::string("\x08\0\x2a\x01\0\0\x01", 7) + std::string(4, '\x01'));
    RoomEvent roster{Kind::Status, {}, {}};
    const auto until = std::chrono::steady_clock::now() + 4s;
    while (roster.kind != Kind::User && std::chrono::steady_clock::now() < until) {
        for (auto &event : client.drain())
            if (event.kind == Kind::User)
                roster = event;
        std::this_thread::sleep_for(5ms);
    }
    require(roster.name == who && roster.peerId == "0100007F413B" && roster.line == 8 &&
            roster.files == 298 && roster.rank == 1 && roster.entered, "Roster identity, speed and file count");
    writeClear(0x006f, std::string("Low\x01\0", 5) + address + std::string(6, '\0'));
    writeClear(0x0072, std::string("Old\0", 4) + std::string(13, '\0'));
    events.wait(Kind::User, "Old");
    require(!events.find(Kind::User, "Low\x01", {}), "A name with other control bytes is refused");

    // Topics, notices, server text and renames keep their colour codes.
    writeClear(0x012c, std::string("\x03\x36") + "Green topic" + '\0');
    events.wait(Kind::Topic, {}, std::string("\x03\x36") + "Green topic");
    writeClear(0x0078, std::string("Welcome\n#c8#all") + '\0');
    events.wait(Kind::Motd, {}, "Welcome #c8#all");
    writeClear(0x00cb, std::string("\0server says hi\0", 16));
    events.wait(Kind::Server, {}, "server says hi");
    writeClear(0x00cb, std::string(">\0operator note\0", 16));
    events.wait(Kind::Admin, {}, "operator note");
    writeClear(0x00d3, std::string("Level 3\0", 8));
    events.wait(Kind::Admin, {}, "Level 3");
    writeClear(0x012d, std::string("New_7F0000011A2B\0", 17));
    events.wait(Kind::Channel, {}, "New_7F0000011A2B");
    writeClear(0x012c, "unterminated topic");
    events.wait(Kind::Topic, {}, "unterminated topic");
    require(client.sendCommand("/login secret"), "Send a room command");
    const auto command = readClear();
    require(command.first == 0x1450 && command.second == std::string("/login secret\0", 14),
            "A typed 3.53 command is raw text");
    client.disconnect();
    ::close(peer);
    ::close(listener);
}

void checkFormatting()
{
    const auto same = [](std::string_view text, std::vector<std::pair<int, std::string>> expected) {
        const auto runs = chatRuns(text);
        if (runs.size() != expected.size())
            return false;
        for (std::size_t i = 0; i < runs.size(); ++i)
            if (runs[i].colour != expected[i].first || runs[i].text != expected[i].second)
                return false;
        return true;
    };
    require(same("plain #1 text # c", {{-1, "plain #1 text # c"}}), "Literal text is untouched");
    require(same("\x03\x02" "Ann\x03\x01: hi", {{2, "Ann"}, {1, ": hi"}}), "Wire colour pairs");
    require(same("#c2#<Ann> #c1#hi", {{2, "<Ann> "}, {1, "hi"}}), "Typed colour codes");
    require(same("#c51#sky", {{51, "sky"}}) && chatColourValue(51) == 0x0080FFu &&
            chatColourValue(75) == 0x400080u && chatColourValue(9) == 0x7F7F7Fu, "Published chart values");
    require(same("\x03\x33sky", {{51, "sky"}}), "The typed number is the wire index");
    // Documented invalid or undocumented input.
    require(same("a\x03\x14" "b", {{-1, "ab"}}), "An unknown index keeps the current colour");
    require(same("#c20#b", {{-1, "b"}}), "An unknown typed index keeps the current colour");
    for (const char *literal : {"#c#x", "#c999#x", "#c0#x", "#c12x", "#cc1#", "#c1", "#c1234#"})
        require(same(literal, {{-1, literal}}), "A malformed typed code stays literal");
    require(same("end\x03", {{-1, "end"}}) && same("\x03", {}) && same("", {}), "A cut-off pair is dropped");
    require(same("\x03\x02\x03\x04x", {{4, "x"}}), "Empty runs are not kept");
    require(same("a\tb\x7f", {{-1, "a b "}}), "Other control bytes become spaces");
    require(plainChat("#c4#J\x03\x05\xf8rg") == "J\xf8rg", "Legacy bytes survive");
    require(cleanChat("x\x03") == "x" && cleanChat("a\nb\x03\x02" "c") == "a b\x03\x02" "c", "Wire cleanup");
    // A hostile stream of codes must stay linear and bounded.
    std::string flood;
    for (int i = 0; i < 200000; ++i)
        flood += i % 2 ? "\x03\x02" : "#c3";
    require(chatRuns(flood).size() <= flood.size(), "Hostile input stays bounded");
}

int main()
{
    try {
        checkFormatting();
        const auto keyword = wpnKeywordSearchBody(1, 0, "sample");
        const std::string published = std::string("\x01\0\0\0", 4) + std::string(4, '\0') +
                                      "sample" + std::string(2, '\0');
        require(keyword == published, "The words of a search are the first of two texts");
        const auto audio = wpnKeywordSearchBody(2, 1, "a");
        require(audio.size() == 11 && static_cast<unsigned char>(audio[6]) == 1,
                "The kind of file is the third byte after the number");
        require(wpnKeywordSearchBody(0, 0, "sample").empty(), "Search id 0 is rejected");
        checkRedirectNotice(false);
        checkRedirectNotice(true);
        checkCleartextParticipant();
        checkNativeParticipantWire();
        FixtureRoomHost host;
        RoomHostConfig config;
        config.room = "IronMX test";
        config.topic = "Topic";
        config.motd = "Welcome";
        config.capacity = 2;
        bool rejected = false;
        try { host.start(config); }
        catch (const std::invalid_argument &) { rejected = true; }
        require(rejected, "Host requires cleartext consent");
        config.encryption = EncryptionPolicy::AllowUnencrypted;
        const auto port = host.start(config);
        FixtureChatClient old, modern, third;
        Events oldEvents(old);
        Events modernEvents(modern);
        Events thirdEvents(third);
        Events hostEvents(host);
        WinMxRoomEndpoint endpoint{{"127.0.0.1", port}, config.room, WinMxChatGeneration::V331};
        require(!old.connect(endpoint, "Alice"), "Client requires cleartext consent");
        endpoint.endpoint.encryption = EncryptionPolicy::AllowUnencrypted;
        auto external = endpoint;
        external.endpoint.host = "192.0.2.1";
        require(!old.connect(external, "Alice"), "External dial is prohibited");
        require(old.connect(endpoint, "Alice"), "Start 3.31 client");
        oldEvents.wait(Kind::Joined);
        oldEvents.wait(Kind::Topic, {}, "Topic");
        oldEvents.wait(Kind::Motd, {}, "Welcome");
        auto latest = endpoint;
        latest.generation = WinMxChatGeneration::V353;
        require(modern.connect(latest, "Bob"), "Start 3.53 client");
        modernEvents.wait(Kind::Joined);
        modernEvents.wait(Kind::Notice, {}, "3.53");
        modernEvents.wait(Kind::User, "Alice");
        oldEvents.wait(Kind::User, "Bob");

        require(old.send("Hello from 3.31"), "Submit 3.31 message");
        modernEvents.wait(Kind::Formatted, {}, "Alice: Hello from 3.31");
        require(modern.send("Hello from 3.53"), "Submit 3.53 message");
        oldEvents.wait(Kind::Message, "Bob", "Hello from 3.53");
        require(modern.send("/login secret"), "Send a command to a hosted room");
        modernEvents.wait(Kind::Server, {}, "This room does not know that command");
        require(modern.send("/action nods"), "Send a 3.53 action");
        oldEvents.wait(Kind::Action, "Bob", "nods");
        require(host.setRoomText("Updated topic", "Updated MOTD"), "Update hosted room text");
        oldEvents.wait(Kind::Topic, {}, "Updated topic");
        oldEvents.wait(Kind::Motd, {}, "Updated MOTD");
        modernEvents.wait(Kind::Topic, {}, "Updated topic");
        modernEvents.wait(Kind::Motd, {}, "Updated MOTD");
        require(old.sendAction("waves"), "3.31 sends documented action");
        oldEvents.wait(Kind::Action, "Alice", "waves");
        modernEvents.wait(Kind::Action, "Alice", "waves");
        require(!modern.sendAction("unsupported outbound action"), "3.53 outbound action remains unsupported");
        require(third.connect(latest, "Third"), "Start capacity probe");
        thirdEvents.wait(Kind::Status, {}, "socket closed");
        require(!third.joined(), "Capacity limit");

        require(modern.rename("Bobby"), "Rename 3.53 peer");
        oldEvents.wait(Kind::Rename, "Bob", "Bobby");
        modernEvents.wait(Kind::Rename, "Bob", "Bobby");
        require(host.moderate(RoomModeration::Mute, "Bobby"), "Mute guest");
        hostEvents.wait(Kind::Notice, "Bobby", "moderation");
        require(modern.send("muted text"), "Send muted text");
        hostEvents.wait(Kind::Notice, "Bobby", "suppressed");
        require(old.send("visible text"), "Send room barrier");
        modernEvents.wait(Kind::Formatted, {}, "visible text");
        require(host.moderate(RoomModeration::Unmute, "Bobby"), "Unmute guest");
        hostEvents.wait(Kind::Notice, "Bobby", "moderation");
        require(modern.send("allowed text"), "Send after unmute");
        oldEvents.wait(Kind::Message, "Bobby", "allowed text");
        require(!oldEvents.find(Kind::Message, "Bobby", "muted text"), "Mute blocks delivery");

        require(host.moderate(RoomModeration::Ban, "Bobby"), "Ban guest");
        modernEvents.wait(Kind::Status, {}, "socket closed");
        require(modern.connect(latest, "Bobby"), "Attempt banned join");
        modernEvents.wait(Kind::Status, {}, "socket closed");
        require(!modern.joined(), "Banned nickname cannot rejoin");
        require(host.moderate(RoomModeration::Unban, "Bobby"), "Unban guest");
        hostEvents.wait(Kind::Notice, "Bobby", "moderation");
        require(modern.connect(latest, "Bobby"), "Rejoin after unban");
        modernEvents.wait(Kind::Joined);
        modernEvents.wait(Kind::Topic, {}, "Updated topic");
        modernEvents.wait(Kind::Motd, {}, "Updated MOTD");
        old.disconnect();
        modernEvents.wait(Kind::Left, "Alice");
        require(host.moderate(RoomModeration::Kick, "Bobby"), "Kick guest");
        modernEvents.wait(Kind::Status, {}, "socket closed");
        host.stop();
        hostEvents.wait(Kind::Status, {}, "stopped");

        std::cout << "Both frame generations, mixed chat, rename, capacity, presence and local moderation passed\n";
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
