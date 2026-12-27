// Files beyond 2 and 4 GB, with the real data connections of both networks on loopback.
//   winmx | opennap                  tests. Most of each file has "arrived" before, so little moves.
//   opennap-server PORT              through OpenNap 0.44, see run_opennap_large.py
//   winmx-full SIZE | opennap-full SIZE   every byte. Needs as much room in TMPDIR.
// The files are holes with random data at both ends and around each power of two.
#include "ironmx/data_port.h"
#include "ironmx/settings.h"
#include "ironmx/share_index.h"
#include "ironmx/wpn_identity.h"
#include "ironmx/wpn_transfer.h"
#include "nap_download.h"
#include "nap_serving.h"

#include <fcntl.h>
#include <openssl/evp.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <future>
#include <iostream>
#include <random>
#include <stdexcept>
#include <thread>

using namespace ironmx;
using namespace std::chrono_literals;
namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

namespace {

bool whole = false; // Every byte moves.

constexpr std::uint64_t MiB = 1048576, GiB = 1024 * MiB;

void require(bool condition, const std::string &description)
{
    if (!condition)
        throw std::runtime_error(description);
}

struct Temporary {
    fs::path path;
    Temporary()
    {
        auto name = (fs::temp_directory_path() / "ironmx-large-XXXXXX").string();
        path = fs::canonical(mkdtemp(name.data()));
    }
    ~Temporary() { fs::remove_all(path); }
};

// The same bytes at the same place for every file of one size. "until" leaves the rest away.
void make(const fs::path &path, std::uint64_t size, std::uint64_t until)
{
    std::ofstream(path, std::ios::binary).close();
    fs::resize_file(path, until);
    std::fstream file(path, std::ios::in | std::ios::out | std::ios::binary);
    std::vector<std::uint64_t> places{0, size - 2 * MiB};
    for (auto power = 2 * GiB; power < size; power *= 2)
        places.push_back(power - 2 * MiB);
    for (const auto place : places) {
        std::mt19937_64 random(place ^ size);
        std::string data(4 * MiB, '\0');
        for (std::size_t i = 0; i < data.size(); i += 8) {
            const auto value = random();
            std::copy_n(reinterpret_cast<const char *>(&value), 8, data.begin() + static_cast<std::ptrdiff_t>(i));
        }
        if (place >= until)
            continue;
        file.seekp(static_cast<std::streamoff>(place));
        file.write(data.data(), static_cast<std::streamsize>(std::min<std::uint64_t>(data.size(), until - place)));
    }
    require(file.flush().good(), "Could not write the test file");
}

std::string sha256(const fs::path &path)
{
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> context(EVP_MD_CTX_new(), EVP_MD_CTX_free);
    EVP_DigestInit_ex(context.get(), EVP_sha256(), nullptr);
    std::ifstream input(path, std::ios::binary);
    std::string data(4 * MiB, '\0');
    while (input.read(data.data(), static_cast<std::streamsize>(data.size())) || input.gcount())
        EVP_DigestUpdate(context.get(), data.data(), static_cast<std::size_t>(input.gcount()));
    unsigned char digest[32];
    EVP_DigestFinal_ex(context.get(), digest, nullptr);
    std::string text;
    for (const auto byte : digest) {
        text += "0123456789abcdef"[byte >> 4];
        text += "0123456789abcdef"[byte & 15];
    }
    return text;
}

// Compares what is not a hole in both files, with holes as zeros.
bool same(const fs::path &one, const fs::path &other)
{
    if (fs::file_size(one) != fs::file_size(other))
        return false;
    std::ifstream first(one, std::ios::binary), second(other, std::ios::binary);
    std::string a(MiB, '\0'), b(MiB, '\0');
    for (const auto &path : {one, other}) {
        const int file = ::open(path.c_str(), O_RDONLY);
        for (off_t at = 0, end = 0; (at = ::lseek(file, end, SEEK_DATA)) >= 0;) {
            end = ::lseek(file, at, SEEK_HOLE);
            for (; at < end; at += static_cast<off_t>(MiB)) {
                const auto count = static_cast<std::streamsize>(std::min<off_t>(end - at, static_cast<off_t>(MiB)));
                if (!first.seekg(at).read(a.data(), count) || !second.seekg(at).read(b.data(), count) ||
                    a.compare(0, static_cast<std::size_t>(count), b, 0, static_cast<std::size_t>(count))) {
                    ::close(file);
                    return false;
                }
            }
        }
        ::close(file);
    }
    return true;
}

SharedFile shared(const fs::path &path)
{
    SharedFile file;
    file.root = path.parent_path();
    file.path = path;
    file.wireName = "Files\\" + path.filename().u8string();
    file.size = fs::file_size(path);
    file.modified = fs::last_write_time(path);
    return file;
}

void report(const char *network, std::uint64_t size, std::uint64_t moved, Clock::time_point start, Clock::time_point end, const std::string &digest)
{
    const auto seconds = std::chrono::duration<double>(end - start).count();
    std::cout << network << " size=" << size << " moved=" << moved << " seconds=" << seconds << " MBps=" << static_cast<double>(moved) / MiB / seconds << (digest.empty() ? "" : " sha256=") << digest << std::endl;
}

// Two uploaders. "gaps" is what has not arrived yet.
void winmx(std::uint64_t size, const std::vector<ByteRange> &gaps, bool interrupt)
{
    Temporary home;
    const auto source = home.path / "source.bin", destination = home.path / "received.bin";
    make(source, size, size);
    const auto file = shared(source);
    TransferGroup group;
    group.destination = destination.u8string();
    group.size = size;
    group.approvedLegacyWpnHash = wpnLegacyHash(source, size);
    std::int64_t id = 0;
    std::vector<std::int64_t> sources;
    {
        Settings settings(home.path / "profile");
        for (const char *peer : {"First123_00001", "Second123_00002"}) {
            const FileIdentity identity{"wpn", settings.pendingWpnRoute(), peer, file.wireName, group.approvedLegacyWpnHash};
            if (!id)
                id = settings.queueTransfer(group, identity);
            else
                settings.addWpnSource(id, identity, {}, size);
        }
        const auto entry = settings.transferQueue().front();
        for (const auto &item : entry.sources)
            sources.push_back(item.id);
        require(entry.group.size == size && sources.size() == 2, "The size in the database");
        std::uint64_t at = 0;
        for (const auto &gap : gaps) {
            if (at < gap.begin)
                settings.updateWpnSource(id, sources[0], TransferState::Receiving, {gap.begin, size}, ByteRange{at, gap.begin});
            at = gap.end;
        }
        if (at < size)
            settings.updateWpnSource(id, sources[0], TransferState::Paused, {size, size}, ByteRange{at, size});
    }
    const auto work = fs::path(destination).concat(".ironmx-wpn-" + std::to_string(id));
    if (gaps.front().begin) {
        fs::create_directory(work);
        make(work / "payload.partial", size, size);
        std::fstream part(work / "payload.partial", std::ios::in | std::ios::out | std::ios::binary);
        for (const auto &gap : gaps) { // Nothing may be right by accident.
            part.seekp(static_cast<std::streamoff>(gap.begin));
            part << std::string(static_cast<std::size_t>(std::min(gap.end - gap.begin, 8 * MiB)), 'x');
        }
    }
    std::uint64_t missing = 0;
    for (const auto &gap : gaps)
        missing += gap.end - gap.begin;
    DataPort port(0, true);
    std::atomic<bool> stop{false};
    std::atomic<std::uint64_t> done{0};
    const auto start = Clock::now();
    const auto run = [&](bool part) {
        std::vector<std::thread> uploads;
        std::vector<WpnLink> links;
        std::mutex mutex;
        std::vector<NativeSocket> waiting;
        std::atomic<bool> ended{false};
        for (unsigned i = 0; i < 2; ++i) {
            const auto name = "Taker123_0000" + std::to_string(i);
            port.expect(DataPort::Network::WinMx, DataPort::Direction::Get, name, file.wireName, [&](NativeSocket socket) {
                std::lock_guard lock(mutex);
                uploads.emplace_back([&, socket] {
                    try {
                        serveWpnSocket(socket, file, 0, ended, {});
                    } catch (const std::exception &) {
                        // The downloader stopped.
                    }
                });
            });
            links.push_back({sources[i], Endpoint{"127.0.0.1", port.port(), EncryptionPolicy::AllowUnencrypted}, {}, name});
        }
        stop = false;
        WpnTransferLimits limits;
        limits.links = [&] { return std::exchange(links, {}); };
        const bool complete = runWpnGroup(home.path / "profile", id, limits, stop, [&](const WpnTransferProgress &progress) {
            require(progress.total == size && progress.completed <= size, "Progress stays inside the file");
            done = progress.completed;
            if (part && progress.completed > size - missing + missing / 2)
                stop = true;
        });
        ended = true;
        std::this_thread::sleep_for(50ms);
        std::lock_guard lock(mutex);
        for (auto &upload : uploads)
            upload.join();
        return complete;
    };
    if (interrupt) {
        require(!run(true) && !fs::exists(destination), "Stopped half way");
        Settings settings(home.path / "profile");
        std::uint64_t kept = 0;
        const auto entry = settings.transferQueue().front();
        for (const auto &range : entry.group.completed)
            kept += range.end - range.begin;
        require(kept > size - missing && kept < size, "What arrived is remembered: " + std::to_string(kept));
    }
    require(run(false), "Complete");
    require(fs::file_size(destination) == size, "Size on the disk");
    const auto taken = Clock::now();
    require(same(source, destination), "The same bytes in all of the file");
    std::string digest;
    if (whole) { // A second opinion.
        auto other = std::async(std::launch::async, [&] { return sha256(source); });
        digest = sha256(destination);
        require(digest == other.get(), "SHA-256");
    }
    report("winmx", size, missing, start, taken, digest);
}

// "prefix" bytes have arrived before.
void openNap(std::uint64_t size, std::uint64_t prefix, bool interrupt)
{
    Temporary home;
    const auto source = home.path / "source.bin", destination = home.path / "received.bin";
    make(source, size, size);
    asio::io_context io;
    const auto port = std::make_shared<DataPort>(0, true);
    std::shared_ptr<NapDownload> download;
    std::string advertised;
    std::uint64_t uploaded = 0;
    const auto connect = [&] { download->connect("127.0.0.1", port->port(), "taker"); };
    NapServing serving(io, [&](std::uint16_t type, std::string text) {
        if (type == 100)
            advertised = text;
        if (type == 608)
            connect();
    }, [&](NapEvent event) {
        if (event.kind == NapEvent::Kind::Upload) {
            require(!event.totalBytes || event.totalBytes == size, "Size of the upload");
            uploaded = std::max(uploaded, event.count);
        }
    });
    serving.setPort(port);
    require(serving.publish({shared(source)}, UINT64_MAX), "Announce");
    require(advertised.find("\" 00000000000000000000000000000000 " + std::to_string(size) + " ") != std::string::npos, "The size in the announcement: " + advertised);
    TransferEntry entry;
    {
        Settings settings(home.path / "profile");
        ServerProfile server;
        server.endpoint = {"127.0.0.1", 8888, EncryptionPolicy::AllowUnencrypted};
        server.network = "Test";
        server.username = "taker";
        TransferGroup group;
        group.destination = destination.u8string();
        group.size = size;
        settings.queueTransfer(group, {"opennap", settings.saveServer(server), "giver", "Files\\source.bin", "00000000000000000000000000000000"});
        entry = settings.transferQueue().front();
        require(entry.group.size == size, "The size in the database");
    }
    entry.sources.front().offset = prefix;
    if (prefix) {
        const auto work = fs::path(destination).concat(".ironmx-" + std::to_string(entry.group.id));
        fs::create_directory(work);
        make(work / "payload.partial", size, prefix);
    }
    const auto start = Clock::now();
    const auto run = [&](std::uint64_t stopAt) {
        TransferState state = TransferState::Queued;
        std::string detail;
        download = std::make_shared<NapDownload>(io, entry, 12s, [&](TransferState now, std::uint64_t position, std::uint64_t, std::string text) {
            state = now;
            detail = std::move(text);
            require(position <= size, "Position inside the file");
            entry.sources.front().offset = position;
            if (stopAt && position >= stopAt && now == TransferState::Receiving)
                asio::post(io, [&] { download->cancel(); });
        });
        download->prepare([] { return true; });
        serving.offer("taker", "Files\\source.bin");
        const auto end = Clock::now() + 600s;
        while (!(state == TransferState::Complete || state == TransferState::Paused || state == TransferState::Cancelled ||
                 state == TransferState::Failed || state == TransferState::Mismatch) && Clock::now() < end) {
            io.restart();
            io.run_for(20ms);
        }
        io.restart();
        io.run_for(100ms); // The uploader notices.
        download.reset();
        return std::pair(state, detail);
    };
    if (interrupt) {
        const auto [state, detail] = run(prefix + (size - prefix) / 2);
        require(state == TransferState::Cancelled && entry.sources.front().offset > prefix && entry.sources.front().offset < size, "Stopped half way: " + detail);
    }
    const auto [state, detail] = run(0);
    require(state == TransferState::Complete, "Complete: " + detail);
    require(fs::file_size(destination) == size && uploaded == size, "Size on the disk");
    const auto taken = Clock::now();
    require(same(source, destination), "The same bytes in all of the file");
    std::string digest;
    if (whole) { // A second opinion.
        auto other = std::async(std::launch::async, [&] { return sha256(source); });
        digest = sha256(destination);
        require(digest == other.get(), "SHA-256");
    }
    report("opennap", size, size - prefix, start, taken, digest);
}

// A real server between two users. It keeps 30 files of one user, and 32 bits of a size.
void openNapServer(std::uint16_t number)
{
    Temporary home;
    const auto files = home.path / "Files", taken = home.path / "taken.bin";
    fs::create_directories(files / "large");
    const std::uint64_t size = 2 * GiB + 5 * MiB;
    make(files / "large" / "two gigabytes large.bin", size, size);
    make(files / "large" / "five gigabytes large.bin", 5 * GiB, 5 * GiB);
    fs::create_directories(home.path / "giver");
    const auto index = std::make_shared<ShareIndex>(home.path / "giver");
    ShareIndex::Progress progress;
    require(index->scan({{files, {}, true}}, progress), "Index");
    for (int i = 0; i < 40; ++i)
        std::ofstream(files / ("small " + std::to_string(i) + ".txt")) << i;
    require(index->scan({{files, {}, true}}, progress), "Index of all");

    struct Person {
        std::int64_t id = 0;
        std::unique_ptr<OpenNapSession> session;
        std::vector<NapEvent> events;
        bool saw(NapEvent::Kind kind, const std::function<bool(const NapEvent &)> &like, std::chrono::seconds limit = 15s)
        {
            for (const auto end = Clock::now() + limit; Clock::now() < end; std::this_thread::sleep_for(10ms)) {
                for (auto &event : session->drainEvents())
                    events.push_back(std::move(event));
                if (std::any_of(events.begin(), events.end(), [&](const auto &event) { return event.kind == kind && like(event); }))
                    return true;
            }
            return false;
        }
    };
    const auto login = [&](const char *name) {
        Person person;
        ServerProfile server;
        server.endpoint = {"127.0.0.1", number, EncryptionPolicy::AllowUnencrypted};
        server.network = "Test";
        server.username = name;
        person.id = Settings(home.path / name).saveServer(server);
        person.session = std::make_unique<OpenNapSession>(person.id, home.path / name);
        person.session->setDataPort(std::make_shared<DataPort>(0, true));
        NapConnectOptions options;
        options.username = name;
        options.password = "labpass";
        options.loopbackOnly = true;
        require(person.session->connectTo(server.endpoint, options) &&
                person.saw(NapEvent::Kind::State, [](const auto &event) { return event.status.state == ConnectionState::Connected; }), std::string(name) + " is online");
        return person;
    };
    auto giver = login("giver"), taker = login("taker");
    require(giver.session->publishLibrary(index, maxAnnounced), "Announce");
    require(giver.saw(NapEvent::Kind::Notice, [](const auto &event) { return event.message.find("You may only share 30 files") != event.message.npos; }), "The server has a limit");
    require(giver.session->announcedFiles() == 30, "It is respected: " + std::to_string(giver.session->announcedFiles()));
    std::this_thread::sleep_for(500ms);
    require(taker.session->browse("giver") && taker.saw(NapEvent::Kind::BrowseDone, [](const auto &) { return true; }), "Browse");
    std::optional<NapHit> large;
    std::size_t listed = 0;
    for (const auto &event : taker.events)
        if (event.kind == NapEvent::Kind::BrowseHit) {
            ++listed;
            require(event.hit->identity.remotePath.find("five") == std::string::npos, "No wrong size of a file that is too large");
            if (event.hit->identity.remotePath == "Files\\large\\two gigabytes large.bin")
                large = event.hit;
        }
    require(listed == 30 && large && large->size == size, "The server knows " + std::to_string(listed) + " files with their sizes");

    TransferGroup group;
    group.destination = taken.u8string();
    group.size = large->size;
    std::int64_t id = 0;
    {
        Settings settings(home.path / "taker");
        id = settings.queueTransfer(group, large->identity);
    }
    const auto start = Clock::now();
    require(taker.session->startDownload(id) && taker.saw(NapEvent::Kind::Transfer, [&](const auto &event) { return event.groupId == id && event.count > size / 3; }, 40s), "Under way");
    taker.session->cancelDownload(id);
    require(taker.saw(NapEvent::Kind::Transfer, [&](const auto &event) { return event.transferState == TransferState::Cancelled; }), "Stopped");
    require(taker.session->startDownload(id) && taker.saw(NapEvent::Kind::Transfer, [&](const auto &event) { return event.transferState == TransferState::Complete; }, 40s), "Resumed and complete");
    const auto end = Clock::now();
    require(same(taken, files / "large" / "two gigabytes large.bin"), "The same bytes");
    report("opennap 0.44", size, size, start, end, {});

    // One file less makes room for another one. Only these two are announced.
    const auto first = index->openNapFiles(30, openNapSizeLimit);
    fs::remove(first[4].path);
    require(index->scan({{files, {}, true}}, progress) && giver.session->publishLibrary(index, maxAnnounced), "Announce the difference");
    std::this_thread::sleep_for(1s);
    taker.events.clear();
    require(taker.session->browse("giver") && taker.saw(NapEvent::Kind::BrowseDone, [](const auto &) { return true; }), "Browse again");
    listed = 0;
    for (const auto &event : taker.events)
        if (event.kind == NapEvent::Kind::BrowseHit) {
            ++listed;
            require(event.hit->identity.remotePath != first[4].wireName, "The server forgot the removed file");
        }
    require(listed == 30, "Files after the change: " + std::to_string(listed));
}

} // namespace

