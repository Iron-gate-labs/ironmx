#include "ironmx/traffic.h"
#include "ironmx/wpn_hub.h"
#include "ironmx/wpn_identity.h"
#include "ironmx/wpn_transfer.h"
#include "wpn_relay.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <iostream>
#include <random>
#include <atomic>
#include <deque>
#include <mutex>
#include <thread>
#include <sstream>

using namespace ironmx;
using namespace std::chrono_literals;
namespace fs = std::filesystem;
using Phase = TransferPhase;
using Kind = SecondaryEvent::Kind;

void require(bool condition, const std::string &description)
{
    if (!condition)
        throw std::runtime_error(description);
}

std::string bytes(const fs::path &path)
{
    std::ifstream input(path, std::ios::binary);
    std::stringstream out;
    out << input.rdbuf();
    return out.str();
}

std::string noise(std::size_t size, unsigned seed)
{
    std::mt19937 engine(seed);
    std::string out(size, '\0');
    for (auto &c : out)
        c = static_cast<char>(engine());
    return out;
}

// One complete user: profile, shared folder, network session and transfer hub.
struct User {
    fs::path home;
    WpnSecondary session;
    std::unique_ptr<WpnHub> hub;
    std::shared_ptr<DataPort> port;
    std::vector<SecondaryEvent> events;
    TransferPreferences preferences;

    User(const fs::path &root, const std::string &name, std::uint16_t relay, bool open, unsigned downKiB = 0, std::uint16_t elsewhere = 0)
        : home(root / name)
    {
        fs::create_directories(home / "shared");
        Settings prepare(home / "profile");
        hub = std::make_unique<WpnHub>(home / "profile", session);
        preferences.downKiB = downKiB;
        hub->configure(preferences);
        SecondaryConfig config;
        config.endpoint = {"127.0.0.1", relay, EncryptionPolicy::AllowUnencrypted};
        config.nickname = name;
        config.lineType = 8;
        if (open) {
            port = std::make_shared<DataPort>(0, true);
            hub->setPort(port);
            config.incomingPort = elsewhere ? elsewhere : port->port();
        }
        require(session.connect(config), "Start " + name);
        wait([&] { return session.stats().state == SecondaryStats::State::Online; }, name + " online");
        hub->loadIncomplete();
    }

    void step()
    {
        for (auto &event : session.drain())
            if (!hub->handle(event))
                events.push_back(std::move(event));
        hub->tick();
    }

    std::vector<User *> others;
    void wait(const std::function<bool()> &done, const std::string &what, std::chrono::seconds limit = 12s)
    {
        const auto until = std::chrono::steady_clock::now() + limit;
        while (std::chrono::steady_clock::now() < until) {
            step();
            for (auto *other : others)
                other->step();
            if (done())
                return;
            std::this_thread::sleep_for(8ms);
        }
        std::string detail;
        for (const auto &row : hub->downloads()) {
            detail += " [" + row.text;
            for (const auto &source : row.sources)
                detail += " / " + source.user + ": " + source.text;
            detail += "]";
        }
        for (const auto &row : hub->uploads())
            detail += " <" + row.user + ": " + row.text + ">";
        throw std::runtime_error("Timed out: " + what + detail);
    }

    void share(const std::string &name, const std::string &data)
    {
        std::ofstream(home / "shared" / name, std::ios::binary) << data;
        const auto index = indexSharedFolders({home / "shared"});
        hub->share(index.files);
        require(session.publish(prepareWpnShares(index), session.stats().sessionId), "Publish");
    }

    WpnOffer find(const std::string &text, unsigned index = 0)
    {
        static std::uint32_t id = 100;
        require(session.search(++id, text), "Search");
        std::vector<WpnOffer> hits;
        wait([&] {
            hits.clear();
            for (const auto &event : events)
                if (event.kind == Kind::SearchHit && event.searchId == id)
                    hits.push_back({event.user, event.peerId, event.path, event.legacyHash, event.size, event.lineType});
            return hits.size() > index;
        }, "search for " + text);
        session.stopSearch(id);
        return hits[index];
    }

