// A whole small network on 127.0.0.1 for looking at the desktop: a primary,
// people who share generated files, and people who talk in a room. The room
// server is a separate program, so the coloured text comes from other software.
//
//   ironmx-demo-network RELAY-PORT ROOM-NAME ROOM-PORT EMPTY-FOLDER

#include "ironmx/traffic.h"
#include "ironmx/winmx_chat.h"
#include "ironmx/wpn_hub.h"
#include "wpn_relay.h"

#include <csignal>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <random>
#include <set>

using namespace ironmx;
using namespace std::chrono_literals;
namespace fs = std::filesystem;

namespace {

volatile std::sig_atomic_t stopping = 0;

// Valid MP3 frame headers around noise: 128 kbps or 192 kbps, 44.1 kHz.
void makeMp3(const fs::path &file, std::size_t size, unsigned seed, bool good)
{
    std::mt19937 engine(seed);
    std::string data;
    const std::size_t frame = good ? 626 : 417;
    while (data.size() < size) {
        std::string part(frame, '\0');
        for (auto &c : part)
            c = static_cast<char>(engine() & 0x7f);
        part.replace(0, 4, good ? std::string("\xff\xfb\xb0\x00", 4) : std::string("\xff\xfb\x90\x00", 4));
        data += part;
    }
    std::ofstream(file, std::ios::binary) << data;
}

struct Person {
    WpnSecondary session;
    std::unique_ptr<WpnHub> hub;
    std::shared_ptr<DataPort> port;
    std::string name;
    fs::path inbox;
    std::set<std::string> taken;

    void step()
    {
        for (const auto &event : session.drain()) {
            if (hub->handle(event))
                continue;
            if (event.kind == SecondaryEvent::Kind::SearchHit && taken.insert(event.path).second) // Something new to upload.
                hub->add({event.user, event.peerId, event.path, event.legacyHash, event.size, event.lineType}, inbox / ("taken " + std::to_string(taken.size())));
            if (event.kind != SecondaryEvent::Kind::PrivateMessage)
                continue;
            session.sendPrivateMessage(event.peerId, event.user, "Hi! #c51#Thanks for the message.#c1# You wrote: " + event.text);
        }
        hub->tick();
    }
};

struct Song { const char *name; std::size_t size; bool good; };
constexpr Song songs[] = {
    {"Iron Gate Demo - 01 - Opening Night.mp3", 5792882, true}, {"Iron Gate Demo - 02 - Slow Modem.mp3", 3900000, false},
    {"Iron Gate Demo - 03 - Signal Tower.mp3", 4400000, true}, {"Iron Gate Demo - 04 - Night Shift.mp3", 2800000, false},
    {"Workshop Band - Copper Wire (Live).mp3", 6100000, true}, {"Workshop Band - Test Tone Blues.mp3", 2300000, false},
    {"Demo Orchestra - Exercise in C.mp3", 3300000, true}, {"Field Recording - Rain on a Tin Roof.mp3", 5100000, false},
};

} // namespace

