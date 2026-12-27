#include "wpn_transfer_console.h"
#include "ironmx/settings.h"
#include "ironmx/wpn_transfer.h"

#include <algorithm>
#include <charconv>
#include <csignal>
#include <iostream>
#include <limits>
#include <mutex>

namespace {

using namespace ironmx;
std::atomic<bool> cancelled{false};
static_assert(std::atomic<bool>::is_always_lock_free, "Signal cancellation must be lock-free");

void interrupt(int) { cancelled = true; }

std::uint64_t number(std::string_view text, std::uint64_t maximum)
{
    std::uint64_t value = 0;
    const auto result = std::from_chars(text.data(), text.data() + text.size(), value);
    if (result.ec != std::errc{} || result.ptr != text.data() + text.size() || value > maximum)
        throw std::invalid_argument("Invalid WPN transfer number");
    return value;
}

Endpoint local(std::string_view port)
{
    return {"127.0.0.1", static_cast<std::uint16_t>(number(port, UINT16_MAX)),
            EncryptionPolicy::AllowUnencrypted};
}

std::string digest(std::string value)
{
    if (value == "-")
        return {};
    if (value.size() != 64 || value.find_first_not_of("0123456789abcdefABCDEF") != value.npos)
        throw std::invalid_argument("Expected a trusted hexadecimal SHA-256, or - for one source");
    return value;
}

} // namespace

int runWpnTransferConsole(int argc, char **argv)
{
    if (argc < 5 || std::string_view(argv[2]) != "--allow-unencrypted")
        throw std::invalid_argument("Use wpn-transfer --allow-unencrypted PROFILE COMMAND");
    const auto profile = std::filesystem::u8path(argv[3]);
    const std::string_view command = argv[4];
    Settings settings(profile);
    std::signal(SIGINT, interrupt);
    const auto listen = [](std::uint16_t port) { std::cout << "listening " << port << std::endl; };
    std::mutex output;
    const auto report = [&output](const WpnTransferProgress &progress) {
        std::lock_guard lock(output);
        if (progress.state != TransferState::Receiving)
            std::cout << "source " << progress.sourceId << " | " << progress.detail << std::endl;
    };

    if ((command == "queue" || command == "add-source") && argc == 13) {
        const auto size = number(argv[9], wpnSizeLimit);
        const bool legacy = std::string_view(argv[11]) == "legacy";
        const auto hash = legacy ? std::string{} : digest(argv[11]);
        if (!size)
            throw std::invalid_argument("Empty WPN files are unsupported");
        const auto route = settings.saveWpnRoute(local(argv[5]), argv[6]);
        const FileIdentity identity{"wpn", route, argv[7], argv[8], argv[10]};
        if (command == "queue") {
            TransferGroup group;
            group.size = size;
            group.destination = std::filesystem::absolute(std::filesystem::u8path(argv[12])).u8string();
            group.integritySha256 = hash;
            if (legacy)
                group.approvedLegacyWpnHash = identity.legacyHash;
            std::cout << "group " << settings.queueTransfer(group, identity) << '\n';
        } else {
            const auto id = settings.addWpnSource(number(argv[12], INT64_MAX), identity, hash, size);
            if (!id)
                throw std::invalid_argument("Source is duplicate or does not match this WPN group");
            std::cout << "source " << id << '\n';
        }
        return 0;
    }
    if (command == "run" && (argc == 8 || argc == 9)) {
        WpnTransferLimits limits;
        limits.sources = static_cast<unsigned>(number(argv[6], 8));
        limits.incomingKiB = static_cast<unsigned>(number(argv[7], 1048576));
        if (argc == 9)
            limits.sourcesPerPeer = static_cast<unsigned>(number(argv[8], 8));
        return runWpnGroup(profile, number(argv[5], INT64_MAX), limits, cancelled, report) ? 0 : 1;
    }
    if (command == "receive-push" && argc == 8) {
        return receiveWpnPush(profile, number(argv[5], INT64_MAX), local(argv[6]),
                              static_cast<unsigned>(number(argv[7], 1048576)), cancelled, report, listen) ? 0 : 1;
    }
    if ((command == "serve" || command == "push") && argc == 9) {
        const auto index = indexSharedFolderRules(settings.sharedFolderRules());
        const auto selected = std::find_if(index.files.begin(), index.files.end(),
            [&](const auto &file) { return file.wireName == argv[7]; });
        if (selected == index.files.end())
            throw std::invalid_argument("Select the exact wire name of an explicitly shared library file");
        const auto rate = static_cast<unsigned>(number(argv[8], 1048576));
        if (command == "serve")
            serveWpnFile(local(argv[5]), argv[6], *selected, rate, cancelled, listen);
        else
            pushWpnFile(local(argv[5]), argv[6], *selected, rate, cancelled);
        return 0;
    }
    if (command == "move" && argc == 7) {
        const std::string_view direction = argv[6];
        if (direction != "earlier" && direction != "later")
            throw std::invalid_argument("Choose earlier or later");
        return settings.moveWpnGroup(number(argv[5], INT64_MAX), direction == "earlier" ? -1 : 1) ? 0 : 1;
    }
    if (command == "queue-order" && argc == 5) {
        for (const auto &entry : settings.transferQueue())
            if (!entry.sources.empty() && entry.sources.front().identity.protocol == "wpn")
                std::cout << entry.group.id << ' ' << entry.group.destination << '\n';
        return 0;
    }
    if (command == "remove-source" && argc == 6)
        return settings.removeWpnSource(number(argv[5], INT64_MAX)) ? 0 : 1;
    if (command == "retry-source" && argc == 7) {
        const auto group = static_cast<std::int64_t>(number(argv[5], INT64_MAX));
        const auto id = static_cast<std::int64_t>(number(argv[6], INT64_MAX));
        for (const auto &entry : settings.transferQueue()) {
            if (entry.group.id != group)
                continue;
            for (const auto &source : entry.sources)
                if (source.id == id && source.identity.protocol == "wpn" && source.state == TransferState::Mismatch) {
                    settings.updateWpnSource(group, id, TransferState::Queued,
                        {source.offset, source.end.value_or(source.offset)});
                    return 0;
                }
        }
        return 1;
    }
    if (command == "sources" && argc == 6) {
        const auto id = number(argv[5], INT64_MAX);
        for (const auto &entry : settings.transferQueue()) {
            if (entry.group.id != static_cast<std::int64_t>(id))
                continue;
            for (const auto &range : entry.group.completed)
                std::cout << "range " << range.begin << ' ' << range.end << '\n';
            for (const auto &source : entry.sources)
                if (source.identity.protocol == "wpn")
                    std::cout << "source " << source.id << ' ' << source.identity.peer << " | state "
                              << static_cast<int>(source.state) << " | offset " << source.offset << '\n';
            return 0;
        }
    }
    throw std::invalid_argument(
        "WPN transfer commands: queue|add-source PORT LOCAL_NICK PEER WIRE_NAME SIZE LEGACY_HASH SHA256|-|legacy DEST|GROUP; "
        "run GROUP MAX_SOURCES IN_KIB [SOURCES_PER_PEER]; receive-push GROUP PORT IN_KIB; "
        "serve|push PORT NICK WIRE_NAME OUT_KIB; sources GROUP; retry-source GROUP SOURCE; remove-source SOURCE; move GROUP earlier|later; queue-order");
}