    WpnDownloadRow download(std::int64_t id) const
    {
        for (auto &row : hub->downloads())
            if (row.id == id)
                return row;
        return {};
    }
    std::int64_t get(const WpnOffer &offer, const std::string &name)
    {
        const auto id = hub->add(offer, home / name);
        require(id != 0, "Queue " + name);
        return id;
    }
    void complete(std::int64_t id, const std::string &name, const std::string &data, std::chrono::seconds limit = 12s)
    {
        wait([&] { return download(id).phase == Phase::Complete; }, "complete " + name, limit);
        require(bytes(home / name) == data, name + " has exactly the shared bytes");
        require(!fs::exists((home / name).string() + ".ironmx-wpn-" + std::to_string(id)), name + " leaves no partial data");
    }
};

void meet(std::initializer_list<User *> users)
{
    for (auto *user : users) {
        user->others.clear();
        for (auto *other : users)
            if (other != user)
                user->others.push_back(other);
    }
}

void direct(const fs::path &root)
{
    Relay relay;
    User alice(root, "Alice", relay.port(), true), bob(root, "Bob", relay.port(), true);
    meet({&alice, &bob});
    const auto song = noise(700001, 1), movie = noise(300000, 2);
    alice.share("song one.mp3", song);
    alice.share("movie.avi", movie);
    bob.wait([&] { return relay.shares("Alice") == 2; }, "published files");
    const auto asked = std::chrono::steady_clock::now();
    const auto milliseconds = [](auto since) {
        return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - since).count();
    };
    const auto offer = bob.find("song");
    const auto found = milliseconds(asked);
    const auto chosen = std::chrono::steady_clock::now();
    const auto first = bob.get(offer, "song.mp3");
    bob.wait([&] { return bob.download(first).completed > 0; }, "first bytes");
    std::cout << "Search answer " << found << " ms, first saved bytes " << milliseconds(chosen) << " ms after the choice" << std::endl;
    const auto second = bob.get(bob.find("movie"), "movie.avi");
    bob.complete(first, "song.mp3", song);
    bob.complete(second, "movie.avi", movie);
    alice.wait([&] {
        const auto rows = alice.hub->uploads();
        return rows.size() == 2 && rows[0].phase == Phase::Complete && rows[1].phase == Phase::Complete;
    }, "both uploads complete");
    require(bob.hub->clear(first) && Settings(bob.home / "profile").transferQueue().size() == 1, "Clear a finished file");

    // An uninvited caller gets a greeting and nothing else.
    const int stranger = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(alice.port->port());
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    require(!::connect(stranger, reinterpret_cast<sockaddr *>(&address), sizeof address), "Reach the data port");
    const std::string greedy = "GETMallory \"shared\\song one.mp3\" M";
    require(::send(stranger, greedy.data(), greedy.size(), 0) > 0, "Ask without permission");
    char answer[8] = {};
    require(::recv(stranger, answer, sizeof answer, MSG_WAITALL) <= 1 && answer[0] == '1', "Unrequested file is refused");
    ::close(stranger);

    // Private messages keep colour codes. Whois and browse carry real values.
    require(bob.session.sendPrivateMessage(relay.address(), alice.session.stats().assignedName, "hi #c4#there"), "PM");
    alice.wait([&] {
        return std::any_of(alice.events.begin(), alice.events.end(), [](const auto &event) {
            return event.kind == Kind::PrivateMessage && event.text == "hi #c4#there"; });
    }, "private message");
}

void reverse(const fs::path &root)
{
    Relay relay;
    User shy(root, "Shy", relay.port(), false), open(root, "Open", relay.port(), true), shut(root, "Shut", relay.port(), false);
    meet({&shy, &open, &shut});
    const auto data = noise(400000, 3);
    shy.share("hidden.ogg", data);
    open.wait([&] { return relay.shares("Shy") == 1; }, "published file");
    open.complete(open.get(open.find("hidden"), "hidden.ogg"), "hidden.ogg", data);
    // Two firewalled users cannot connect. That must be said, not retried silently.
    const auto stuck = shut.get(shut.find("hidden"), "never.ogg");
    shut.wait([&] { return shut.download(stuck).text.find("firewalled") != std::string::npos; }, "both firewalled notice");
}