int main(int argc, char **argv)
{
    if (argc != 5) {
        std::cerr << "ironmx-demo-network RELAY-PORT ROOM-NAME ROOM-PORT EMPTY-FOLDER\n";
        return 2;
    }
    std::signal(SIGTERM, [](int) { stopping = 1; });
    std::signal(SIGINT, [](int) { stopping = 1; });
    const fs::path root = argv[4];
    fs::create_directories(root);
    Relay relay(static_cast<std::uint16_t>(std::atoi(argv[1])));
    const auto token = [](const std::string &name, unsigned port) {
        char digits[14];
        std::snprintf(digits, sizeof digits, "_0100007F%04X", port & 0xffff);
        return name + digits;
    };
    const auto room = token(argv[2], static_cast<unsigned>(std::atoi(argv[3])));
    relay.rooms = {
        {room, 9, 100, "Welcome! #c51#This room is a test on one computer.#c1# Be kind."},
        {token("80s Mix Tape Swap", 7001), 48, 100, "Upload slots open tonight. #c60#No spam.#c1#"},
        {token("Caf\xe9 M\xfcnchen", 7002), 21, 60, "Deutsch, English, Espa\xf1ol"},
        {token("Classic Rock ** Peace **", 7003), 104, 200, "Welcome, rock and roll will never die"},
        {token("Dial-Up Survivors", 7004), 7, 30, "56K and proud of it"},
        {token("Field Recordings", 7005), 3, 40, "Rain, trains, birds and tin roofs"},
        {token("Help Desk", 7006), 12, 255, "Questions about the client. Ask, then wait."},
        {token("Karaoke Chatterbox", 7007), 35, 80, "Friday is request night"},
        {token("Linux Users", 7008), 18, 100, "Native at last"},
        {token("Trivia Night", 7009), 64, 100, "Round 3 starts at 21:00"},
    };
    for (unsigned i = 0; i < 400; ++i) // Enough to scroll and sort.
        relay.rooms.push_back({token("Quiet Room " + std::to_string(i + 1), 8000 + i), (i * 37) % 50, 50 + (i * 13) % 200, "Test entry " + std::to_string(i + 1)});

    const auto store = root / "songs";
    fs::create_directories(store);
    unsigned seed = 1;
    for (const auto &song : songs)
        makeMp3(store / song.name, song.size, seed++, song.good);

    struct Who { const char *name; std::uint16_t line; bool open; unsigned uploads, have; };
    constexpr Who people[] = {{"Marlowe117", 8, true, 3, 0xff}, {"tapehead808", 7, true, 2, 0x5b}, {"Nighthawk412", 4, true, 0, 0x37}, {"cassette_kid199", 10, true, 2, 0x81},
                              {"Greta303", 2, false, 1, 0x0f}, {"oldschool640", 6, true, 0, 0x71}, {"analog.anna225", 9, true, 4, 0xe3}};
    std::vector<std::unique_ptr<Person>> crowd;
    setTrafficLimits(150, 260); // All of them together, so that transfers can be watched.
    for (const auto &who : people) {
        auto person = std::make_unique<Person>();
        person->name = who.name;
        const auto home = root / who.name, shared = home / "Music";
        fs::create_directories(shared);
        person->inbox = home;
        for (std::size_t i = 0; i < std::size(songs); ++i)
            if (who.have >> i & 1 && !fs::exists(shared / songs[i].name))
                fs::create_hard_link(store / songs[i].name, shared / songs[i].name);
        Settings prepare(home / "profile");
        person->hub = std::make_unique<WpnHub>(home / "profile", person->session);
        TransferPreferences preferences;
        preferences.uploads = who.uploads;
        preferences.upKiB = 260;
        person->hub->configure(preferences);
        SecondaryConfig config;
        config.endpoint = {"127.0.0.1", relay.port(), EncryptionPolicy::AllowUnencrypted};
        config.nickname = who.name;
        config.lineType = who.line;
        if (who.open) {
            person->port = std::make_shared<DataPort>(0, true);
            person->hub->setPort(person->port);
            config.incomingPort = person->port->port();
        }
        person->session.connect(config);
        for (int i = 0; i < 400 && person->session.stats().state != SecondaryStats::State::Online; ++i) {
            person->step();
            std::this_thread::sleep_for(10ms);
        }
        const auto index = indexSharedFolders({shared});
        person->hub->share(index.files);
        if (!person->session.publish(prepareWpnShares(index), person->session.stats().sessionId))
            std::cerr << who.name << " could not share\n";
        crowd.push_back(std::move(person));
    }

    std::vector<std::unique_ptr<FixtureChatClient>> talkers;
    for (const auto &person : crowd) {
        WinMxRoomEndpoint endpoint{{"127.0.0.1", static_cast<std::uint16_t>(std::atoi(argv[3])), EncryptionPolicy::AllowUnencrypted}, room, WinMxChatGeneration::V353};
        const auto stats = person->session.stats();
        endpoint.primary = stats.primary;
        endpoint.primary.udpPort = relay.port(); // A cache would have told it.
        endpoint.lineType = stats.lineType;
        endpoint.sharedFiles = 5;
        talkers.push_back(std::make_unique<FixtureChatClient>(RoomTransport::Native));
        talkers.back()->connect(endpoint, stats.assignedName);
        std::this_thread::sleep_for(60ms);
    }
    constexpr const char *lines[] = {
        "Hello everyone", "hey #c53#Marlowe#c1#, how is the new modem?", "#c58#Fast!#c1# Well, #c60#fast#c1# for 2004", "/me puts the kettle on",
        "Anyone have the live version of #c54#Copper Wire#c1#?", "I do, browse me", "#c50#blue #c51#sky #c52#cyan #c54#green #c56#yellow #c57#orange #c58#red #c60#pink #c1#and back to plain",
        "/action is queued at 3", "This is not a code: #cZZ# or #c999# or #c", "Caf\xc3\xa9 au lait, bitte", "Slots are open now", "#c7#Topic blue on black is hard to read, isn't it?",
    };
    std::cout << "ready relay=" << relay.port() << " room=" << room << std::endl;
    std::size_t tick = 0, said = 0;
    while (!stopping) {
        for (auto &person : crowd)
            person->step();
        for (auto &talker : talkers)
            talker->drain();
        if (tick % 600 == 0) // They want whatever the person at the desktop shares as a mixtape.
            for (std::size_t i = 0; i < 3; ++i)
                crowd[i]->session.search(static_cast<std::uint32_t>(tick + 1), "mixtape");
        if (++tick % 250 == 0) {
            const std::string line = lines[said % std::size(lines)];
            auto &talker = *talkers[(said * 3) % talkers.size()];
            line[0] == '/' ? talker.sendCommand(line) : talker.send(line);
            ++said;
        }
        std::this_thread::sleep_for(8ms);
    }
    return 0;
}
