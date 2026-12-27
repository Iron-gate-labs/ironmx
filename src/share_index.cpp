#include "ironmx/share_index.h"
#include "ironmx/wpn_identity.h"
#include "ironmx/wpn_secondary.h"
#include "wpn_index.h"

#include <sqlite3.h>

#include <algorithm>
#include <chrono>
#include <limits>
#include <map>
#include <mutex>
#include <set>
#include <stdexcept>
#include <thread>
#include <unordered_map>

namespace ironmx {
namespace {

namespace fs = std::filesystem;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

constexpr int schema = 1;
// Checked for every use on WinMX: read completely, with a size that it can write.
#define WINMX_FILES "length(hash)=20 AND size BETWEEN 1 AND 4294967293"
static_assert(wpnSizeLimit == 4294967293u);

std::int64_t ticks(fs::file_time_type value) { return static_cast<std::int64_t>(value.time_since_epoch().count()); }
fs::file_time_type fromTicks(std::int64_t value) { return fs::file_time_type(fs::file_time_type::duration(value)); }

class Statement {
public:
    Statement(sqlite3 *db, const char *text) : db(db)
    {
        if (sqlite3_prepare_v2(db, text, -1, &handle, nullptr) != SQLITE_OK)
            throw std::runtime_error(sqlite3_errmsg(db));
    }
    ~Statement() { sqlite3_finalize(handle); }
    Statement(const Statement &) = delete;
    Statement &operator=(const Statement &) = delete;