// Uploaders written by hand, because the behaviour under test is not IronMX's.
struct Listener {
    int socket = ::socket(AF_INET, SOCK_STREAM, 0);
    std::uint16_t port = 0;
    Listener()
    {
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t length = sizeof address;
        require(!::bind(socket, reinterpret_cast<sockaddr *>(&address), sizeof address) && !::listen(socket, 4) &&
                !::getsockname(socket, reinterpret_cast<sockaddr *>(&address), &length), "Open a listener");
        port = ntohs(address.sin_port);
    }
    ~Listener() { ::close(socket); }
};

std::uint32_t number(const char *bytes)
{
    std::uint32_t value = 0;
    for (int i = 3; i >= 0; --i)
        value = value << 8 | static_cast<unsigned char>(bytes[i]);
    return value;
}

// Answers the first request in each packet it receives and ignores the rest.
void careless(int client, const std::string &data)
{
    char request[4096];
    for (ssize_t count; (count = ::recv(client, request, sizeof request, 0)) >= 8;) {
        const auto begin = std::min<std::size_t>(number(request), data.size()), end = std::min<std::size_t>(number(request + 4), data.size());
        const auto answer = std::string(request, 8) + data.substr(begin, end - begin);
        if (::send(client, answer.data(), answer.size(), MSG_NOSIGNAL) < 0)
            break;
    }
}

void peers(const fs::path &root)
{
    // A client that cannot take several requests at once is asked again, one at a time.
    {
        Relay relay;
        Listener listener;
        User simple(root, "Simple", relay.port(), true, 0, listener.port), taker(root, "Taker", relay.port(), true);
        meet({&simple, &taker});
        const auto data = noise(300001, 7);
        simple.share("simple.mp3", data);
        taker.wait([&] { return relay.shares("Simple") == 1; }, "published file");
        std::atomic<unsigned> calls{0};
        std::thread server([&] {
            for (int client; calls < 2 && (client = ::accept(listener.socket, nullptr, nullptr)) >= 0;) {
                ++calls;
                const std::string size = std::to_string(data.size());
                std::string text;
                char byte = '1';
                ::send(client, &byte, 1, MSG_NOSIGNAL);
                while ((text.size() < 3 || text.substr(text.size() - 3) != "\" M") && ::recv(client, &byte, 1, 0) == 1)
                    text += byte;
                ::send(client, size.data(), size.size(), MSG_NOSIGNAL);
                careless(client, data);
                ::close(client);
            }
        });
        std::string problem;
        try {
            taker.complete(taker.get(taker.find("simple"), "simple.mp3"), "simple.mp3", data, 20s);
        } catch (const std::exception &error) {
            problem = error.what();
        }
        ::shutdown(listener.socket, SHUT_RDWR);
        server.join();
        require(problem.empty() && calls == 2, problem.empty() ? "Asked again once" : problem);
    }
    // A firewalled uploader names the size after the file, as the published capture shows.
    // Far away, and with a download limit: 50 ms for each answer. One request at a
    // time would take two and a half seconds for this file.
    for (const bool named : {true, false}) {
        const auto home = root / (named ? "named" : "plain");
        const auto data = noise(100001, 8);
        fs::create_directories(home);
        std::ofstream(home / "source", std::ios::binary) << data;
        const auto hash = wpnLegacyHash(home / "source", data.size());
        std::int64_t id = 0, source = 0;
        {
            Settings settings(home);
            id = settings.queueTransfer({0, (home / "result").string(), data.size(), {}, {}, false, hash},
                                        {"wpn", settings.pendingWpnRoute(), "Shy123", "music\\a.mp3", hash});
            source = settings.transferQueue().front().sources.front().id;
        }
        int pair[2];
        require(!::socketpair(AF_UNIX, SOCK_STREAM, 0, pair), "Connected pair");
        std::thread uploader([&, client = pair[1]] {
            const auto text = named ? " " + std::to_string(data.size()) : std::string();
            char byte = 0;
            std::deque<std::pair<std::chrono::steady_clock::time_point, std::string>> later;
            std::mutex mutex;
            std::atomic<bool> closed{false};
            std::thread answers([&] {
                while (true) {
                    std::unique_lock lock(mutex);
                    if (later.empty()) {
                        lock.unlock();
                        if (closed)
                            return;
                        std::this_thread::sleep_for(1ms);
                        continue;
                    }
                    const auto [due, answer] = later.front();
                    later.pop_front();
                    lock.unlock();
                    std::this_thread::sleep_until(due);
                    ::send(client, answer.data(), answer.size(), MSG_NOSIGNAL);
                }
            });
            if (::send(client, text.data(), text.size(), MSG_NOSIGNAL) >= 0 && ::recv(client, &byte, 1, 0) == 1 && byte == 'M')
                for (char request[8]; ::recv(client, request, 8, MSG_WAITALL) == 8;) {
                    std::lock_guard lock(mutex);
                    later.emplace_back(std::chrono::steady_clock::now() + 50ms,
                                       std::string(request, 8) + data.substr(number(request), number(request + 4) - number(request)));
                }
            closed = true;
            answers.join();
            ::close(client);
        });
        std::vector<WpnLink> links{{source, {}, pair[0], "Taker123_00001"}};
        std::atomic<bool> cancel{false};
        WpnTransferLimits limits;
        limits.links = [&] { return std::exchange(links, {}); };
        setTrafficLimits(200, 0);
        const auto begin = std::chrono::steady_clock::now();
        const bool done = runWpnGroup(home, id, limits, cancel, {});
        const auto took = std::chrono::steady_clock::now() - begin;
        setTrafficLimits(0, 0);
        uploader.join();
        require(done && bytes(home / "result") == data, named ? "Pushed file with its size" : "Pushed file without a size");
        require(took > 300ms && took < 2s, "A limited download uses its limit");
    }
}

