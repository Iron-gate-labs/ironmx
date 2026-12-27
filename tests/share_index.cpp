// The index of shared files.
//   library | search | announce         tests
//   make DIR COUNT                      a library of small files with random names, 200 to a folder
//   bench DIR PROFILE                   times and memory for it
#include "ironmx/share_index.h"
#include "ironmx/wpn_hub.h"
#include "ironmx/wpn_identity.h"
#include "ironmx/wpn_secondary.h"
#include "nap_serving.h"
#include "wpn_index.h"
#include "wpn_relay.h"

#include <sys/resource.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <random>
#include <set>
#include <stdexcept>
#include <thread>

using namespace ironmx;
using namespace std::chrono_literals;
namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

namespace {

void require(bool condition, const std::string &description)
{
    if (!condition)
        throw std::runtime_error(description);
}

void put(const fs::path &file, const std::string &text)
{
    fs::create_directories(file.parent_path());
    std::ofstream(file, std::ios::binary) << text;
}

void hole(const fs::path &file, std::uint64_t size)
{
    put(file, "start");
    fs::resize_file(file, size);
}

struct Temporary {
    fs::path path;
    Temporary()
    {
        auto name = (fs::temp_directory_path() / "ironmx-index-XXXXXX").string();
        path = fs::canonical(mkdtemp(name.data()));
    }
    ~Temporary() { fs::remove_all(path); }
};

std::size_t scan(ShareIndex &index, const std::vector<SharedFolderRule> &rules)
{
    ShareIndex::Progress progress;
    require(index.scan(rules, progress), "A complete scan");
    return progress.read;
}

std::set<std::string> names(const ShareIndex &index)
{
    std::set<std::string> result;
    index.list(1000000, [&](const wpn::IndexedFile &file) { result.insert(file.path); });
    return result;
}

void library()
{
    Temporary home;
    const auto music = home.path / "Music", other = home.path / "other" / "Music", profile = home.path / "profile";
    fs::create_directories(profile);
    put(music / "one.mp3", "first file");
    put(music / "Album" / "two.ogg", "second file");
    put(music / "Album" / "notes.txt", "third file");
    put(music / ".hidden" / "secret.txt", "secret");
    put(music / "half.mp3.ironmx-7" / "payload.partial", "partial");
    put(music / "nothing.txt", "");
    put(other / "one.mp3", "another first file");
    put(other / "three.mp3", "fourth file");
    fs::create_symlink(home.path / "other", music / "link");
    hole(music / "two gigabytes.iso", 2147483648u);
    hole(music / "largest.iso", 4294967293u);
    hole(music / "four gigabytes.iso", 4294967296u);
    hole(music / "huge.iso", 34359738368u);
    const std::vector<SharedFolderRule> rules{{music, {}, true}, {other, {}, true}};
    {
        ShareIndex index(profile);
        require(scan(index, rules) == 9, "Everything new is read");
        const auto totals = index.totals();
        require(totals.files == 9 && totals.winmx == 6 && totals.tooLarge == 2 && totals.unread == 0 && totals.opennap == 6, "What can be announced");
        require(totals.bytes == 2147483648ull + 4294967293ull + 4294967296ull + 34359738368ull + 10 + 11 + 10 + 11, "The size of all files");
        require(names(index) == std::set<std::string>{"Music\\one.mp3", "Music\\Album\\two.ogg", "Music\\Album\\notes.txt", "Music\\three.mp3",
                                                      "Music\\two gigabytes.iso", "Music\\largest.iso"}, "The files that WinMX can have");
        const auto huge = index.find("Music\\huge.iso");
        require(huge && huge->size == 34359738368u && sharedFileUnchanged(*huge), "A size of 64 bits");
        require(index.find("Music\\one.mp3")->path == music / "one.mp3" && !index.find("Music\\.hidden\\secret.txt") && !index.find("Music\\link"), "The first of two equal names");
        for (const auto &record : index.winmxRecords(100)) {
            const auto file = index.find(record.wireName);
            require(file->size == record.size && record.legacyHash == wpnLegacyHash(file->path, file->size), "Hash of " + record.wireName);
        }
        require(index.openNapFiles(100, openNapSizeLimit).size() == 6 && index.openNapFiles(100, UINT64_MAX).size() == 8, "Large files only where they are wanted");
        require(index.folders().size() == 3 && index.folders().front().path == music.u8string(), "Folders");
        const auto page = index.page(music.u8string(), ShareIndex::Order::Size, false, 0, 2);
        require(page.size() == 2 && page[0].size == 34359738368u && page[1].size == 4294967296u, "The largest ones first");
        require(index.page(music.u8string(), ShareIndex::Order::Name, true, 2, 100).size() == 4, "The rest of a folder");
        require(scan(index, rules) == 0, "Nothing is read again");
    }
    ShareIndex index(profile);
    const auto first = index.winmxRecords(2);
    put(music / "Album" / "notes.txt", "changed file");
    put(music / "a new one.txt", "new file");
    fs::remove(music / "Album" / "two.ogg");
    fs::rename(music / "two gigabytes.iso", music / "renamed.iso");
    require(scan(index, rules) == 3, "Only new and changed files are read, also after a restart");
    require(names(index) == std::set<std::string>{"Music\\one.mp3", "Music\\Album\\notes.txt", "Music\\a new one.txt", "Music\\three.mp3",
                                                  "Music\\renamed.iso", "Music\\largest.iso"}, "What is there now");
    const auto again = index.winmxRecords(2);
    require(std::any_of(again.begin(), again.end(), [&](const auto &item) { return item.wireName == first[0].wireName || item.wireName == first[1].wireName; }), "A stable choice");

    // What is no longer shared goes at once, before any folder is read.
    std::vector<ShareTotals> steps;
    ShareIndex::Progress progress;
    require(index.scan({{music, "mp3 txt", false}}, progress, [&] { steps.push_back(index.totals()); }), "Fewer files");
    require(steps.front().files == 3 && !index.find("Music\\three.mp3") && !index.find("Music\\Album\\notes.txt"), "Withdrawn first: " + std::to_string(steps.front().files));
    require(names(index) == std::set<std::string>{"Music\\one.mp3", "Music\\a new one.txt"}, "Types and subfolders");
    scan(index, {{music, "", true}, {music / "Album", "", true}});
    require(index.totals().files == 8, "A folder inside another one is listed once: " + std::to_string(index.totals().files));
    ShareIndex::Progress stopped;
    stopped.cancel = true;
    require(!index.scan({{music, "", true}}, stopped) && index.totals().files == 8, "A cancelled scan removes nothing");
    scan(index, {});
    require(index.totals().files == 0 && index.folders().empty() && !index.find("Music\\one.mp3"), "No folders, no files");

    put(profile / "damaged" / "shares.sqlite3", "this is not a database");
    ShareIndex repaired(profile / "damaged");
    require(scan(repaired, rules) == 9, "A damaged index is made again");
}

const char *const syllables[] = {"ka", "lo", "mi", "ren", "tos", "vel", "dra", "sun", "pir", "gol", "hem", "ist", "aur", "bel", "cyn", "fro"};

std::string word(std::mt19937 &random)
{
    std::string text;
    for (unsigned i = 1 + random() % 4; i; --i)
        text += syllables[random() % 16];
    if (random() % 9 == 0)
        text += "s";
    if (random() % 40 == 0)
        text += "\xc3\xa9";
    return text;
}

void search()
{
    Temporary home;
    std::mt19937 random(7);
    const char *const joins[] = {" ", " - ", "_", "'", ".", ""}, *const ends[] = {"mp3", "ogg", "avi", "zip", "txt"};
    std::set<std::string> words;
    for (int i = 0; i < 3000; ++i) {
        std::string name;
        for (unsigned n = 1 + random() % 5; n; --n) {
            const auto next = word(random);
            words.insert(next);
            name += (name.empty() ? "" : joins[random() % 6]) + next;
        }
        put(home.path / "Files" / (std::to_string(i % 20) + " " + word(random)) / (name + "." + ends[random() % 5]), name);
    }
    fs::create_directories(home.path / "profile");
    ShareIndex index(home.path / "profile");
    scan(index, {{home.path / "Files", {}, true}});
    std::vector<wpn::IndexedFile> files;
    index.list(100000, [&](const wpn::IndexedFile &file) { files.push_back(file); });
    require(files.size() == index.totals().files && files.size() > 2900, "All files");

    // The word list must find exactly what comparing every file finds.
    const std::vector<std::string> pool(words.begin(), words.end());
    unsigned found = 0, asked = 0;
    for (int i = 0; i < 4000; ++i) {
        std::string text;
        for (unsigned n = 1 + random() % 3; n; --n) {
            auto next = pool[random() % pool.size()];
            if (random() % 3 == 0)
                next = next.substr(random() % 2, 1 + random() % next.size());
            const char *const signs[] = {"", "", "", "-", "~", "\""};
            const std::string sign = signs[random() % 6];
            text += (text.empty() ? "" : " ") + sign + next + (sign == "\"" ? joins[random() % 6] + pool[random() % pool.size()] + "\"" : "");
        }
        const auto query = wpn::Query::words(text, random() % 4 ? 0 : random() % 4);
        if (!query.useful())
            continue;
        ++asked;
        std::set<std::string> expected, actual;
        for (const auto &file : files)
            if (query.matches(file))
                expected.insert(file.path);
        for (const auto &file : index.search(query, 100000))
            actual.insert(file.path);
        found += !expected.empty();
        require(actual == expected, "Search for " + text + ": " + std::to_string(actual.size()) + " instead of " + std::to_string(expected.size()));
    }
    require(found > 500 && asked > 3000, "Searches that say something: " + std::to_string(found) + " of " + std::to_string(asked));
    const auto same = index.search(wpn::Query::digest(files[5].hash.substr(0, 16)), 100000);
    require(std::any_of(same.begin(), same.end(), [&](const auto &file) { return file.path == files[5].path && file.tail() == files[5].tail(); }), "By hash");
    require(index.search(wpn::Query::words(pool[3], 0), 1).size() <= 1, "No more than wanted");
}

bool until(const std::function<bool()> &done, std::chrono::seconds limit = 15s)
{
    for (const auto end = Clock::now() + limit; Clock::now() < end; std::this_thread::sleep_for(10ms))
        if (done())
            return true;
    return done();
}

void announce()
{
    Temporary home;
    const auto files = home.path / "Files";
    for (int i = 0; i < 300; ++i)
        put(files / ("plain " + std::to_string(i) + ".txt"), "file " + std::to_string(i));
    hole(files / "large" / "three gigabytes.iso", 3221225472u);
    hole(files / "large" / "last one.iso", 4294967293u);
    hole(files / "large" / "too large.iso", 4294967296u);
    fs::create_directories(home.path / "profile");
    const auto index = std::make_shared<ShareIndex>(home.path / "profile");
    scan(*index, {{files, {}, true}});

    Relay relay;
    WpnSecondary ann, bob;
    const auto connect = [&](WpnSecondary &session, const char *name) {
        SecondaryConfig config;
        config.endpoint = {"127.0.0.1", relay.port(), EncryptionPolicy::AllowUnencrypted};
        config.nickname = name;
        require(session.connect(config) && until([&] { return session.stats().state == SecondaryStats::State::Online; }), "Online");
    };
    connect(ann, "Ann");
    connect(bob, "Bob");
    const auto id = ann.stats().sessionId;
    require(ann.publish(index, 100, id) && until([&] { return relay.shares("Ann") == 100; }), "As many files as wanted");
    std::this_thread::sleep_for(300ms);
    require(relay.shares("Ann") == 100, "Not more");
    require(ann.publish(index, maxAnnounced, id) && until([&] { return relay.shares("Ann") == 302; }), "All files that WinMX can have: " + std::to_string(relay.shares("Ann")));
    require(bob.search(5, "iso gigabytes"), "Search");
    std::vector<SecondaryEvent> events;
    const auto saw = [&](SecondaryEvent::Kind kind, const std::string &path, std::uint64_t size) {
        return until([&] {
            for (auto &event : bob.drain())
                events.push_back(std::move(event));
            return std::any_of(events.begin(), events.end(), [&](const auto &event) { return event.kind == kind && event.path == path && event.size == size; });
        });
    };
    require(saw(SecondaryEvent::Kind::SearchHit, "Files\\large\\three gigabytes.iso", 3221225472u), "The size in a result is exact");
    require(bob.browse(events.front().peerId, ann.stats().assignedName), "Browse");
    require(saw(SecondaryEvent::Kind::BrowseEntry, "Files\\large\\last one.iso", 4294967293u) &&
            until([&] { bob.drain().swap(events); return std::any_of(events.begin(), events.end(), [](const auto &event) { return event.kind == SecondaryEvent::Kind::BrowseEnd; }) || events.empty(); }),
            "The size in a file list is exact");

    // Only the difference travels.
    std::string note;
    const auto noted = [&](const std::string &text) {
        return until([&] {
            for (const auto &event : ann.drain())
                if (event.kind == SecondaryEvent::Kind::Notice)
                    note = event.text;
            return note == text;
        });
    };
    put(files / "plain 5.txt", "changed");
    fs::remove(files / "plain 6.txt");
    put(files / "new.txt", "new");
    scan(*index, {{files, {}, true}});
    require(ann.publish(index, maxAnnounced, id) && noted("2 WPN share records sent, 2 withdrawn"), "Differences: " + note);
    require(until([&] { return relay.shares("Ann") == 302; }), "Files after the change");
    require(ann.publish(nullptr, 0, id) && until([&] { return relay.shares("Ann") == 0; }), "Nothing");

    // OpenNap: the same, with the limits of a server.
    asio::io_context io;
    std::vector<std::pair<unsigned, std::string>> sent;
    NapServing serving(io, [&](std::uint16_t type, std::string text) { sent.emplace_back(type, std::move(text)); }, [](NapEvent) {});
    const auto messages = [&] { io.restart(); io.run_for(5s); return std::exchange(sent, {}); };
    require(serving.publish(index->openNapFiles(maxAnnounced, UINT64_MAX), UINT64_MAX) && serving.announced() == 303, "Everything to a server that can take it");
    const auto all = messages();
    require(all.size() == 303 && std::any_of(all.begin(), all.end(), [](const auto &item) { return item.first == 100 && item.second.find(" 4294967296 0 ") != std::string::npos; }), "The full size as text");
    serving.publish(index->openNapFiles(maxAnnounced, openNapSizeLimit));
    require(messages() == std::vector<std::pair<unsigned, std::string>>{{102, "Files\\large\\too large.iso"}}, "Only the large file is withdrawn");
    fs::remove(files / "plain 7.txt");
    put(files / "one more.txt", "one more");
    scan(*index, {{files, {}, true}});
    serving.publish(index->openNapFiles(maxAnnounced, openNapSizeLimit));
    const auto difference = messages();
    require(difference.size() == 2 && difference[0].first == 102 && difference[1].first == 100, "Only what is different");
    serving.setMost(50);
    require(serving.announced() == 50, "A server that takes fewer");
    serving.publish(index->openNapFiles(maxAnnounced, openNapSizeLimit));
    require(serving.announced() == 50 && messages().empty(), "And is not asked again");
}

void make(const fs::path &root, unsigned count)
{
    std::mt19937 random(count);
    fs::path folder;
    for (unsigned i = 0; i < count; ++i) {
        if (i % 200 == 0) {
            folder = root / (word(random) + " " + word(random)) / std::to_string(i / 200);
            fs::create_directories(folder);
        }
        const auto file = folder / (word(random) + " " + word(random) + " - " + word(random) + " " + word(random) + " " + std::to_string(i) + (i % 5 ? ".mp3" : ".zip"));
        std::ofstream(file, std::ios::binary) << file.filename().u8string();
        fs::resize_file(file, 100000 + random() % 9000000); // Takes no room, but is read like a file of this size.
    }
}

double memory() // MiB in use now, not the most ever.
{
    std::ifstream input("/proc/self/statm");
    std::size_t all = 0, resident = 0;
    input >> all >> resident;
    return static_cast<double>(resident) * static_cast<double>(sysconf(_SC_PAGESIZE)) / 1048576;
}

void bench(const fs::path &root, const fs::path &profile)
{
    fs::create_directories(profile);
    const auto since = [](Clock::time_point start) { return std::chrono::duration<double>(Clock::now() - start).count(); };
    const auto before = memory();
    const auto index = std::make_shared<ShareIndex>(profile);
    const std::vector<SharedFolderRule> rules{{root, {}, true}};
    for (const char *name : {"first", "again"}) {
        ShareIndex::Progress progress;
        const auto start = Clock::now();
        double listed = 0, longest = 0;
        std::atomic<bool> done{false};
        std::thread scanning([&] {
            index->scan(rules, progress, [&] { if (progress.listed && listed == 0) listed = since(start); });
            done = true;
        });
        while (!done) { // What the window asks for meanwhile.
            const auto asked = Clock::now();
            index->totals();
            if (const auto folders = index->folders(); !folders.empty())
                index->page(folders.front().path, ShareIndex::Order::Name, true, 0, 2000);
            index->find("nothing\\like this");
            longest = std::max(longest, since(asked));
            std::this_thread::sleep_for(5ms);
        }
        scanning.join();
        std::cout << name << ": listed_s=" << listed << " complete_s=" << since(start) << " read=" << progress.read << " longest_wait_ms=" << longest * 1000 << '\n';
    }
    const auto totals = index->totals();
    std::cout << "files=" << totals.files << " winmx=" << totals.winmx << " memory_MiB=" << memory() - before << " words_MiB=" << static_cast<double>(index->memory()) / 1048576
              << " database_MiB=" << static_cast<double>(fs::file_size(profile / "shares.sqlite3")) / 1048576 << '\n';
    std::mt19937 random(99);
    std::vector<double> times;
    std::size_t hits = 0;
    for (int i = 0; i < 2000; ++i) {
        const auto query = wpn::Query::words((i % 10 == 9 ? "~" : "") + word(random) + (i % 2 ? " " + word(random) : ""), 0);
        const auto start = Clock::now();
        hits += index->search(query, 40).size();
        times.push_back(since(start) * 1000);
    }
    std::sort(times.begin(), times.end());
    std::cout << "search_ms: median=" << times[1000] << " 99%=" << times[1980] << " worst=" << times.back() << " results=" << hits << '\n';
    auto start = Clock::now();
    const auto records = index->winmxRecords(defaultAnnounced);
    std::cout << "announce " << records.size() << ": " << since(start) * 1000 << " ms\n";
    start = Clock::now();
    std::size_t listed = 0;
    index->list(65535, [&](const wpn::IndexedFile &) { ++listed; });
    std::cout << "file list " << listed << ": " << since(start) * 1000 << " ms\n";
}

} // namespace

int main(int argc, char **argv)
{
    const std::string scenario = argc > 1 ? argv[1] : "";
    try {
        if (scenario == "library")
            library();
        else if (scenario == "search")
            search();
        else if (scenario == "announce")
            announce();
        else if (scenario == "make" && argc == 4)
            make(argv[2], static_cast<unsigned>(std::stoul(argv[3])));
        else if (scenario == "bench" && argc == 4)
            bench(argv[2], argv[3]);
        else
            return 2;
    } catch (const std::exception &error) {
        std::cerr << scenario << ": " << error.what() << '\n';
        return 1;
    }
}