    Statement &with(std::string_view value)
    {
        sqlite3_bind_text64(handle, ++at, value.data(), value.size(), SQLITE_TRANSIENT, SQLITE_UTF8);
        return *this;
    }
    Statement &with(std::int64_t value) { sqlite3_bind_int64(handle, ++at, value); return *this; }
    Statement &bytes(std::string_view value)
    {
        sqlite3_bind_blob64(handle, ++at, value.data(), value.size(), SQLITE_TRANSIENT);
        return *this;
    }
    // After the last row the statement is ready for other values.
    bool next()
    {
        const auto result = sqlite3_step(handle);
        if (result == SQLITE_ROW)
            return true;
        reset();
        if (result != SQLITE_DONE)
            throw std::runtime_error(sqlite3_errmsg(db));
        return false;
    }
    void run() { while (next()) {} }
    void reset() { sqlite3_reset(handle); at = 0; }
    std::int64_t number(int column) const { return sqlite3_column_int64(handle, column); }
    bool null(int column) const { return sqlite3_column_type(handle, column) == SQLITE_NULL; }
    std::string text(int column) const
    {
        const auto *value = static_cast<const char *>(sqlite3_column_blob(handle, column));
        return value ? std::string(value, static_cast<std::size_t>(sqlite3_column_bytes(handle, column))) : std::string{};
    }

private:
    sqlite3 *db;
    sqlite3_stmt *handle = nullptr;
    int at = 0;
};

struct Connection {
    sqlite3 *db = nullptr;
    explicit Connection(const fs::path &file)
    {
        if (sqlite3_open_v2(file.u8string().c_str(), &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr) != SQLITE_OK) {
            const std::string problem = db ? sqlite3_errmsg(db) : "Out of memory";
            sqlite3_close(db);
            throw std::runtime_error(problem);
        }
        sqlite3_busy_timeout(db, 5000);
    }
    ~Connection() { sqlite3_close(db); }
    Connection(const Connection &) = delete;
    Connection &operator=(const Connection &) = delete;
    void run(const char *text)
    {
        if (sqlite3_exec(db, text, nullptr, nullptr, nullptr) != SQLITE_OK)
            throw std::runtime_error(sqlite3_errmsg(db));
    }
};

// Several changes that others see at once. Without finish() none of them happened.
class Change {
public:
    explicit Change(Connection &connection) : connection(connection) { connection.run("BEGIN IMMEDIATE"); }
    ~Change()
    {
        if (open)
            sqlite3_exec(connection.db, "ROLLBACK", nullptr, nullptr, nullptr);
    }
    void finish() { connection.run("COMMIT"); open = false; }
    void next() { finish(); connection.run("BEGIN IMMEDIATE"); open = true; }

private:
    Connection &connection;
    bool open = true;
};

void prepare(const fs::path &file)
{
    Connection connection(file);
    connection.run("PRAGMA journal_mode=WAL");
    {
        Statement version(connection.db, "PRAGMA user_version");
        if (version.next() && version.number(0) == schema)
            return;
    }
    Change change(connection);
    connection.run("DROP TABLE IF EXISTS files; DROP TABLE IF EXISTS folders; DROP TABLE IF EXISTS rules;"
                   "CREATE TABLE rules (root TEXT PRIMARY KEY NOT NULL, extensions TEXT NOT NULL, recursive INTEGER NOT NULL) WITHOUT ROWID;"
                   "CREATE TABLE folders (id INTEGER PRIMARY KEY, path TEXT UNIQUE NOT NULL, root TEXT NOT NULL);"
                   // A file without "hash" has not been read yet. An empty one is for a file that
                   // WinMX cannot have, or that could not be read.
                   "CREATE TABLE files (id INTEGER PRIMARY KEY AUTOINCREMENT, folder INTEGER NOT NULL, name TEXT NOT NULL,"
                   " wire TEXT NOT NULL, size INTEGER NOT NULL, modified INTEGER NOT NULL, hash BLOB,"
                   " bitrate INTEGER NOT NULL DEFAULT 0, frequency INTEGER NOT NULL DEFAULT 0, seconds INTEGER NOT NULL DEFAULT 0,"
                   " UNIQUE(folder, name));"
                   "CREATE INDEX files_wire ON files(wire);"
                   "CREATE INDEX files_hash ON files(hash) WHERE length(hash)=20;"
                   "CREATE INDEX files_unread ON files(id) WHERE hash IS NULL;"
                   "PRAGMA user_version=1;");
    change.finish();
}

constexpr const char *hexDigits = "0123456789ABCDEF";

std::string toHex(std::string_view bytes)
{
    std::string text;
    for (const unsigned char byte : bytes) {
        text += hexDigits[byte >> 4];
        text += hexDigits[byte & 15];
    }
    return text;
}

std::string fromHex(std::string_view text)
{
    const auto digit = [](char c) { return c >= 'a' ? c - 'a' + 10 : c >= 'A' ? c - 'A' + 10 : c - '0'; };
    std::string bytes;
    for (std::size_t i = 0; i + 1 < text.size(); i += 2)
        bytes += static_cast<char>(digit(text[i]) * 16 + digit(text[i + 1]));
    return bytes;
}

// Which files have which words. Only numbers of files, so it stays small.
struct Words {
    std::vector<std::pair<std::string, std::vector<std::uint32_t>>> words; // Both in order.
    std::vector<std::uint32_t> all;
    std::size_t bytes = 0;