void queue(const fs::path &root)
{
    Relay relay;
    User host(root, "Host", relay.port(), true), one(root, "One", relay.port(), true), two(root, "Two", relay.port(), true);
    meet({&host, &one, &two});
    host.preferences.uploads = 1;
    host.hub->configure(host.preferences);
    const auto data = noise(900000, 4);
    host.share("queued.mpg", data);
    one.wait([&] { return relay.shares("Host") == 1; }, "published file");
    setTrafficLimits(0, 700);
    const auto a = one.get(one.find("queued"), "a.mpg");
    one.wait([&] { return one.download(a).phase == Phase::Receiving; }, "first download runs");
    const auto b = two.get(two.find("queued"), "b.mpg");
    two.wait([&] { return two.download(b).phase == Phase::RemotelyQueued; }, "second download waits");
    require(two.download(b).text == "Remotely queued 1", "Real queue position: " + two.download(b).text);
    require(host.hub->uploadsQueued() == 1, "One local queue entry");
    setTrafficLimits(0, 0);
    one.complete(a, "a.mpg", data);
    const auto free = std::chrono::steady_clock::now();
    two.wait([&] { return two.download(b).completed > 0; }, "second download starts");
    std::cout << "Queued download saved bytes "
              << std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - free).count()
              << " ms after the slot was free" << std::endl;
    two.complete(b, "b.mpg", data);

    // Pause keeps what was received and resume continues from it.
    setTrafficLimits(0, 300);
    const auto c = one.get(one.find("queued"), "c.mpg");
    one.wait([&] { return one.download(c).completed > 100000; }, "part of the file");
    one.hub->pause(c);
    one.wait([&] { return !one.hub->busy(); }, "paused");
    const auto saved = one.download(c).completed;
    require(saved >= 65536 && saved < data.size() && one.download(c).phase == Phase::Paused, "Partial data is kept");
    require(!fs::exists(one.home / "c.mpg"), "No unfinished file appears under its final name");
    setTrafficLimits(0, 0);
    host.wait([&] { return !host.hub->busy(); }, "upload slot returned");
    one.hub->start(c);
    one.complete(c, "c.mpg", data);
    host.wait([&] { // The uploader reports a moment after the receiver has everything.
        const auto rows = host.hub->uploads();
        return !rows.empty() && rows.back().position == data.size();
    }, "last upload reaches the end");

    // Refusing uploads entirely is reported to the other side as busy.
    host.preferences.uploads = 0;
    host.hub->configure(host.preferences);
    const auto d = two.get(two.find("queued"), "d.mpg");
    two.hub->setAutomatic(d, 0, 0);
    two.wait([&] { return two.download(d).phase == Phase::Busy; }, "busy report");
    // A blocked user is refused as if the file did not exist.
    host.hub->permitted = [](const std::string &user, const std::string &) { return user.rfind("One", 0) != 0; };
    const auto e = one.get(one.find("queued"), "e.mpg");
    one.wait([&] { return one.download(e).text == "File unavailable"; }, "ignored user refused");
    require(one.hub->discard(e), "Delete an unfinished file");
}

