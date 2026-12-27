#include "ironmx/chat_colours.h"
#include "room_console.h"
#include "ironmx/winmx_chat.h"

#include <atomic>
#include <charconv>
#include <chrono>
#include <iostream>
#include <thread>
#include <utility>

namespace {

unsigned integer(const std::string &text, unsigned limit)
{
    unsigned value = 0;
    const auto result = std::from_chars(text.data(), text.data() + text.size(), value);
    if (result.ec != std::errc{} || result.ptr != text.data() + text.size() || value > limit)
        throw std::invalid_argument("Invalid room port or capacity");
    return value;
}

template <class Room, class Command>
void interact(Room &room, Command command)
{
    std::atomic<bool> done{false};
    std::thread console([&] {
        while (!done) {
            for (const auto &event : room.drain())
                std::cout << (event.kind == ironmx::RoomEvent::Kind::Action ? "* " + ironmx::plainChat(event.name) + " " :
                              event.name.empty() ? "" : ironmx::plainChat(event.name) + ": ") << ironmx::plainChat(event.text) << '\n';
            std::cout.flush();
            std::this_thread::sleep_for(std::chrono::milliseconds(40));
        }
    });
    try {
        std::string line;
        while (std::getline(std::cin, line) && line != "/quit")
            if (!command(line))
                std::cerr << "Room command unavailable or invalid\n";
    } catch (...) {
        done = true;
        console.join();
        throw;
    }
    done = true;
    console.join();
}

} // namespace

int runRoomFixture(int argc, char **argv)
{
    using namespace ironmx;
    const std::string mode = argv[1];
    const bool native = mode == "host-room" || mode == "join-room";
    const auto transport = native ? RoomTransport::Native : RoomTransport::FrameFixture;
    if (argc < 3 || std::string_view(argv[2]) != "--allow-unencrypted")
        throw std::invalid_argument("WinMX chat uses a legacy transport and requires --allow-unencrypted");
    if ((mode == "host-room-fixture" || mode == "host-room") && (argc == 8 || argc == 9)) {
        RoomHostConfig config;
        config.port = static_cast<std::uint16_t>(integer(argv[3], 65535));
        config.room = argv[4];
        config.topic = argv[5];
        config.motd = argv[6];
        config.capacity = integer(argv[7], 48);
        config.encryption = EncryptionPolicy::AllowUnencrypted;
        if (argc == 9)
            config.logFile = std::filesystem::u8path(argv[8]);
        FixtureRoomHost host(transport);
        const auto port = host.start(config);
        std::cout << (native ? "Native WinMX chat (legacy cipher) hosting on 127.0.0.1:" :
                              "Cleartext WinMX frame fixture hosting on 127.0.0.1:") << port << '\n' << std::flush;
        interact(host, [&](const auto &line) {
            for (const auto *key : {"/topic", "/motd"}) {
                const std::string command(key);
                if (line == command || line.rfind(command + " ", 0) == 0) {
                    auto text = line.size() > command.size() ? line.substr(command.size() + 1) : "";
                    auto &field = command == "/topic" ? config.topic : config.motd;
                    auto previous = std::exchange(field, std::move(text));
                    if (host.setRoomText(config.topic, config.motd))
                        return true;
                    field = std::move(previous);
                    return false;
                }
            }
            if (native && !line.empty() && line.front() != '/')
                return host.send(line);
            const auto position = line.find(' ');
            if (position == line.npos)
                return false;
            const auto command = line.substr(0, position);
            const auto nickname = line.substr(position + 1);
            for (const auto &item : {std::pair{"/kick", RoomModeration::Kick}, {"/ban", RoomModeration::Ban},
                                     {"/unban", RoomModeration::Unban}, {"/mute", RoomModeration::Mute},
                                     {"/unmute", RoomModeration::Unmute}})
                if (command == item.first)
                    return host.moderate(item.second, nickname);
            return false;
        });
        host.stop();
    } else if ((mode == "join-room-fixture" || mode == "join-room") && argc == 8) {
        const std::string generation = argv[7];
        if (generation != "331" && generation != "353")
            throw std::invalid_argument("Choose generation 331 or 353");
        FixtureChatClient client(transport);
        if (!client.connect({{argv[3], static_cast<std::uint16_t>(integer(argv[4], 65535)),
                              EncryptionPolicy::AllowUnencrypted}, argv[5],
                             generation == "331" ? WinMxChatGeneration::V331 : WinMxChatGeneration::V353},
                            argv[6]))
            throw std::invalid_argument("Invalid loopback room endpoint, room name or nickname");
        interact(client, [&](const auto &line) {
            if (line.rfind("/nick ", 0) == 0)
                return client.rename(line.substr(6));
            if (line.rfind("/me ", 0) == 0)
                return client.sendAction(line.substr(4));
            return client.send(line);
        });
        client.disconnect();
    } else {
        throw std::invalid_argument("See --help for room fixture arguments");
    }
    return 0;
}
