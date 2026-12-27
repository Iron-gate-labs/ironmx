// Measures the WinMX data connection against any peer that speaks it. Not a test.
//   download DIR FILE PEER[,PEER...]   fetch FILE's bytes from IPv4:port peers and compare
//   download DIR FILE :PORT            the same, from a firewalled peer that connects to us
//   upload PORT FILE COUNT             serve FILE to COUNT downloaders, then stop
// Prints one line of name=value pairs.
#include "ironmx/data_port.h"
#include "ironmx/settings.h"
#include "ironmx/traffic.h"
#include "ironmx/wpn_identity.h"
#include "ironmx/wpn_transfer.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <fstream>
#include <future>
#include <iostream>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <thread>

namespace fs = std::filesystem;
using namespace ironmx;
using Clock = std::chrono::steady_clock;

namespace {

double since(Clock::time_point start) { return std::chrono::duration<double>(Clock::now() - start).count(); }

std::string bytes(const fs::path &path)
{
    std::ifstream input(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(input), {}};
}

int download(const fs::path &directory, const fs::path &file, const std::string &peers)
{
    fs::create_directories(directory);
    const auto size = fs::file_size(file);
    const auto hash = wpnLegacyHash(file, size, [] { return false; });
    TransferGroup group;
    group.destination = fs::absolute(directory / "received.bin").u8string();
    group.size = size;
    group.approvedLegacyWpnHash = hash;
    std::vector<WpnLink> links;
    std::unique_ptr<DataPort> port;
    std::promise<NativeSocket> arrived;
    std::int64_t id = 0;
    {
        Settings settings(directory);
        std::istringstream list(peers);
        for (std::string peer; std::getline(list, peer, ',');) {
            const auto colon = peer.find(':');
            const FileIdentity identity{"wpn", settings.pendingWpnRoute(), "Peer" + std::to_string(links.size()), "bench\\file.bin", hash};
            if (!id)
                id = settings.queueTransfer(group, identity);
            else
                settings.addWpnSource(id, identity, {}, size);
            if (!colon) {
                port = std::make_unique<DataPort>(static_cast<std::uint16_t>(std::stoul(peer.substr(1))));
                port->expect(DataPort::Network::WinMx, DataPort::Direction::Send, identity.peer, identity.remotePath,
                             [&](NativeSocket socket) { arrived.set_value(socket); });
                links.push_back({0, {}, arrived.get_future().get(), "Bench123_00001"});
                continue;
            }
            Endpoint endpoint;
            endpoint.host = peer.substr(0, colon);
            endpoint.port = static_cast<unsigned>(std::stoul(peer.substr(colon + 1)));
            endpoint.encryption = EncryptionPolicy::AllowUnencrypted;
            links.push_back({0, endpoint, {}, "Bench123_00001", std::getenv("BENCH_ONE") != nullptr});
        }
        for (const auto &entry : settings.transferQueue())
            for (std::size_t i = 0; i < entry.sources.size() && i < links.size(); ++i)
                links[i].sourceId = entry.sources[i].id;
    }
    std::atomic<bool> cancel{false};
    std::mutex mutex;
    std::map<std::int64_t, std::uint64_t> moved;
    std::string trouble;
    double first = -1;
    const auto start = Clock::now();
    WpnTransferLimits limits;
    limits.sources = 32;
    limits.links = [&] { return std::exchange(links, {}); };
    bool ok = false;
    try {
        ok = runWpnGroup(directory, id, limits, cancel, [&](const WpnTransferProgress &progress) {
            std::lock_guard lock(mutex);
            if (progress.bytes && first < 0)
                first = since(start);
            if (progress.state == TransferState::Receiving)
                moved[progress.sourceId] = progress.bytes;
            else if (progress.state == TransferState::Paused && progress.detail != "Range saved")
                trouble = progress.detail;
        });
    } catch (const std::exception &error) {
        trouble = error.what();
    }
    const auto seconds = since(start);
    const bool same = ok && bytes(directory / "received.bin") == bytes(file);
    std::cout << "complete=" << ok << " identical=" << same << " seconds=" << seconds << " first_ms=" << first * 1000
              << " KBps=" << (ok ? size / seconds / 1024 : 0) << " sources=";
    for (const auto &[source, count] : moved)
        std::cout << count << '/';
    if (!trouble.empty())
        std::cout << " trouble=\"" << trouble << '"';
    std::cout << std::endl;
    return same ? 0 : 1;
}

int upload(std::uint16_t number, const fs::path &file, unsigned count)
{
    SharedFile shared;
    shared.path = fs::absolute(file);
    shared.wireName = "bench\\file.bin";
    shared.size = fs::file_size(file);
    shared.modified = fs::last_write_time(file);
    std::atomic<bool> cancel{false};
    std::mutex mutex;
    std::condition_variable changed;
    std::vector<NativeSocket> arrived;
    DataPort port(number, std::getenv("BENCH_LOOPBACK") != nullptr);
    for (unsigned i = 0; i < count; ++i)
        port.expect(DataPort::Network::WinMx, DataPort::Direction::Get, "Bench123_0000" + std::to_string(i + 1),
                    shared.wireName, [&](NativeSocket socket) {
            std::lock_guard lock(mutex);
            arrived.push_back(socket);
            changed.notify_all();
        });
    std::cout << "listening" << std::endl;
    std::vector<std::thread> threads;
    for (unsigned i = 0; i < count; ++i) {
        std::unique_lock lock(mutex);
        if (!changed.wait_for(lock, std::chrono::seconds(30), [&] { return !arrived.empty(); }))
            break;
        const auto socket = arrived.back();
        arrived.pop_back();
        threads.emplace_back([&, socket] {
            const auto start = Clock::now();
            std::uint64_t sent = 0;
            bool done = false;
            std::string trouble;
            try {
                done = serveWpnSocket(socket, shared, 0, cancel, [&](const auto &progress) { sent = progress.bytes; });
            } catch (const std::exception &error) {
                trouble = error.what();
            }
            std::lock_guard out(mutex);
            std::cout << "served=" << sent << " complete=" << done << " KBps=" << sent / since(start) / 1024 << ' ' << trouble << std::endl;
        });
    }
    for (auto &thread : threads)
        thread.join();
    return 0;
}

} // namespace

int main(int argc, char **argv)
{
    const std::string mode = argc == 5 ? argv[1] : "";
    if (const char *limit = std::getenv("BENCH_KIB")) // One limit for each direction.
        setTrafficLimits(static_cast<unsigned>(std::stoul(limit)), static_cast<unsigned>(std::stoul(limit)));
    if (mode == "download")
        return download(argv[2], argv[3], argv[4]);
    if (mode == "upload")
        return upload(static_cast<std::uint16_t>(std::stoul(argv[2])), argv[3], static_cast<unsigned>(std::stoul(argv[4])));
    std::cerr << "transfer-bench download DIR FILE IPV4:PORT[,...] | upload PORT FILE COUNT\n";
    return 2;
}