void sources(const fs::path &root)
{
    Relay relay;
    auto first = std::make_unique<User>(root, "First", relay.port(), true);
    User second(root, "Second", relay.port(), true), wrong(root, "Wrong", relay.port(), true);
    const auto data = noise(3000000, 5);
    first->share("shared copy.zip", data);
    second.share("other name.zip", data);
    std::int64_t id = 0;
    {
        User taker(root, "Taker", relay.port(), true);
        meet({&taker, first.get(), &second, &wrong});
        taker.wait([&] { return relay.shares("First") == 1 && relay.shares("Second") == 1; }, "both copies");
        setTrafficLimits(900, 0);
        id = taker.get(taker.find("shared copy"), "result.zip");
        taker.wait([&] { return taker.download(id).phase == Phase::Receiving; }, "one source running");
        require(taker.hub->findSources(id), "Find sources");
        taker.wait([&] {
            const auto row = taker.download(id);
            return row.sources.size() == 2 && row.sources[0].phase == Phase::Receiving &&
                   row.sources[1].phase == Phase::Receiving;
        }, "two sources at the same time");
        // One uploader disappears. The other finishes the file.
        meet({&taker, &second, &wrong});
        first.reset();
        taker.wait([&] { return taker.download(id).sources[0].phase != Phase::Receiving; }, "lost source noticed");
        require(taker.download(id).sources[0].text == "Disconnected" ||
                taker.download(id).sources[0].text == "Connection reset by peer", taker.download(id).sources[0].text);
        taker.wait([&] { return taker.download(id).completed > 1500000; }, "progress from the remaining source");
    }
    // The program closed during the transfer. A new session finds sources by hash and resumes.
    setTrafficLimits(0, 0);
    User again(root, "Taker", relay.port(), true);
    meet({&again, &second, &wrong});
    const auto before = again.download(id);
    require(before.completed >= 1400000 && before.completed < data.size() && before.phase == Phase::Idle, "Restored checkpoint");
    again.hub->start(id);
    again.complete(id, "result.zip", data);

    // A copy whose bytes do not match its advertised hash never appears as a finished file.
    std::ofstream(wrong.home / "shared" / "bad.bin", std::ios::binary) << noise(50000, 6);
    const auto index = indexSharedFolders({wrong.home / "shared"});
    auto records = prepareWpnShares(index);
    records.front().legacyHash.replace(0, 4, records.front().legacyHash.substr(0, 4) == "ABCD" ? "1234" : "ABCD");
    wrong.hub->share(index.files);
    require(wrong.session.publish(records, wrong.session.stats().sessionId), "Publish a wrong hash");
    again.wait([&] { return relay.shares("Wrong") == 1; }, "wrong copy");
    const auto bad = again.get(again.find("bad"), "bad.bin");
    again.wait([&] { return again.download(bad).phase == Phase::Mismatch; }, "hash mismatch");
    require(!fs::exists(again.home / "bad.bin"), "Mismatched data stays unpublished");
}

// Exchange files with a separately run client. "take NAME" downloads what the
// other user shares. "give FILE" shares one file until that upload has finished.
int beside(const fs::path &root, const std::string &mode, const std::string &argument, bool open)
{
    Relay relay;
    User self(root, "IronUser", relay.port(), open);
    relay.startsUploads = mode == "take"; // The other side is WinPy.
    if (mode == "take") {
        std::cout << "relay " << relay.port() << std::endl;
        self.wait([&] { return relay.shares("WinPyUser") == 1; }, "the other user", 20s);
        const auto offer = self.find(argument);
        const auto id = self.get(offer, "taken.bin");
        self.wait([&] { return self.download(id).phase == Phase::Complete; }, "download", 15s);
        fs::copy_file(self.home / "taken.bin", fs::path(argument).filename().string() + ".taken");
        std::cout << "taken " << offer.size << " from " << offer.user << std::endl;
    } else {
        self.share(fs::path(argument).filename().string(), bytes(argument));
        self.wait([&] { return relay.shares("IronUser") == 1; }, "publish");
        std::cout << "relay " << relay.port() << std::endl;
        self.wait([&] {
            const auto rows = self.hub->uploads();
            return !rows.empty() && !transferRunning(rows.front().phase) && rows.front().phase != Phase::LocallyQueued;
        }, "upload", 15s);
        const auto row = self.hub->uploads().front();
        std::cout << "given to " << row.user << ": " << row.text << ", reached " << row.position << " of " << row.size << std::endl;
    }
    return 0;
}