    explicit Words(Connection &connection)
    {
        std::unordered_map<std::string, std::vector<std::uint32_t>> found;
        std::string key;
        Statement rows(connection.db, "SELECT id, wire FROM files WHERE " WINMX_FILES " ORDER BY id");
        while (rows.next()) {
            const auto id = static_cast<std::uint32_t>(rows.number(0));
            all.push_back(id);
            wpn::splitWords(wpn::lowered(rows.text(1)), [&](std::string_view word) {
                key.assign(word);
                auto &files = found[key];
                if (files.empty() || files.back() != id)
                    files.push_back(id);
            });
        }
        words.reserve(found.size());
        while (!found.empty()) {
            auto entry = found.extract(found.begin());
            entry.mapped().shrink_to_fit();
            words.emplace_back(std::move(entry.key()), std::move(entry.mapped()));
        }
        std::sort(words.begin(), words.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
        all.shrink_to_fit();
        bytes = all.capacity() * 4 + words.capacity() * sizeof(words[0]);
        for (const auto &[word, files] : words)
            bytes += files.capacity() * 4 + (word.capacity() > 15 ? word.capacity() + 1 : 0);
    }

    std::vector<std::uint32_t> with(const wpn::Query::Need &need) const
    {
        std::vector<std::uint32_t> result;
        unsigned lists = 0;
        const auto add = [&](const std::vector<std::uint32_t> &files) {
            result.insert(result.end(), files.begin(), files.end());
            ++lists;
        };
        if (need.inside) {
            for (const auto &[word, files] : words)
                if (word.find(need.text) != word.npos)
                    add(files);
        } else {
            for (auto at = std::lower_bound(words.begin(), words.end(), need.text, [](const auto &a, const auto &b) { return a.first < b; });
                 at != words.end() && at->first.compare(0, need.text.size(), need.text) == 0; ++at)
                if (at->first.size() <= need.text.size() + need.longer)
                    add(at->second);
        }
        if (lists > 1) {
            std::sort(result.begin(), result.end());
            result.erase(std::unique(result.begin(), result.end()), result.end());
        }
        return result;
    }

    std::vector<std::uint32_t> candidates(const wpn::Query &query) const
    {
        const auto needs = query.needs();
        if (needs.empty())
            return all;
        std::vector<std::uint32_t> result;
        for (std::size_t i = 0; i < needs.size(); ++i) {
            const auto next = with(needs[i]);
            if (!i) {
                result = next;
            } else {
                std::vector<std::uint32_t> both;
                std::set_intersection(result.begin(), result.end(), next.begin(), next.end(), std::back_inserter(both));
                result = std::move(both);
            }
            if (result.empty())
                break;
        }
        return result;
    }
};

constexpr const char *fileColumns = "SELECT d.root, d.path, f.name, f.wire, f.size, f.modified, f.bitrate, f.frequency, f.seconds, f.hash "
                                    "FROM files f JOIN folders d ON d.id=f.folder ";

SharedFile fileFrom(const Statement &row)
{
    SharedFile file;
    file.root = fs::u8path(row.text(0));
    file.path = fs::u8path(row.text(1)) / fs::u8path(row.text(2));
    file.wireName = row.text(3);
    file.size = static_cast<std::uint64_t>(row.number(4));
    file.modified = fromTicks(row.number(5));
    file.media = {static_cast<std::uint32_t>(row.number(6)), static_cast<std::uint32_t>(row.number(7)), static_cast<std::uint32_t>(row.number(8))};
    return file;
}

wpn::IndexedFile indexedFrom(const Statement &row)
{
    wpn::IndexedFile file;
    file.path = row.text(0);
    file.lower = wpn::lowered(file.path);
    file.available = static_cast<std::uint32_t>(row.number(1));
    file.hash = row.text(2);
    const auto rate = row.number(3);
    file.bitrate = rate ? static_cast<std::uint16_t>(std::min<std::int64_t>(rate, 65535)) : 24;
    file.frequency = rate ? static_cast<std::uint32_t>(row.number(4)) : 16000;
    file.seconds = rate ? static_cast<std::uint32_t>(row.number(5)) : 600;
    return file;
}

} // namespace

struct ShareIndex::Impl {
    fs::path file;
    std::mutex scanning;
    // Two, so that a large question from the window does not hold up a search.
    struct Reader { std::mutex mutex; std::unique_ptr<Connection> connection; };
    mutable Reader window, network;

    mutable std::mutex mutex;
    ShareTotals totals;
    std::vector<ShareFolder> folders;
    std::shared_ptr<const Words> words;

