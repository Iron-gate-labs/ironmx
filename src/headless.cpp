#include "ironmx/settings.h"
#include "alpha_build.h"
#include "nap_console.h"
#include "room_console.h"
#include "wpn_console.h"
#include "wpn_transfer_console.h"

#include <iostream>
#include <string_view>

namespace {

constexpr auto usage =
    "Usage: ironmx-headless --state-dir PATH status\n"
    "       ironmx-headless --state-dir PATH appearance system|classic|dark|custom\n"
    "       ironmx-headless --state-dir PATH fixtures on|off\n"
    "       ironmx-headless --state-dir PATH servers|add-server HOST PORT NETWORK USER\n"
    "       ironmx-headless --state-dir PATH import-wsx|export-wsx FILE\n"
    "       ironmx-headless --state-dir PATH import-directory|export-directory FILE\n"
    "       ironmx-headless --state-dir PATH probe-server ID --tcp-only [--loopback]\n"
    "       ironmx-headless --state-dir PATH console ID --allow-unencrypted [--loopback]\n"
    "       ironmx-headless --state-dir PATH add-share|remove-share DIRECTORY\n"
    "       ironmx-headless --state-dir PATH share-filter DIRECTORY EXTENSIONS recursive|flat\n"
    "       ironmx-headless --state-dir PATH index-shares\n"
    "       ironmx-headless --state-dir PATH transfer-limits KIB_PER_SECOND UPLOADS_PER_USER\n"
    "       ironmx-headless --state-dir PATH transfers\n"
    "       ironmx-headless --state-dir PATH queue ID PEER SIZE HASH REMOTE_PATH DESTINATION\n"
    "       ironmx-headless wpn-transfer --allow-unencrypted PROFILE COMMAND ...\n"
    "       ironmx-headless wpn-primary --test-network FILE NICK [bind=IP] [tcp=PORT] [udp=PORT] [links=N] [secondaries=N]\n"
    "                       [rate=KIB] [searches=N] [memory=MIB] [pending=N] [timeout=S] [room=NAME]\n"
    "       ironmx-headless wpn-secondary --allow-unencrypted HOST PORT NICK [LINE-TYPE [DATA-PORT [RETRIES]]]\n"
    "       ironmx-headless wpn-secondary --allow-unencrypted --cache HOST:PORT[,HOST:PORT] NICK [LINE-TYPE [DATA-PORT [RETRIES]]]\n"
    "       ironmx-headless wpn-secondary --allow-unencrypted --test-network FILE NICK [LINE-TYPE [DATA-PORT]]\n"
    "       ironmx-headless host-room --allow-unencrypted PORT ROOM TOPIC MOTD CAPACITY [LOG]\n"
    "       ironmx-headless join-room --allow-unencrypted HOST PORT ROOM NICK 331|353\n"
    "       ironmx-headless host-room-fixture --allow-unencrypted PORT ROOM TOPIC MOTD CAPACITY [LOG]\n"
    "       ironmx-headless join-room-fixture --allow-unencrypted HOST PORT ROOM NICK 331|353\n";

} // namespace

int main(int argc, char **argv)
{
    using namespace ironmx;
    if (argc == 2 && std::string_view(argv[1]) == "--version") {
        std::cout << "IronMX " << ironmx::build::release << '\n';
        return 0;
    }
    if (argc == 2 && std::string_view(argv[1]) == "--help") {
        std::cout << usage;
        return 0;
    }
    if (argc >= 2 && std::string_view(argv[1]) == "wpn-transfer") {
        try {
            return runWpnTransferConsole(argc, argv);
        } catch (const std::exception &error) {
            std::cerr << "IronMX: " << error.what() << '\n';
            return 2;
        }
    }
    if (argc >= 2 && (std::string_view(argv[1]) == "wpn-secondary" || std::string_view(argv[1]) == "wpn-primary")) {
        try {
            return std::string_view(argv[1]) == "wpn-primary" ? runWpnPrimaryConsole(argc, argv) : runWpnConsole(argc, argv);
        } catch (const std::exception &error) {
            std::cerr << "IronMX: " << error.what() << '\n';
            return 2;
        }
    }
    if (argc >= 2 && (std::string_view(argv[1]) == "host-room-fixture" ||
                      std::string_view(argv[1]) == "join-room-fixture" ||
                      std::string_view(argv[1]) == "host-room" || std::string_view(argv[1]) == "join-room")) {
        try {
            return runRoomFixture(argc, argv);
        } catch (const std::exception &error) {
            std::cerr << "IronMX: " << error.what() << '\n';
            return 2;
        }
    }
    if (argc < 4 || std::string_view(argv[1]) != "--state-dir" || !*argv[2]) {
        std::cerr << usage;
        return 2;
    }

    const std::string_view command = argv[3];
    const std::string_view value = argc == 5 ? argv[4] : "";
    Appearance appearance = Appearance::System;
    const bool status = command == "status" && argc == 4;
    const bool setAppearance = command == "appearance" && argc == 5 &&
                               parseAppearance(argv[4], appearance);
    const bool setFixtures = command == "fixtures" && argc == 5 &&
                             (value == "on" || value == "off");
    try {
        const auto path = std::filesystem::u8path(argv[2]);
        Settings settings(path);
        if (!status && !setAppearance && !setFixtures) {
            const auto result = runNapCommand(settings, path, argc, argv);
            if (result == 2)
                std::cerr << usage;
            return result;
        }
        if (setAppearance)
            settings.setAppearance(appearance);
        if (setFixtures)
            settings.setFixtures(value == "on");
        const auto preferences = settings.load();
        std::cout << "Network: offline\n"
                  << "Appearance: " << appearanceId(preferences.appearance) << '\n'
                  << "Offline fixtures: " << (preferences.showFixtures ? "on" : "off") << '\n';
    } catch (const std::exception &error) {
        std::cerr << "IronMX: " << error.what() << '\n';
        return 1;
    }
}