// What others are told about a user: audio details, upload slots and 1252 names.
void details(const fs::path &root)
{
    std::string mp3;
    while (mp3.size() < 200000)
        mp3 += std::string("\xff\xfb\x90\x00", 4) + std::string(413, '\x11'); // 128 kbit/s, 44100 Hz
    const auto file = root / "sound.mp3";
    std::ofstream(file, std::ios::binary) << mp3;
    const auto media = readMediaInfo(file);
    require(media.bitrate == 128 && media.frequency == 44100 && media.seconds >= 11 && media.seconds <= 13, "MPEG header is read");
    std::ofstream(root / "text.mp3") << "This is not sound.";
    require(!readMediaInfo(root / "text.mp3").bitrate, "Nothing is invented for a file without audio");
    require(!readMediaInfo(root / "missing.mp3").bitrate, "A missing file has no details");

    Relay relay;
    User host(root, "Host", relay.port(), true), one(root, "One", relay.port(), true);
    one.others = {&host};
    host.share("Caf\xc3\xa9 sound.mp3", mp3);
    host.share("plain.txt", "words");
    one.wait([&] { return relay.shares("Host") == 2; }, "published files");
    for (const auto &[word, rate] : {std::pair<const char *, unsigned>{"sound", 128}, {"plain", 0}}) {
        one.find(word);
        const auto hit = std::find_if(one.events.rbegin(), one.events.rend(), [](const auto &event) { return event.kind == Kind::SearchHit; });
        require(hit != one.events.rend() && hit->bitrate == rate && (hit->seconds == media.seconds) == (rate != 0), "Search shows the audio details of " + hit->path);
        if (rate)
            require(hit->path.find("Caf\xe9 sound.mp3") != std::string::npos, "The name travels in Windows-1252: " + hit->path);
    }

    // The first change comes right after login, sooner than the network may be told.
    host.preferences.uploads = 4;
    host.hub->configure(host.preferences);
    one.wait([&] { return relay.status("Host") == "9004 (4 of 4 available)"; }, "upload slots reported");

    Settings settings(root / "settings");
    settings.setDesktopLayout("window", "1");
    try {
        settings.atomically([&] {
            settings.setDesktopLayout("window", "2");
            settings.atomically([&] { settings.setDesktopLayout("colour-scheme", "x"); });
            throw std::runtime_error("stop");
        });
        require(false, "The failure is passed on");
    } catch (const std::runtime_error &error) {
        require(std::string(error.what()) == "stop", error.what());
    }
    require(settings.desktopLayout("window") == "1" && settings.desktopLayout("colour-scheme").empty(), "A failed group changes nothing");
}

int main(int argc, char **argv)
{
    if (argc == 3 && std::string(argv[1]) == "--relay") {
        Relay relay(static_cast<std::uint16_t>(std::atoi(argv[2])));
        std::cout << "relay " << relay.port() << std::endl;
        std::string line;
        while (std::getline(std::cin, line)) {}
        return 0;
    }
    const std::map<std::string, void (*)(const fs::path &)> cases{
        {"direct", direct}, {"reverse", reverse}, {"queue", queue}, {"sources", sources}, {"peers", peers}, {"details", details}};
    const bool external = argc == 4 && (std::string(argv[1]) == "take" || std::string(argv[1]) == "give");
    if (!external && (argc != 2 || !cases.count(argv[1]))) {
        std::cerr << "Choose direct, reverse, queue, sources, peers or details\n";
        return 2;
    }
    std::string pattern = (fs::temp_directory_path() / "ironmx-hub-XXXXXX").string();
    const fs::path root = ::mkdtemp(pattern.data());
    int result = 0;
    try {
        if (external) {
            beside(root, argv[1], argv[2], std::string(argv[3]) == "open");
            fs::remove_all(root);
            return 0;
        }
        cases.at(argv[1])(root);
        std::cout << "PASS WinMX transfers: " << argv[1] << '\n';
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        result = 1;
    }
    fs::remove_all(root);
    return result;
}