    void refresh(Connection &connection, unsigned skipped, bool search)
    {
        ShareTotals next;
        next.skipped = skipped;
        std::vector<ShareFolder> list;
        {
            Statement row(connection.db, "SELECT COUNT(*), COALESCE(SUM(size),0), COALESCE(SUM(" WINMX_FILES "),0),"
                          " COALESCE(SUM(hash IS NOT NULL AND size BETWEEN 1 AND 4294967295),0), COALESCE(SUM(size>4294967293),0),"
                          " COALESCE(SUM(hash IS NULL),0) FROM files");
            if (row.next()) {
                next.files = static_cast<std::size_t>(row.number(0));
                next.bytes = static_cast<std::uint64_t>(row.number(1));
                next.winmx = static_cast<std::size_t>(row.number(2));
                next.opennap = static_cast<std::size_t>(row.number(3));
                next.tooLarge = static_cast<std::size_t>(row.number(4));
                next.unread = static_cast<std::size_t>(row.number(5));
            }
        }
        {
            Statement row(connection.db, "SELECT d.path, COUNT(*), SUM(f.size) FROM files f JOIN folders d ON d.id=f.folder GROUP BY f.folder");
            while (row.next())
                list.push_back({row.text(0), static_cast<std::size_t>(row.number(1)), static_cast<std::uint64_t>(row.number(2))});
        }
        std::sort(list.begin(), list.end(), [](const auto &a, const auto &b) { return a.path < b.path; });
        auto fresh = search ? std::make_shared<const Words>(connection) : nullptr;
        std::lock_guard lock(mutex);
        totals = next;
        folders = std::move(list);
        if (fresh)
            words = std::move(fresh);
    }

    // Files that the user no longer shares are gone before anything else is done.
    bool withdraw(Connection &connection, const std::vector<SharedFolderRule> &rules)
    {
        Change change(connection);
        std::map<std::string, const SharedFolderRule *> wanted;
        for (const auto &rule : rules) {
            std::error_code error;
            const auto root = fs::canonical(rule.path, error);
            if (!error)
                wanted.emplace(root.u8string(), &rule);
        }
        bool less = false;
        std::vector<std::string> gone;
        {
            Statement old(connection.db, "SELECT root, extensions, recursive FROM rules");
            Statement narrow(connection.db, "SELECT f.id, f.name FROM files f JOIN folders d ON d.id=f.folder WHERE d.root=?");
            Statement remove(connection.db, "DELETE FROM files WHERE id=?");
            Statement deeper(connection.db, "DELETE FROM files WHERE folder IN (SELECT id FROM folders WHERE root=? AND path<>root)");
            while (old.next()) {
                const auto root = old.text(0);
                const auto now = wanted.find(root);
                if (now == wanted.end()) {
                    gone.push_back(root);
                    continue;
                }
                if (old.number(2) && !now->second->recursive) {
                    deeper.with(root).run();
                    less = true;
                }
                if (old.text(1) != now->second->extensions) {
                    std::vector<std::int64_t> ids;
                    narrow.with(root);
                    while (narrow.next())
                        if (!sharedType(now->second->extensions, fs::u8path(narrow.text(1))))
                            ids.push_back(narrow.number(0));
                    for (const auto id : ids)
                        remove.with(id).run();
                    less = less || !ids.empty();
                }
            }
        }
        for (const auto &root : gone) {
            Statement(connection.db, "DELETE FROM files WHERE folder IN (SELECT id FROM folders WHERE root=?)").with(root).run();
            Statement(connection.db, "DELETE FROM folders WHERE root=?").with(root).run();
        }
        connection.run("DELETE FROM rules");
        Statement keep(connection.db, "INSERT INTO rules VALUES (?,?,?)");
        for (const auto &[root, rule] : wanted)
            keep.with(root).with(rule->extensions).with(std::int64_t{rule->recursive}).run();
        change.finish();
        return less || !gone.empty();
    }