int main(int argc, char **argv)
{
    const std::string scenario = argc > 1 ? argv[1] : "";
    const auto size = argc > 2 ? std::stoull(argv[2]) : 0;
    whole = scenario.find("-full") != scenario.npos;
    try {
        if (scenario == "winmx") {
            // The end of the signed range, and the last size that WinMX can write.
            for (const auto total : {2 * GiB - 1, 2 * GiB, 2 * GiB + 5 * MiB + 3, 4 * GiB - 3}) {
                std::vector<ByteRange> gaps;
                if (total > 2 * GiB + 4 * MiB)
                    gaps.push_back({2 * GiB - 3 * MiB, 2 * GiB + 3 * MiB});
                if (gaps.empty() || total > 3 * GiB)
                    gaps.push_back({total - 3 * MiB, total});
                winmx(total, gaps, true);
            }
        } else if (scenario == "opennap") {
            for (auto power = 2 * GiB; power <= 32 * GiB; power *= 2)
                for (const auto total : {power, power + 2 * MiB + 1})
                    openNap(total, power - 2 * MiB, true);
        } else if (scenario == "opennap-server" && size) {
            openNapServer(static_cast<std::uint16_t>(size));
        } else if (scenario == "winmx-full" && size) {
            winmx(size, {{0, size}}, true);
        } else if (scenario == "opennap-full" && size) {
            openNap(size, 0, true);
        } else {
            return 2;
        }
    } catch (const std::exception &error) {
        std::cerr << scenario << ": " << error.what() << '\n';
        return 1;
    }
}