    bool compare(Connection &connection, const std::vector<SharedFolderRule> &rules, Progress &progress, unsigned &skipped)
    {
        Statement folderId(connection.db, "SELECT id, root FROM folders WHERE path=?");
        Statement newFolder(connection.db, "INSERT INTO folders (path, root) VALUES (?,?)");
        Statement moveFolder(connection.db, "UPDATE folders SET root=? WHERE id=?");
        Statement known(connection.db, "SELECT name, id, size, modified, wire FROM files WHERE folder=?");
        Statement add(connection.db, "INSERT INTO files (folder, name, wire, size, modified) VALUES (?,?,?,?,?)");
        Statement change(connection.db, "UPDATE files SET wire=?, size=?, modified=?, hash=NULL, bitrate=0, frequency=0, seconds=0 WHERE id=?");
        Statement remove(connection.db, "DELETE FROM files WHERE id=?");

        std::set<std::int64_t> seen;
        struct Old { std::int64_t id, size, modified; std::string wire; };
        std::unordered_map<std::string, Old> before;
        Change changes(connection);
        auto written = Clock::now();
        const bool complete = walkSharedFolders(rules, [&](FoundFolder &found) {
            skipped += found.skipped;
            if (progress.cancel)
                return false;
            if (found.path.empty())
                return true;
            const auto path = found.path.u8string(), root = found.root.u8string();
            std::int64_t id = 0;
            std::string oldRoot;
            folderId.with(path);
            if (folderId.next()) {
                id = folderId.number(0);
                oldRoot = folderId.text(1);
                folderId.reset();
            }
            if (!id) {
                if (found.files.empty())
                    return true;
                newFolder.with(path).with(root).run();
                id = sqlite3_last_insert_rowid(connection.db);
            } else if (oldRoot != root) {
                moveFolder.with(root).with(id).run();
            }
            seen.insert(id);
            before.clear();
            known.with(id);
            while (known.next())
                before.emplace(known.text(0), Old{known.number(1), known.number(2), known.number(3), known.text(4)});
            for (const auto &file : found.files) {
                const auto name = file.path.filename().u8string();
                const auto size = static_cast<std::int64_t>(file.size), modified = ticks(file.modified);
                const auto old = before.find(name);
                if (old == before.end()) {
                    add.with(id).with(name).with(file.wireName).with(size).with(modified).run();
                } else {
                    if (old->second.size != size || old->second.modified != modified || old->second.wire != file.wireName)
                        change.with(file.wireName).with(size).with(modified).with(old->second.id).run();
                    before.erase(old);
                }
            }
            for (const auto &[name, old] : before)
                remove.with(old.id).run();
            progress.found += found.files.size();
            if (Clock::now() - written > 2s) { // What is done so far survives if the program ends.
                changes.next();
                written = Clock::now();
            }
            return true;
        });
        if (complete) {
            std::vector<std::int64_t> gone;
            Statement all(connection.db, "SELECT id FROM folders");
            while (all.next())
                if (!seen.count(all.number(0)))
                    gone.push_back(all.number(0));
            Statement files(connection.db, "DELETE FROM files WHERE folder=?"), folder(connection.db, "DELETE FROM folders WHERE id=?");
            for (const auto id : gone) {
                files.with(id).run();
                folder.with(id).run();
            }
            // Another try for the ones that could not be read last time.
            connection.run("UPDATE files SET hash=NULL WHERE length(hash)=0 AND size BETWEEN 1 AND 4294967293");
        }
        changes.finish();
        return complete;
    }

    struct Work { std::int64_t id; SharedFile file; std::string hash; };

    static void read(Work &work, const std::atomic<bool> &cancel)
    {
        try {
            auto &file = work.file;
            file.media = readMediaInfo(file.path);
            if (file.size && file.size <= wpnSizeLimit) {
                const auto hash = wpnLegacyHash(file.path, file.size, [&] { return cancel.load(); });
                if (sharedFileUnchanged(file) && validWpnLegacyIdentity(hash, file.size, true))
                    work.hash = fromHex(hash);
            }
        } catch (const std::exception &) {
            // It changed or cannot be read. Nobody is told about it.
        }
    }
};

ShareIndex::ShareIndex(const fs::path &profile) : impl(std::make_unique<Impl>())
{
    static_assert(SQLITE_VERSION_NUMBER >= 3024000);
    impl->file = profile / "shares.sqlite3";
    if (fs::is_symlink(fs::symlink_status(impl->file)))
        throw std::runtime_error("The database of shared files is a symbolic link.");
    try {
        prepare(impl->file);
    } catch (const std::exception &) {
        // Damaged. Everything in it comes from the shared folders.
        std::error_code ignored;
        for (const char *end : {"", "-wal", "-shm"})
            fs::remove(fs::path(impl->file).concat(end), ignored);
        prepare(impl->file);
    }
    impl->window.connection = std::make_unique<Connection>(impl->file);
    impl->network.connection = std::make_unique<Connection>(impl->file);
}

ShareIndex::~ShareIndex() = default;

bool ShareIndex::scan(const std::vector<SharedFolderRule> &rules, Progress &progress, const std::function<void()> &changed)
{
    std::lock_guard one(impl->scanning);
    const auto tell = [&] {
        if (changed)
            changed();
    };
    Connection connection(impl->file);
    connection.run("PRAGMA synchronous=NORMAL; PRAGMA cache_size=-16000; PRAGMA temp_store=MEMORY");
    impl->withdraw(connection, rules);
    impl->refresh(connection, totals().skipped, true);
    tell();

    unsigned skipped = 0;
    const bool complete = impl->compare(connection, rules, progress, skipped);
    impl->refresh(connection, skipped, complete);
    if (!complete)
        return false;
    progress.toRead = totals().unread;
    progress.listed = true;
    tell();

    // A few at once. More would only make a hard disk seek more.
    const auto threads = std::clamp(std::thread::hardware_concurrency() / 2, 1u, 4u);
    auto told = Clock::now();
    Clock::duration pause = 2s; // Until the others learn about more files.
    bool any = false;
    Statement unread(connection.db, "SELECT d.root, d.path, f.name, f.wire, f.size, f.modified, 0, 0, 0, NULL, f.id "
                                    "FROM files f JOIN folders d ON d.id=f.folder WHERE f.hash IS NULL AND f.id>? ORDER BY f.id LIMIT 256");
    Statement done(connection.db, "UPDATE files SET hash=?, bitrate=?, frequency=?, seconds=? WHERE id=? AND size=? AND modified=?");
    std::int64_t last = 0;
    while (!progress.cancel) {
        std::vector<Impl::Work> work;
        unread.with(last);
        while (unread.next())
            work.push_back({unread.number(10), fileFrom(unread), {}});
        if (work.empty())
            break;
        last = work.back().id;
        std::atomic<std::size_t> next{0};
        std::vector<std::thread> pool;
        const auto run = [&] {
            for (auto i = next++; i < work.size() && !progress.cancel; i = next++) {
                Impl::read(work[i], progress.cancel);
                ++progress.read;
            }
        };
        for (unsigned i = 1; i < threads; ++i)
            pool.emplace_back(run);
        run();
        for (auto &thread : pool)
            thread.join();
        if (progress.cancel) // Some were not read.
            break;
        Change change(connection);
        for (const auto &item : work) {
            const auto &media = item.file.media;
            done.bytes(item.hash).with(std::int64_t{media.bitrate}).with(std::int64_t{media.frequency}).with(std::int64_t{media.seconds})
                .with(item.id).with(static_cast<std::int64_t>(item.file.size)).with(ticks(item.file.modified)).run();
        }
        change.finish();
        any = true;
        if (const auto now = Clock::now(); now - told > pause) {
            impl->refresh(connection, skipped, true);
            tell();
            told = Clock::now();
            pause = std::max<Clock::duration>(10s, 20 * (told - now)); // Mostly reading.
        }
    }
    if (any)
        impl->refresh(connection, skipped, true);
    tell();
    return !progress.cancel;
}

ShareTotals ShareIndex::totals() const
{
    std::lock_guard lock(impl->mutex);
    return impl->totals;
}

std::vector<ShareFolder> ShareIndex::folders() const
{
    std::lock_guard lock(impl->mutex);
    return impl->folders;
}

std::vector<SharedFile> ShareIndex::page(const std::string &folder, Order order, bool ascending, std::size_t offset, std::size_t limit) const
{
    static constexpr const char *columns[] = {"f.name COLLATE NOCASE", "f.size", "f.bitrate", "f.frequency", "f.seconds"};
    std::lock_guard lock(impl->window.mutex);
    Statement rows(impl->window.connection->db, (fileColumns + std::string("WHERE d.path=? ORDER BY ") + columns[static_cast<int>(order)] +
                   (ascending ? "" : " DESC") + ", f.name LIMIT ? OFFSET ?").c_str());
    rows.with(folder).with(static_cast<std::int64_t>(limit)).with(static_cast<std::int64_t>(offset));
    std::vector<SharedFile> result;
    while (rows.next())
        result.push_back(fileFrom(rows));
    return result;
}

std::optional<SharedFile> ShareIndex::find(const std::string &wireName) const
{
    std::lock_guard lock(impl->window.mutex);
    Statement row(impl->window.connection->db, (fileColumns + std::string("WHERE f.wire=? LIMIT 1")).c_str());
    row.with(wireName);
    if (!row.next())
        return {};
    return fileFrom(row);
}

std::vector<WpnShareRecord> ShareIndex::winmxRecords(std::size_t limit) const
{
    Connection connection(impl->file);
    Statement rows(connection.db, "SELECT wire, size, hash, bitrate, frequency, seconds FROM files WHERE " WINMX_FILES " ORDER BY id LIMIT ?");
    rows.with(static_cast<std::int64_t>(limit));
    std::vector<WpnShareRecord> result;
    while (rows.next())
        result.push_back({rows.text(0), toHex(rows.text(2)), static_cast<std::uint32_t>(rows.number(1)),
                          {static_cast<std::uint32_t>(rows.number(3)), static_cast<std::uint32_t>(rows.number(4)), static_cast<std::uint32_t>(rows.number(5))}});
    return result;
}

std::vector<SharedFile> ShareIndex::openNapFiles(std::size_t limit, std::uint64_t largest) const
{
    Connection connection(impl->file);
    Statement rows(connection.db, (fileColumns + std::string("WHERE f.hash IS NOT NULL AND f.size BETWEEN 1 AND ? ORDER BY f.id LIMIT ?")).c_str());
    rows.with(static_cast<std::int64_t>(std::min<std::uint64_t>(largest, std::numeric_limits<std::int64_t>::max()))).with(static_cast<std::int64_t>(limit));
    std::vector<SharedFile> result;
    while (rows.next())
        result.push_back(fileFrom(rows));
    return result;
}

std::vector<wpn::IndexedFile> ShareIndex::search(const wpn::Query &query, std::size_t limit) const
{
    std::vector<wpn::IndexedFile> result;
    if (!query.useful() || !limit)
        return result;
    std::shared_ptr<const Words> words;
    {
        std::lock_guard lock(impl->mutex);
        words = impl->words;
    }
    std::lock_guard lock(impl->network.mutex);
    auto *db = impl->network.connection->db;
    if (const auto &hash = query.digest(); !hash.empty()) {
        Statement rows(db, "SELECT wire, size, hash, bitrate, frequency, seconds FROM files WHERE " WINMX_FILES " AND hash BETWEEN ? AND ? LIMIT ?");
        rows.bytes(hash + std::string(4, '\0')).bytes(hash + std::string(4, '\xff')).with(static_cast<std::int64_t>(limit));
        while (rows.next())
            result.push_back(indexedFrom(rows));
        return result;
    }
    if (!words)
        return result;
    Statement row(db, "SELECT wire, size, hash, bitrate, frequency, seconds FROM files WHERE id=? AND " WINMX_FILES);
    std::size_t looked = 0;
    for (const auto id : words->candidates(query)) {
        if (++looked > 20000) // Common words with a rare file type. Others are waiting.
            break;
        row.with(std::int64_t{id});
        if (!row.next())
            continue; // Removed since.
        auto file = indexedFrom(row);
        row.reset();
        if (query.matches(file)) {
            result.push_back(std::move(file));
            if (result.size() == limit)
                break;
        }
    }
    return result;
}

void ShareIndex::list(std::size_t limit, const std::function<void(const wpn::IndexedFile &)> &each) const
{
    Connection connection(impl->file);
    Statement rows(connection.db, "SELECT wire, size, hash, bitrate, frequency, seconds FROM files WHERE " WINMX_FILES " ORDER BY id LIMIT ?");
    rows.with(static_cast<std::int64_t>(limit));
    while (rows.next())
        each(indexedFrom(rows));
}

std::size_t ShareIndex::memory() const
{
    std::lock_guard lock(impl->mutex);
    return impl->words ? impl->words->bytes : 0;
}

} // namespace ironmx
