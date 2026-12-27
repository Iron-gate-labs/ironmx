#include "ironmx/settings.h"
#include "directory.h"
#include "ironmx/protocol_adapter.h"
#include "ironmx/wpn_identity.h"
#include "ironmx/wpn_secondary.h"

#include <sqlite3.h>

#include <algorithm>
#include <charconv>
#include <fstream>
#include <iomanip>
#include <limits>
#include <stdexcept>
#include <sstream>
#include <set>
#include <tuple>

namespace ironmx {
namespace {

using Statement = std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)>;

void check(int result, sqlite3 *db)
{
    if (result != SQLITE_OK)
        throw std::runtime_error(db ? sqlite3_errmsg(db) : sqlite3_errstr(result));
}

Statement prepare(sqlite3 *db, const char *sql)
{
    sqlite3_stmt *statement = nullptr;
    check(sqlite3_prepare_v2(db, sql, -1, &statement, nullptr), db);
    return Statement(statement, sqlite3_finalize);
}

std::string column(sqlite3_stmt *statement, int index)
{
    const auto *value = sqlite3_column_text(statement, index);
    return value ? reinterpret_cast<const char *>(value) : "";
}

void bindValue(sqlite3_stmt *s, int index, const std::string &value)
{
    check(sqlite3_bind_text(s, index, value.data(), static_cast<int>(value.size()), SQLITE_TRANSIENT),
          sqlite3_db_handle(s));
}

void bindValue(sqlite3_stmt *s, int index, std::int64_t value)
{
    check(sqlite3_bind_int64(s, index, value), sqlite3_db_handle(s));
}

bool next(sqlite3_stmt *s)
{
    const auto result = sqlite3_step(s);
    if (result == SQLITE_ROW)
        return true;
    if (result != SQLITE_DONE)
        check(result, sqlite3_db_handle(s));
    return false;
}

void sql(sqlite3 *db, const char *text)
{
    check(sqlite3_exec(db, text, nullptr, nullptr, nullptr), db);
}

} // namespace

struct Settings::Database {
    sqlite3 *handle = nullptr;

    ~Database() { sqlite3_close(handle); }
};

const char *appearanceId(Appearance appearance)
{
    switch (appearance) {
    case Appearance::System: return "system";
    case Appearance::Classic: return "classic";
    case Appearance::Dark: return "dark";
    case Appearance::Custom: return "custom";
    }
    return "system";
}

bool parseAppearance(const std::string &id, Appearance &appearance)
{
    for (auto option : {Appearance::System, Appearance::Classic, Appearance::Dark, Appearance::Custom}) {
        if (id == appearanceId(option)) {
            appearance = option;
            return true;
        }
    }
    return false;
}

Settings::Settings(const std::filesystem::path &path)
    : database(std::make_unique<Database>()), directory(path)
{
    // Set permissions only on profiles created by IronMX, never on an
    // existing directory supplied by a headless caller.
    if (std::filesystem::create_directories(directory)) {
#ifndef _WIN32
        std::filesystem::permissions(directory, std::filesystem::perms::owner_all);
#endif
    }

    const auto file = directory / "state.sqlite3";
    if (std::filesystem::is_symlink(file))
        throw std::runtime_error("The settings database path is a symbolic link.");

    auto &db = database->handle;
    const auto result = sqlite3_open_v2(file.u8string().c_str(), &db,
                                       SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr);
    check(result, db);
    check(sqlite3_busy_timeout(db, 3000), db);
    check(sqlite3_exec(db, "CREATE TABLE IF NOT EXISTS preferences "
                          "(key TEXT PRIMARY KEY NOT NULL, value TEXT NOT NULL)",
                       nullptr, nullptr, nullptr), db);
    sql(db, "PRAGMA foreign_keys=ON;"
            "CREATE TABLE IF NOT EXISTS servers ("
            "id INTEGER PRIMARY KEY, host TEXT NOT NULL, port INTEGER NOT NULL,"
            "network TEXT NOT NULL, username TEXT COLLATE NOCASE NOT NULL,"
            "cleartext INTEGER NOT NULL, auto_connect INTEGER NOT NULL, retries INTEGER NOT NULL,"
            "wsx_type TEXT NOT NULL, wsx_extra TEXT NOT NULL, UNIQUE(host,port,username));"
            "CREATE TABLE IF NOT EXISTS shared_folders (path TEXT PRIMARY KEY NOT NULL);"
            "CREATE TABLE IF NOT EXISTS shared_folder_rules (path TEXT PRIMARY KEY "
            "REFERENCES shared_folders(path) ON DELETE CASCADE, extensions TEXT NOT NULL, recursive INTEGER NOT NULL);"
            "CREATE TABLE IF NOT EXISTS watches (server INTEGER NOT NULL REFERENCES servers(id),"
            "nickname TEXT COLLATE NOCASE NOT NULL, PRIMARY KEY(server,nickname));"
            "CREATE TABLE IF NOT EXISTS transfer_groups (id INTEGER PRIMARY KEY,"
            "destination TEXT NOT NULL UNIQUE, size INTEGER NOT NULL, sha256 TEXT NOT NULL);"
            "CREATE TABLE IF NOT EXISTS transfer_sources (id INTEGER PRIMARY KEY,"
            "group_id INTEGER NOT NULL REFERENCES transfer_groups(id), protocol TEXT NOT NULL,"
            "server INTEGER NOT NULL REFERENCES servers(id), peer TEXT NOT NULL, path TEXT NOT NULL,"
            "legacy_hash TEXT NOT NULL, offset INTEGER NOT NULL DEFAULT 0, end_byte INTEGER,"
            "state INTEGER NOT NULL DEFAULT 0);"
            "CREATE TABLE IF NOT EXISTS wpn_queue_order (group_id INTEGER PRIMARY KEY REFERENCES transfer_groups(id), priority INTEGER NOT NULL);"
            "CREATE TABLE IF NOT EXISTS wpn_push_groups (group_id INTEGER PRIMARY KEY REFERENCES transfer_groups(id));"
            "CREATE TABLE IF NOT EXISTS wpn_legacy_groups ("
            "group_id INTEGER PRIMARY KEY REFERENCES transfer_groups(id), hash TEXT NOT NULL);"
            "CREATE TABLE IF NOT EXISTS completed_ranges ("
            "group_id INTEGER NOT NULL REFERENCES transfer_groups(id),"
            "begin_byte INTEGER NOT NULL, end_byte INTEGER NOT NULL, PRIMARY KEY(group_id,begin_byte));"
            "CREATE TABLE IF NOT EXISTS room_favourites (host TEXT NOT NULL, port INTEGER NOT NULL,"
            "room TEXT NOT NULL, generation INTEGER NOT NULL, PRIMARY KEY(host,port,room,generation));"
            "CREATE TABLE IF NOT EXISTS nap_room_favourites (server INTEGER NOT NULL REFERENCES servers(id),"
            "room TEXT COLLATE NOCASE NOT NULL, PRIMARY KEY(server,room));"
            "CREATE TABLE IF NOT EXISTS chat_ignores (scope TEXT NOT NULL, nick TEXT COLLATE NOCASE NOT NULL,"
            "PRIMARY KEY(scope,nick));"
            "CREATE TABLE IF NOT EXISTS chat_history (id INTEGER PRIMARY KEY, scope TEXT NOT NULL,"
            "conversation TEXT NOT NULL, line TEXT NOT NULL);"
            "CREATE INDEX IF NOT EXISTS chat_scope ON chat_history(scope,conversation,id);");
}

Settings::~Settings() = default;

Preferences Settings::load() const
{
    auto *db = database->handle;
    auto query = prepare(db, "SELECT key, value FROM preferences");
    Preferences preferences;

    int result;
    while ((result = sqlite3_step(query.get())) == SQLITE_ROW) {
        const std::string key(reinterpret_cast<const char *>(sqlite3_column_text(query.get(), 0)));
        const std::string value(reinterpret_cast<const char *>(sqlite3_column_text(query.get(), 1)));
        if (key == "appearance")
            parseAppearance(value, preferences.appearance);
        else if (key == "fixtures")
            preferences.showFixtures = value == "on";
        else if (key == "chat_history")
            preferences.chatHistory = value == "on";
    }
    if (result != SQLITE_DONE)
        check(result, db);
    return preferences;
}

void Settings::set(const char *key, const char *value)
{
    auto *db = database->handle;
    auto query = prepare(db, "INSERT INTO preferences (key, value) VALUES (?, ?) "
                             "ON CONFLICT(key) DO UPDATE SET value=excluded.value");
    check(sqlite3_bind_text(query.get(), 1, key, -1, SQLITE_TRANSIENT), db);
    check(sqlite3_bind_text(query.get(), 2, value, -1, SQLITE_TRANSIENT), db);
    const auto result = sqlite3_step(query.get());
    if (result != SQLITE_DONE)
        check(result, db);
}

WpnProfilePreferences Settings::wpnProfile() const
{
    auto q = prepare(database->handle, "SELECT value FROM preferences WHERE key='wpn_profile'");
    WpnProfilePreferences profile;
    if (next(q.get())) {
        std::istringstream saved(column(q.get(), 0));
        if (!(saved >> std::quoted(profile.host) >> std::quoted(profile.nickname) >>
              profile.port >> profile.dataPort >> profile.lineType >> profile.retry) ||
            !profile.port || profile.lineType > 10)
            return {};
        saved >> std::quoted(profile.caches);
        if (!(saved >> profile.forward >> profile.forwardUdp >> profile.udpPort) || profile.udpPort < 1024) {
            profile.forward = profile.forwardUdp = false; // Saved before 0.13.0-alpha.2.
            profile.udpPort = 6257;
        }
    }
    return profile;
}

PrimaryPreferences Settings::primary() const
{
    PrimaryPreferences value;
    auto q = prepare(database->handle, "SELECT value FROM preferences WHERE key='wpn_primary'");
    if (next(q.get())) {
        std::istringstream saved(column(q.get(), 0));
        PrimaryPreferences read;
        auto &l = read.limits;
        if (saved >> read.wanted >> l.links >> l.secondaries >> l.kibPerSecond >> l.searches >> l.memoryMiB >> l.pending >> l.timeout)
            value = {read.wanted, l.checked(), {}};
        // Before 0.14.0-alpha.6 the public network allowed 4 links whatever was chosen, and 8 was the
        // number to begin with. Neither was a choice, so the new number to begin with takes its place.
        if (int version = 0; !(saved >> version) && (l.links == 4 || l.links == 8))
            value.limits.links = PrimaryLimits{}.links;
    }
    auto guests = prepare(database->handle, "SELECT value FROM preferences WHERE key='wpn_guests'");
    if (next(guests.get())) {
        const auto saved = column(guests.get(), 0); // "1" or "0", then one guest in each line.
        value.guests.only = saved.substr(0, 1) == "1";
        try {
            value.guests.allowed = PrimaryGuests::read(saved.substr(std::min<std::size_t>(saved.size(), 2)));
        } catch (const std::exception &) {
            value.guests = {true, {}}; // Better nobody than everybody.
        }
    }
    return value;
}

void Settings::setPrimary(const PrimaryPreferences &value)
{
    const auto l = value.limits.checked();
    std::ostringstream saved;
    saved << value.wanted << ' ' << l.links << ' ' << l.secondaries << ' ' << l.kibPerSecond << ' ' << l.searches << ' '
          << l.memoryMiB << ' ' << l.pending << ' ' << l.timeout << " 2";
    set("wpn_primary", saved.str().c_str());
    std::string guests = value.guests.only ? "1\n" : "0\n";
    for (const auto &entry : value.guests.allowed)
        guests += entry + '\n';
    set("wpn_guests", guests.c_str());
}

WpnBlocklist Settings::wpnBlocklist() const
{
    auto query = prepare(database->handle, "SELECT value FROM preferences WHERE key='wpn_blocklist'");
    if (!next(query.get()))
        return {};
    std::istringstream saved(column(query.get(), 0));
    return WpnBlocklist::read(saved);
}

void Settings::saveCommunitySnapshot(const WpnBlocklist &remote)
{
    if (!remote.size())
        throw std::invalid_argument("Empty WinMX community snapshot");
    std::ostringstream data;
    remote.write(data);
    auto q = prepare(database->handle, "INSERT OR REPLACE INTO preferences(key,value) VALUES "
        "('wpn_community_snapshot',?),('wpn_community_date',datetime('now'))");
    bindValue(q.get(), 1, data.str());
    next(q.get());
}

std::string Settings::communitySnapshotDate() const
{
    auto q = prepare(database->handle, "SELECT value FROM preferences WHERE key='wpn_community_date'");
    return next(q.get()) ? column(q.get(), 0) : std::string{};
}

void Settings::setWpnBlocklist(const WpnBlocklist &list)
{
    std::ostringstream data;
    list.write(data);
    set("wpn_blocklist", data.str().c_str());
}

void Settings::setWpnProfile(const WpnProfilePreferences &profile)
{
    std::ostringstream saved;
    saved << std::quoted(profile.host) << ' ' << std::quoted(profile.nickname) << ' ' << profile.port << ' '
          << profile.dataPort << ' ' << profile.lineType << ' ' << profile.retry << ' ' << std::quoted(profile.caches) << ' '
          << profile.forward << ' ' << profile.forwardUdp << ' ' << profile.udpPort;
    set("wpn_profile", saved.str().c_str());
}

void Settings::setAppearance(Appearance appearance)
{
    set("appearance", appearanceId(appearance));
}

void Settings::setFixtures(bool enabled)
{
    set("fixtures", enabled ? "on" : "off");
}

void Settings::setChatHistory(bool enabled) { set("chat_history", enabled ? "on" : "off"); }

TransferLimits Settings::transferLimits() const
{
    auto query = prepare(database->handle, "SELECT value FROM preferences WHERE key='transfer_limits'");
    TransferLimits result;
    if (next(query.get())) {
        const auto value = column(query.get(), 0);
        const auto divider = value.find(':');
        if (divider != std::string::npos) {
            unsigned rate = 0, slots = 0;
            const auto first = value.data();
            const auto second = first + divider + 1;
            const auto end = first + value.size();
            const auto parsedRate = std::from_chars(first, second - 1, rate);
            const auto parsedSlots = std::from_chars(second, end, slots);
            if (parsedRate.ec == std::errc{} && parsedRate.ptr == second - 1 &&
                parsedSlots.ec == std::errc{} && parsedSlots.ptr == end &&
                rate <= 1024u * 1024 && slots >= 1 && slots <= 8)
                result = {rate, slots};
        }
    }
    return result;
}

void Settings::setTransferLimits(TransferLimits limits)
{
    if (limits.kibPerSecond > 1024u * 1024 || limits.queuedPerUser < 1 || limits.queuedPerUser > 8)
        throw std::invalid_argument("Invalid transfer limits");
    const auto value = std::to_string(limits.kibPerSecond) + ":" + std::to_string(limits.queuedPerUser);
    set("transfer_limits", value.c_str());
}

TransferPreferences Settings::transferPreferences() const
{
    const auto old = transferLimits();
    TransferPreferences result;
    result.downKiB = result.upKiB = old.kibPerSecond;
    result.perUser = old.queuedPerUser;
    const auto read = [this](const char *key, unsigned &value, unsigned low, unsigned high) {
        const auto text = desktopLayout(key);
        unsigned parsed = 0;
        const auto end = text.data() + text.size();
        const auto answer = std::from_chars(text.data(), end, parsed);
        if (!text.empty() && answer.ec == std::errc{} && answer.ptr == end && parsed >= low && parsed <= high)
            value = parsed;
    };
    read("transfer-downloads", result.downloads, 1, 32);
    read("transfer-uploads", result.uploads, 0, 32);
    read("transfer-per-user", result.perUser, 1, 32);
    read("transfer-queue", result.queueLimit, 0, 500);
    read("transfer-sources", result.sources, 1, 32);
    read("transfer-down-kib", result.downKiB, 0, 1048576);
    read("transfer-up-kib", result.upKiB, 0, 1048576);
    read("transfer-find-minutes", result.findMinutes, 0, 60);
    read("transfer-enter-queue", result.enterQueue, 0, 1000);
    return result;
}

void Settings::setTransferPreferences(const TransferPreferences &value)
{
    if (!value.downloads || value.downloads > 32 || value.uploads > 32 || !value.perUser || value.perUser > 32 ||
        value.queueLimit > 500 || !value.sources || value.sources > 32 || value.downKiB > 1048576 ||
        value.upKiB > 1048576 || value.findMinutes > 60 || value.enterQueue > 1000)
        throw std::invalid_argument("Invalid transfer preferences");
    atomically([&] {
        for (const auto &[key, number] : {std::pair<const char *, unsigned>{"transfer-downloads", value.downloads},
             {"transfer-uploads", value.uploads}, {"transfer-per-user", value.perUser},
             {"transfer-queue", value.queueLimit}, {"transfer-sources", value.sources},
             {"transfer-down-kib", value.downKiB}, {"transfer-up-kib", value.upKiB},
             {"transfer-find-minutes", value.findMinutes}, {"transfer-enter-queue", value.enterQueue}})
            setDesktopLayout(key, std::to_string(number));
    });
}

void Settings::atomically(const std::function<void()> &changes)
{
    // A savepoint, so that a group of settings can contain another group.
    sql(database->handle, "SAVEPOINT settings_group");
    try {
        changes();
        sql(database->handle, "RELEASE settings_group");
    } catch (...) {
        sqlite3_exec(database->handle, "ROLLBACK TO settings_group; RELEASE settings_group", nullptr, nullptr, nullptr);
        throw;
    }
}

std::vector<std::filesystem::path> Settings::sharedFolders() const
{
    auto query = prepare(database->handle, "SELECT path FROM shared_folders ORDER BY path");
    std::vector<std::filesystem::path> result;
    while (next(query.get()))
        result.push_back(std::filesystem::u8path(column(query.get(), 0)));
    return result;
}

std::vector<SharedFolderRule> Settings::sharedFolderRules() const
{
    auto q = prepare(database->handle, "SELECT f.path,COALESCE(r.extensions,''),COALESCE(r.recursive,1) "
                     "FROM shared_folders f LEFT JOIN shared_folder_rules r ON r.path=f.path ORDER BY f.path");
    std::vector<SharedFolderRule> result;
    while (next(q.get()))
        result.push_back({std::filesystem::u8path(column(q.get(), 0)), column(q.get(), 1),
                          sqlite3_column_int(q.get(), 2) != 0});
    return result;
}

void Settings::setSharedFolderRule(const SharedFolderRule &rule)
{
    auto list = rule.extensions;
    if (list.size() > 512)
        throw std::invalid_argument("Too many file extensions");
    for (auto &c : list)
        if (c == ',' || c == ';')
            c = ' ';
        else if (c >= 'A' && c <= 'Z')
            c += 'a' - 'A';
    std::istringstream tokens(list);
    std::string clean;
    for (std::string extension; tokens >> extension;) {
        if (extension.front() == '.')
            extension.erase(0, 1);
        if (extension.empty() || extension.size() > 16 ||
            extension.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789") != extension.npos)
            throw std::invalid_argument("Use file extensions such as mp3, flac, ogg");
        if (!clean.empty())
            clean += ' ';
        clean += extension;
    }
    auto q = prepare(database->handle, "INSERT INTO shared_folder_rules VALUES (?,?,?) "
                     "ON CONFLICT(path) DO UPDATE SET extensions=excluded.extensions,recursive=excluded.recursive");
    bindValue(q.get(), 1, rule.path.u8string());
    bindValue(q.get(), 2, clean);
    bindValue(q.get(), 3, static_cast<int>(rule.recursive));
    next(q.get());
}

std::string Settings::desktopLayout(std::string_view key) const
{
    auto q = prepare(database->handle, "SELECT value FROM preferences WHERE key=?");
    bindValue(q.get(), 1, "desktop_" + std::string(key));
    return next(q.get()) ? column(q.get(), 0) : std::string{};
}

void Settings::setDesktopLayout(std::string_view key, const std::string &value)
{
    if (key.empty() || key.size() > 24 || value.size() > 16384)
        throw std::invalid_argument("Invalid desktop layout");
    set(("desktop_" + std::string(key)).c_str(), value.c_str());
}

void Settings::setSharedFolder(const std::filesystem::path &folder, bool enabled)
{
    auto path = folder;
    if (enabled) {
        if (!std::filesystem::is_directory(std::filesystem::symlink_status(path)))
            throw std::invalid_argument("Select a real directory");
        path = std::filesystem::canonical(path);
        if (path == path.root_path())
            throw std::invalid_argument("Select a folder below the filesystem root");
    }
    auto query = prepare(database->handle, enabled ? "INSERT OR IGNORE INTO shared_folders VALUES (?)" :
                                                    "DELETE FROM shared_folders WHERE path=?");
    bindValue(query.get(), 1, path.u8string());
    next(query.get());
}

void Settings::saveRoomFavourite(const WinMxRoomEndpoint &room)
{
    auto q = prepare(database->handle, "INSERT OR IGNORE INTO room_favourites VALUES (?,?,?,?)");
    bindValue(q.get(), 1, room.endpoint.host);
    bindValue(q.get(), 2, room.endpoint.port);
    bindValue(q.get(), 3, room.room);
    bindValue(q.get(), 4, room.generation == WinMxChatGeneration::V353 ? 353 : 331);
    next(q.get());
}

void Settings::removeRoomFavourite(const WinMxRoomEndpoint &room)
{
    auto q = prepare(database->handle, "DELETE FROM room_favourites WHERE host=? AND port=? AND room=? AND generation=?");
    bindValue(q.get(), 1, room.endpoint.host);
    bindValue(q.get(), 2, room.endpoint.port);
    bindValue(q.get(), 3, room.room);
    bindValue(q.get(), 4, room.generation == WinMxChatGeneration::V353 ? 353 : 331);
    next(q.get());
}

std::vector<WinMxRoomEndpoint> Settings::roomFavourites() const
{
    auto q = prepare(database->handle, "SELECT host,port,room,generation FROM room_favourites ORDER BY room,host,port,generation");
    std::vector<WinMxRoomEndpoint> result;
    while (next(q.get()))
        result.push_back({{column(q.get(), 0), static_cast<std::uint16_t>(sqlite3_column_int(q.get(), 1))},
                          column(q.get(), 2), sqlite3_column_int(q.get(), 3) == 353 ?
                          WinMxChatGeneration::V353 : WinMxChatGeneration::V331});
    return result;
}

std::vector<std::string> Settings::openNapRoomFavourites(std::int64_t server) const
{
    auto q = prepare(database->handle, "SELECT room FROM nap_room_favourites WHERE server=? ORDER BY room");
    bindValue(q.get(), 1, server);
    std::vector<std::string> result;
    while (next(q.get()))
        result.push_back(column(q.get(), 0));
    return result;
}

void Settings::setOpenNapRoomFavourite(std::int64_t server, const std::string &room, bool enabled)
{
    auto q = prepare(database->handle, enabled ? "INSERT OR IGNORE INTO nap_room_favourites VALUES (?,?)" :
                                               "DELETE FROM nap_room_favourites WHERE server=? AND room=?");
    bindValue(q.get(), 1, server);
    bindValue(q.get(), 2, room);
    next(q.get());
}

bool Settings::chatIgnored(const std::string &scope, const std::string &nickname) const
{
    auto q = prepare(database->handle, "SELECT 1 FROM chat_ignores WHERE scope=? AND nick=?");
    bindValue(q.get(), 1, scope);
    bindValue(q.get(), 2, nickname);
    return next(q.get());
}

std::vector<std::pair<std::string, std::string>> Settings::ignoredChatUsers() const
{
    auto query = prepare(database->handle, "SELECT scope,nick FROM chat_ignores ORDER BY scope,nick");
    std::vector<std::pair<std::string, std::string>> result;
    while (next(query.get()))
        result.emplace_back(column(query.get(), 0), column(query.get(), 1));
    return result;
}

void Settings::setChatIgnored(const std::string &scope, const std::string &nickname, bool enabled)
{
    auto q = prepare(database->handle, enabled ? "INSERT OR IGNORE INTO chat_ignores VALUES (?,?)" :
                                               "DELETE FROM chat_ignores WHERE scope=? AND nick=?");
    bindValue(q.get(), 1, scope);
    bindValue(q.get(), 2, nickname);
    next(q.get());
}

void Settings::saveChatLine(const std::string &scope, const std::string &conversation, const std::string &line)
{
    auto *db = database->handle;
    auto q = prepare(db, "INSERT INTO chat_history(scope,conversation,line) VALUES (?,?,?)");
    bindValue(q.get(), 1, scope);
    bindValue(q.get(), 2, conversation);
    bindValue(q.get(), 3, line);
    next(q.get());
    sql(db, "DELETE FROM chat_history WHERE id <= (SELECT id FROM chat_history ORDER BY id DESC LIMIT 1 OFFSET 2000)");
}

std::vector<std::string> Settings::chatLines(const std::string &scope, const std::string &conversation) const
{
    auto q = prepare(database->handle, "SELECT line FROM chat_history WHERE scope=? AND conversation=? "
                                       "ORDER BY id DESC LIMIT 100");
    bindValue(q.get(), 1, scope);
    bindValue(q.get(), 2, conversation);
    std::vector<std::string> result;
    while (next(q.get()))
        result.push_back(column(q.get(), 0));
    std::reverse(result.begin(), result.end());
    return result;
}

std::vector<ServerProfile> Settings::servers() const
{
    auto q = prepare(database->handle, "SELECT id,host,port,network,username,cleartext,"
                                       "auto_connect,retries,wsx_type,wsx_extra FROM servers WHERE host NOT LIKE 'wpn-data:%' ORDER BY id");
    std::vector<ServerProfile> result;
    while (next(q.get())) {
        ServerProfile p;
        p.id = sqlite3_column_int64(q.get(), 0);
        p.endpoint.host = column(q.get(), 1);
        p.endpoint.port = static_cast<std::uint16_t>(sqlite3_column_int(q.get(), 2));
        p.network = column(q.get(), 3);
        p.username = column(q.get(), 4);
        if (sqlite3_column_int(q.get(), 5))
            p.endpoint.encryption = EncryptionPolicy::AllowUnencrypted;
        p.autoConnect = sqlite3_column_int(q.get(), 6) != 0;
        p.reconnectAttempts = static_cast<unsigned>(sqlite3_column_int(q.get(), 7));
        p.wsxType = column(q.get(), 8);
        p.wsxExtra = column(q.get(), 9);
        result.push_back(std::move(p));
    }
    return result;
}

std::vector<ServerProfile> Settings::openNapDirectory() const
{
    auto query = prepare(database->handle, "SELECT value FROM preferences WHERE key='opennap_directory'");
    std::istringstream input(next(query.get()) ? column(query.get(), 0) : bundledWsx);
    return readWsx(input, true).profiles;
}

void Settings::restoreOpenNapDirectory()
{
    sql(database->handle, "DELETE FROM preferences WHERE key='opennap_directory'");
}

void Settings::recordNapLogin(std::int64_t id)
{
    auto q = prepare(database->handle, "INSERT OR REPLACE INTO preferences(key,value) "
        "VALUES('nap_login_' || ?, datetime('now'))");
    bindValue(q.get(), 1, id);
    next(q.get());
}

std::string Settings::lastNapLogin(std::int64_t id) const
{
    auto q = prepare(database->handle, "SELECT value FROM preferences WHERE key='nap_login_' || ?");
    bindValue(q.get(), 1, id);
    return next(q.get()) ? column(q.get(), 0) : std::string{};
}

std::size_t Settings::replaceOpenNapDirectory(std::istream &input)
{
    auto imported = readWsx(input, true);
    if (imported.profiles.empty() || imported.skipped)
        throw std::invalid_argument("The directory must contain valid WSX endpoints or historical records.");
    auto &profiles = imported.profiles;
    std::set<std::tuple<std::string, std::string, unsigned>> seen;
    profiles.erase(std::remove_if(profiles.begin(), profiles.end(), [&seen](const auto &profile) {
        auto host = profile.endpoint.host;
        for (auto &ch : host)
            if (ch >= 'A' && ch <= 'Z')
                ch += 'a' - 'A';
        if (!host.empty() && host.back() == '.')
            host.pop_back();
        auto key = host.empty() ? profile.network : std::string{};
        for (auto &c : key)
            if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
        return !seen.emplace(std::move(key), std::move(host), profile.endpoint.port).second;
    }), profiles.end());
    std::ostringstream normalized;
    writeWsx(normalized, profiles);
    const auto data = normalized.str();
    if (data.size() > 1024 * 1024)
        throw std::invalid_argument("The normalized directory exceeds the WSX size limit.");
    set("opennap_directory", data.c_str());
    return profiles.size();
}

std::int64_t Settings::saveServer(const ServerProfile &p)
{
    std::string host = p.endpoint.host;
    if (!host.empty() && host.back() == '.')
        host.pop_back();
    if (host.empty() || host.size() > 253 || host.find_first_not_of(
            "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-:") != host.npos ||
        !p.endpoint.port || p.network.empty() || p.network.size() > 256 ||
        p.network.find_first_of("\r\n\0", 0, 3) != p.network.npos ||
        p.username.size() > 64 || p.reconnectAttempts > 3)
        throw std::invalid_argument("Invalid server profile");
    for (auto &c : host)
        if (c >= 'A' && c <= 'Z')
            c += 'a' - 'A';
    auto *db = database->handle;
    auto q = prepare(db, "INSERT INTO servers (id,host,port,network,username,cleartext,auto_connect,"
                         "retries,wsx_type,wsx_extra) VALUES (NULLIF(?,0),?,?,?,?,?,?,?,?,?) "
                         "ON CONFLICT(id) DO UPDATE SET host=excluded.host,port=excluded.port,"
                         "network=excluded.network,username=excluded.username,cleartext=excluded.cleartext,"
                         "auto_connect=excluded.auto_connect,retries=excluded.retries,"
                         "wsx_type=excluded.wsx_type,wsx_extra=excluded.wsx_extra "
                         "ON CONFLICT(host,port,username) DO NOTHING");
    auto *s = q.get();
    bindValue(s, 1, p.id);
    bindValue(s, 2, host);
    bindValue(s, 3, p.endpoint.port);
    bindValue(s, 4, p.network);
    bindValue(s, 5, p.username);
    bindValue(s, 6, p.endpoint.encryption == EncryptionPolicy::AllowUnencrypted);
    bindValue(s, 7, p.autoConnect);
    bindValue(s, 8, p.reconnectAttempts);
    bindValue(s, 9, p.wsxType);
    bindValue(s, 10, p.wsxExtra);
    const auto result = sqlite3_step(s);
    if (result == SQLITE_CONSTRAINT && sqlite3_extended_errcode(db) == SQLITE_CONSTRAINT_UNIQUE)
        return 0;
    if (result != SQLITE_DONE)
        check(result, db);
    return sqlite3_changes(db) == 0 ? 0 : (p.id ? p.id : sqlite3_last_insert_rowid(db));
}

bool Settings::removeServer(std::int64_t id)
{
    bool removed = false;
    atomically([&] {
        auto used = prepare(database->handle, "SELECT 1 FROM transfer_sources WHERE server=? LIMIT 1");
        bindValue(used.get(), 1, id);
        if (next(used.get()))
            return; // A transfer still needs this server.
        for (const char *statement : {"DELETE FROM watches WHERE server=?", "DELETE FROM nap_room_favourites WHERE server=?",
                                      "DELETE FROM servers WHERE id=?"}) {
            auto q = prepare(database->handle, statement);
            bindValue(q.get(), 1, id);
            next(q.get());
        }
        removed = true;
    });
    return removed;
}

void Settings::saveWatch(std::int64_t serverId, const std::string &nickname, bool enabled)
{
    auto q = prepare(database->handle, enabled ? "INSERT OR IGNORE INTO watches VALUES (?,?)" :
                                               "DELETE FROM watches WHERE server=? AND nickname=?");
    bindValue(q.get(), 1, serverId);
    bindValue(q.get(), 2, nickname);
    next(q.get());
}

std::vector<std::string> Settings::watches(std::int64_t serverId) const
{
    auto q = prepare(database->handle, "SELECT nickname FROM watches WHERE server=? ORDER BY nickname");
    bindValue(q.get(), 1, serverId);
    std::vector<std::string> result;
    while (next(q.get()))
        result.push_back(column(q.get(), 0));
    return result;
}

std::int64_t Settings::queueTransfer(const TransferGroup &group, const FileIdentity &source)
{
    if (group.destination.empty() || source.remotePath.empty() || source.peer.empty() ||
        group.size > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()))
        throw std::invalid_argument("Invalid transfer");
    if (group.wpnPushOnly && source.protocol != "wpn")
        throw std::invalid_argument("Push-only transfer groups are WPN-specific");
    if (!group.approvedLegacyWpnHash.empty() && (source.protocol != "wpn" ||
        !group.integritySha256.empty() || !validWpnLegacyIdentity(group.approvedLegacyWpnHash, group.size) ||
        !validWpnLegacyIdentity(source.legacyHash, group.size) ||
        sqlite3_stricmp(group.approvedLegacyWpnHash.c_str(), source.legacyHash.c_str()) != 0))
        throw std::invalid_argument("Legacy Group Download requires explicit matching WinMX identity and size");
    auto *db = database->handle;
    sql(db, "BEGIN IMMEDIATE");
    try {
        auto g = prepare(db, "INSERT INTO transfer_groups (destination,size,sha256) VALUES (?,?,?)");
        bindValue(g.get(), 1, group.destination);
        bindValue(g.get(), 2, static_cast<std::int64_t>(group.size));
        bindValue(g.get(), 3, group.integritySha256);
        next(g.get());
        const auto id = sqlite3_last_insert_rowid(db);
        auto s = prepare(db, "INSERT INTO transfer_sources "
                             "(group_id,protocol,server,peer,path,legacy_hash) VALUES (?,?,?,?,?,?)");
        bindValue(s.get(), 1, id);
        bindValue(s.get(), 2, source.protocol);
        bindValue(s.get(), 3, source.serverId);
        bindValue(s.get(), 4, source.peer);
        bindValue(s.get(), 5, source.remotePath);
        bindValue(s.get(), 6, source.legacyHash);
        next(s.get());
        if (group.wpnPushOnly) {
            auto push = prepare(db, "INSERT INTO wpn_push_groups VALUES (?)");
            bindValue(push.get(), 1, id);
            next(push.get());
        }
        if (!group.approvedLegacyWpnHash.empty()) {
            auto legacy = prepare(db, "INSERT INTO wpn_legacy_groups VALUES (?,?)");
            bindValue(legacy.get(), 1, id);
            bindValue(legacy.get(), 2, group.approvedLegacyWpnHash);
            next(legacy.get());
        }
        sql(db, "COMMIT");
        return id;
    } catch (...) {
        sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr);
        throw;
    }
}

std::int64_t Settings::saveWpnRoute(Endpoint endpoint, const std::string &localName)
{
    if (endpoint.host == "localhost")
        endpoint.host = "127.0.0.1";
    if ((endpoint.host != "127.0.0.1" && !publicWpnDataRoute(endpoint)) || !endpoint.port ||
        endpoint.encryption != EncryptionPolicy::AllowUnencrypted || localName.empty() ||
        localName.size() > 64 || !std::all_of(localName.begin(), localName.end(),
            [](unsigned char c) { return c > 32 && c < 127 && c != '"'; }))
        throw std::invalid_argument("Invalid WPN data route or local nickname");
    // Store routes under an internal host namespace in the existing profile table.
    // OpenNap and WSX never see these rows.
    auto stored = endpoint;
    stored.host = "wpn-data:" + endpoint.host;
    ServerProfile profile;
    profile.endpoint = stored;
    profile.network = "WPN data peer";
    profile.username = localName;
    if (const auto id = saveServer(profile))
        return id;
    auto q = prepare(database->handle, "SELECT id FROM servers WHERE host=? AND port=? "
                                       "AND username=? AND network='WPN data peer'");
    bindValue(q.get(), 1, stored.host);
    bindValue(q.get(), 2, stored.port);
    bindValue(q.get(), 3, localName);
    if (!next(q.get()))
        throw std::runtime_error("Cannot store this WPN data route");
    return sqlite3_column_int64(q.get(), 0);
}

std::int64_t Settings::pendingWpnRoute()
{
    // A source whose address is negotiated for each connection. Nothing to dial is stored.
    constexpr auto find = "SELECT id FROM servers WHERE host='wpn-data:negotiated' AND network='WPN data peer'";
    for (int attempt = 0; attempt < 2; ++attempt) {
        auto q = prepare(database->handle, find);
        if (next(q.get()))
            return sqlite3_column_int64(q.get(), 0);
        sql(database->handle, "INSERT OR IGNORE INTO servers (host,port,network,username,cleartext,auto_connect,"
                              "retries,wsx_type,wsx_extra) VALUES ('wpn-data:negotiated',1,'WPN data peer','-',1,0,0,'','')");
    }
    throw std::runtime_error("Cannot store this WPN source");
}

std::optional<ServerProfile> Settings::wpnRoute(std::int64_t id) const
{
    auto q = prepare(database->handle, "SELECT port,username,host FROM servers WHERE id=? AND "
                           "host LIKE 'wpn-data:%' AND network='WPN data peer' AND cleartext=1");
    bindValue(q.get(), 1, id);
    if (!next(q.get()))
        return std::nullopt;
    ServerProfile route;
    route.id = id;
    route.endpoint = {column(q.get(), 2).substr(9), static_cast<std::uint16_t>(sqlite3_column_int(q.get(), 0)),
                      EncryptionPolicy::AllowUnencrypted};
    if (route.endpoint.host != "127.0.0.1" && !publicWpnDataRoute(route.endpoint))
        return std::nullopt;
    route.username = column(q.get(), 1);
    return route;
}

bool Settings::renewWpnRoute(std::int64_t sourceId, const FileIdentity &source, std::uint64_t size)
{
    if (source.protocol != "wpn" || !wpnRoute(source.serverId) ||
        !validWpnLegacyIdentity(source.legacyHash, size))
        return false;
    auto *db = database->handle;
    auto q = prepare(db, "UPDATE transfer_sources SET server=? WHERE id=? AND protocol='wpn' "
                         "AND peer=? AND path=? AND legacy_hash=? COLLATE NOCASE "
                         "AND state!=? AND group_id IN (SELECT id FROM transfer_groups WHERE size=?)");
    bindValue(q.get(), 1, source.serverId);
    bindValue(q.get(), 2, sourceId);
    bindValue(q.get(), 3, source.peer);
    bindValue(q.get(), 4, source.remotePath);
    bindValue(q.get(), 5, source.legacyHash);
    bindValue(q.get(), 6, static_cast<int>(TransferState::Complete));
    bindValue(q.get(), 7, static_cast<std::int64_t>(size));
    next(q.get());
    return sqlite3_changes(db) == 1;
}

std::int64_t Settings::addWpnSource(std::int64_t groupId, const FileIdentity &source,
                                     const std::string &sha256, std::uint64_t expectedSize)
{
    const bool strong = sha256.size() == 64 &&
                        sha256.find_first_not_of("0123456789abcdefABCDEF") == sha256.npos;
    const bool legacy = sha256.empty() && validWpnLegacyIdentity(source.legacyHash, expectedSize);
    if (source.protocol != "wpn" || (source.serverId != pendingWpnRoute() && !wpnRoute(source.serverId)) || source.peer.empty() ||
        source.remotePath.empty() || (!strong && !legacy) ||
        expectedSize > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()))
        throw std::invalid_argument("WPN source needs an approved content identity, route and size");
    auto *db = database->handle;
    auto q = prepare(db, "INSERT INTO transfer_sources (group_id,protocol,server,peer,path,legacy_hash) "
        "SELECT id,'wpn',?,?,?,? FROM transfer_groups WHERE id=? AND size=? "
        "AND ((?=1 AND sha256=? COLLATE NOCASE) OR (?=1 AND sha256='' AND EXISTS "
        "(SELECT 1 FROM wpn_legacy_groups l WHERE l.group_id=transfer_groups.id AND l.hash=? COLLATE NOCASE))) "
        "AND NOT EXISTS (SELECT 1 FROM wpn_push_groups p WHERE p.group_id=transfer_groups.id) "
        "AND EXISTS (SELECT 1 FROM transfer_sources s WHERE s.group_id=transfer_groups.id AND s.protocol='wpn') "
        "AND NOT EXISTS (SELECT 1 FROM transfer_sources s WHERE s.group_id=transfer_groups.id "
        "AND (s.protocol!='wpn' OR (s.server=? AND s.peer=? AND s.path=?)))");
    bindValue(q.get(), 1, source.serverId);
    bindValue(q.get(), 2, source.peer);
    bindValue(q.get(), 3, source.remotePath);
    bindValue(q.get(), 4, source.legacyHash);
    bindValue(q.get(), 5, groupId);
    bindValue(q.get(), 6, static_cast<std::int64_t>(expectedSize));
    bindValue(q.get(), 7, static_cast<int>(strong));
    bindValue(q.get(), 8, sha256);
    bindValue(q.get(), 9, static_cast<int>(legacy));
    bindValue(q.get(), 10, source.legacyHash);
    bindValue(q.get(), 11, source.serverId);
    bindValue(q.get(), 12, source.peer);
    bindValue(q.get(), 13, source.remotePath);
    next(q.get());
    return sqlite3_changes(db) ? sqlite3_last_insert_rowid(db) : 0;
}

bool Settings::moveWpnGroup(std::int64_t groupId, int direction)
{
    if (direction != 1 && direction != -1)
        return false;
    auto *db = database->handle;
    sql(db, "BEGIN IMMEDIATE");
    try {
        auto ordered = prepare(db, "SELECT g.id FROM transfer_groups g LEFT JOIN wpn_queue_order o ON o.group_id=g.id "
                                    "WHERE EXISTS (SELECT 1 FROM transfer_sources s WHERE s.group_id=g.id AND s.protocol='wpn') "
                                    "ORDER BY COALESCE(o.priority,g.id),g.id");
        std::vector<std::int64_t> ids;
        while (next(ordered.get()))
            ids.push_back(sqlite3_column_int64(ordered.get(), 0));
        auto found = std::find(ids.begin(), ids.end(), groupId);
        const bool canMove = found != ids.end() && (direction < 0 ? found != ids.begin() : found + 1 != ids.end());
        if (canMove) {
            std::iter_swap(found, found + direction);
            auto write = prepare(db, "INSERT INTO wpn_queue_order VALUES (?,?) "
                                     "ON CONFLICT(group_id) DO UPDATE SET priority=excluded.priority");
            for (std::size_t i = 0; i < ids.size(); ++i) {
                bindValue(write.get(), 1, ids[i]);
                bindValue(write.get(), 2, static_cast<std::int64_t>(i + 1));
                next(write.get());
                sqlite3_reset(write.get());
            }
        }
        sql(db, "COMMIT");
        return canMove;
    } catch (...) {
        sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr);
        throw;
    }
}

static void eraseTransfer(sqlite3 *db, std::int64_t id)
{
    for (const auto *statement : {
        "DELETE FROM completed_ranges WHERE group_id=?",
        "DELETE FROM wpn_queue_order WHERE group_id=?",
        "DELETE FROM wpn_push_groups WHERE group_id=?",
        "DELETE FROM wpn_legacy_groups WHERE group_id=?",
        "DELETE FROM transfer_sources WHERE group_id=?",
        "DELETE FROM transfer_groups WHERE id=?"}) {
        auto erase = prepare(db, statement);
        bindValue(erase.get(), 1, id);
        next(erase.get());
    }
}

void Settings::removeTransfer(std::int64_t id)
{
    auto *db = database->handle;
    sql(db, "BEGIN IMMEDIATE");
    try {
        eraseTransfer(db, id);
        sql(db, "COMMIT");
    } catch (...) {
        sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr);
        throw;
    }
}

std::size_t Settings::clearCompletedTransfers(const std::string &protocol)
{
    if (protocol != "wpn" && protocol != "opennap")
        return 0;
    auto *db = database->handle;
    sql(db, "BEGIN IMMEDIATE");
    try {
        auto ids = prepare(db, "SELECT g.id FROM transfer_groups g WHERE EXISTS "
            "(SELECT 1 FROM transfer_sources s WHERE s.group_id=g.id AND s.protocol=?) "
            "AND NOT EXISTS (SELECT 1 FROM transfer_sources s WHERE s.group_id=g.id AND s.state!=?)");
        bindValue(ids.get(), 1, protocol);
        bindValue(ids.get(), 2, static_cast<int>(TransferState::Complete));
        std::vector<std::int64_t> groups;
        while (next(ids.get()))
            groups.push_back(sqlite3_column_int64(ids.get(), 0));
        for (const auto id : groups)
            eraseTransfer(db, id);
        sql(db, "COMMIT");
        return groups.size();
    } catch (...) {
        sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr);
        throw;
    }
}

bool Settings::removeWpnSource(std::int64_t id)
{
    auto *db = database->handle;
    auto q = prepare(db, "DELETE FROM transfer_sources WHERE id=? AND protocol='wpn' "
        "AND state NOT IN (?,?) AND EXISTS (SELECT 1 FROM transfer_sources other WHERE "
        "other.group_id=transfer_sources.group_id AND other.id!=transfer_sources.id AND other.protocol='wpn')");
    bindValue(q.get(), 1, id);
    bindValue(q.get(), 2, static_cast<int>(TransferState::Connecting));
    bindValue(q.get(), 3, static_cast<int>(TransferState::Receiving));
    next(q.get());
    return sqlite3_changes(db) != 0;
}

void Settings::invalidateWpnRanges(std::int64_t groupId)
{
    auto *db = database->handle;
    sql(db, "BEGIN IMMEDIATE");
    try {
        auto sources = prepare(db, "UPDATE transfer_sources SET state=?,offset=0,end_byte=NULL "
                                   "WHERE group_id=? AND protocol='wpn'");
        bindValue(sources.get(), 1, static_cast<int>(TransferState::Mismatch));
        bindValue(sources.get(), 2, groupId);
        next(sources.get());
        if (!sqlite3_changes(db))
            throw std::invalid_argument("Unknown WPN transfer group");
        auto ranges = prepare(db, "DELETE FROM completed_ranges WHERE group_id=?");
        bindValue(ranges.get(), 1, groupId);
        next(ranges.get());
        sql(db, "COMMIT");
    } catch (...) {
        sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr);
        throw;
    }
}

void Settings::updateWpnSource(std::int64_t groupId, std::int64_t sourceId, TransferState state,
                                ByteRange position, std::optional<ByteRange> received)
{
    const auto max = static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
    if (position.begin > position.end || position.end > max ||
        (received && (received->begin >= received->end || received->end != position.begin)))
        throw std::invalid_argument("Invalid WPN range checkpoint");
    auto *db = database->handle;
    sql(db, "BEGIN IMMEDIATE");
    try {
        auto q = prepare(db, "UPDATE transfer_sources SET state=?,offset=?,end_byte=? "
                 "WHERE id=? AND group_id=? AND protocol='wpn' "
                 "AND ? <= (SELECT size FROM transfer_groups WHERE id=?)");
        bindValue(q.get(), 1, static_cast<int>(state));
        bindValue(q.get(), 2, static_cast<std::int64_t>(position.begin));
        bindValue(q.get(), 3, static_cast<std::int64_t>(position.end));
        bindValue(q.get(), 4, sourceId);
        bindValue(q.get(), 5, groupId);
        bindValue(q.get(), 6, static_cast<std::int64_t>(position.end));
        bindValue(q.get(), 7, groupId);
        next(q.get());
        if (!sqlite3_changes(db))
            throw std::invalid_argument("Unknown WPN source or out-of-range checkpoint");
        if (received) {
            const auto begin = static_cast<std::int64_t>(received->begin);
            const auto end = static_cast<std::int64_t>(received->end);
            auto bounds = prepare(db, "SELECT min(begin_byte),max(end_byte) FROM completed_ranges "
                       "WHERE group_id=? AND end_byte>=? AND begin_byte<=?");
            bindValue(bounds.get(), 1, groupId);
            bindValue(bounds.get(), 2, begin);
            bindValue(bounds.get(), 3, end);
            next(bounds.get());
            const auto lo = sqlite3_column_type(bounds.get(), 0) == SQLITE_NULL ? begin :
                            std::min<std::int64_t>(begin, sqlite3_column_int64(bounds.get(), 0));
            const auto hi = sqlite3_column_type(bounds.get(), 1) == SQLITE_NULL ? end :
                            std::max<std::int64_t>(end, sqlite3_column_int64(bounds.get(), 1));
            bounds.reset();
            auto erase = prepare(db, "DELETE FROM completed_ranges WHERE group_id=? AND end_byte>=? AND begin_byte<=?");
            bindValue(erase.get(), 1, groupId);
            bindValue(erase.get(), 2, begin);
            bindValue(erase.get(), 3, end);
            next(erase.get());
            auto add = prepare(db, "INSERT INTO completed_ranges VALUES (?,?,?)");
            bindValue(add.get(), 1, groupId);
            bindValue(add.get(), 2, lo);
            bindValue(add.get(), 3, hi);
            next(add.get());
        }
        sql(db, "COMMIT");
    } catch (...) {
        sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr);
        throw;
    }
}

std::int64_t Settings::addVerifiedTransferSource(std::int64_t groupId, const FileIdentity &source,
                                                   const std::string &verifiedSha256, std::uint64_t offset,
                                                   std::optional<std::uint64_t> end)
{
    const auto maxSize = static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
    if (verifiedSha256.size() != 64 ||
        verifiedSha256.find_first_not_of("0123456789abcdefABCDEF") != std::string::npos ||
        offset > maxSize || (end && (*end <= offset || *end > maxSize)) ||
        source.remotePath.empty() || source.peer.empty() || source.protocol.empty())
        throw std::invalid_argument("Invalid verified source identity or range");
    auto *db = database->handle;
    auto q = prepare(db, "INSERT INTO transfer_sources "
                         "(group_id,protocol,server,peer,path,legacy_hash,offset,end_byte) "
                         "SELECT id,?,?,?,?,?,?,? FROM transfer_groups "
                         "WHERE id=? AND sha256=? COLLATE NOCASE "
                         "AND ? <= size AND COALESCE(?,size) <= size");
    auto *s = q.get();
    bindValue(s, 1, source.protocol);
    bindValue(s, 2, source.serverId);
    bindValue(s, 3, source.peer);
    bindValue(s, 4, source.remotePath);
    bindValue(s, 5, source.legacyHash);
    bindValue(s, 6, static_cast<std::int64_t>(offset));
    bindValue(s, 8, groupId);
    bindValue(s, 9, verifiedSha256);
    bindValue(s, 10, static_cast<std::int64_t>(offset));
    if (end) {
        bindValue(s, 7, static_cast<std::int64_t>(*end));
        bindValue(s, 11, static_cast<std::int64_t>(*end));
    }
    next(s);
    return sqlite3_changes(db) ? sqlite3_last_insert_rowid(db) : 0;
}

std::vector<TransferEntry> Settings::transferQueue() const
{
    std::vector<TransferEntry> entries;
    auto *db = database->handle;
    auto groups = prepare(db, "SELECT g.id,g.destination,g.size,g.sha256,COALESCE(l.hash,''),p.group_id IS NOT NULL "
                 "FROM transfer_groups g LEFT JOIN wpn_legacy_groups l ON l.group_id=g.id LEFT JOIN wpn_push_groups p ON p.group_id=g.id LEFT JOIN wpn_queue_order o ON o.group_id=g.id "
                 "ORDER BY COALESCE(o.priority,g.id),g.id");
    while (next(groups.get())) {
        TransferEntry entry;
        auto &group = entry.group;
        group.id = sqlite3_column_int64(groups.get(), 0);
        group.destination = column(groups.get(), 1);
        group.size = sqlite3_column_int64(groups.get(), 2);
        group.integritySha256 = column(groups.get(), 3);
        group.approvedLegacyWpnHash = column(groups.get(), 4);
        group.wpnPushOnly = sqlite3_column_int(groups.get(), 5) != 0;
        auto sources = prepare(db, "SELECT id,protocol,server,peer,path,legacy_hash,offset,end_byte,state "
                                   "FROM transfer_sources WHERE group_id=? ORDER BY id");
        bindValue(sources.get(), 1, group.id);
        while (next(sources.get())) {
            auto *s = sources.get();
            TransferSource source;
            source.id = sqlite3_column_int64(s, 0);
            source.groupId = group.id;
            source.identity = {column(s, 1), sqlite3_column_int64(s, 2), column(s, 3),
                               column(s, 4), column(s, 5)};
            source.offset = sqlite3_column_int64(s, 6);
            if (sqlite3_column_type(s, 7) != SQLITE_NULL)
                source.end = sqlite3_column_int64(s, 7);
            source.state = static_cast<TransferState>(sqlite3_column_int(s, 8));
            entry.sources.push_back(std::move(source));
        }
        auto ranges = prepare(db, "SELECT begin_byte,end_byte FROM completed_ranges WHERE group_id=? "
                                  "ORDER BY begin_byte");
        bindValue(ranges.get(), 1, group.id);
        while (next(ranges.get()))
            group.completed.push_back({static_cast<std::uint64_t>(sqlite3_column_int64(ranges.get(), 0)),
                                       static_cast<std::uint64_t>(sqlite3_column_int64(ranges.get(), 1))});
        entries.push_back(std::move(entry));
    }
    return entries;
}

void Settings::checkpointTransfer(std::int64_t groupId, std::int64_t sourceId, TransferState state,
                                  std::uint64_t completedPrefix)
{
    if (completedPrefix > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()))
        throw std::invalid_argument("Invalid transfer checkpoint");
    auto *db = database->handle;
    sql(db, "BEGIN IMMEDIATE");
    try {
        auto q = prepare(db, "UPDATE transfer_sources SET state=?,offset=? WHERE id=? AND group_id=? "
                             "AND ? BETWEEN 0 AND (SELECT size FROM transfer_groups WHERE id=?)");
        bindValue(q.get(), 1, static_cast<int>(state));
        bindValue(q.get(), 2, static_cast<std::int64_t>(completedPrefix));
        bindValue(q.get(), 3, sourceId);
        bindValue(q.get(), 4, groupId);
        bindValue(q.get(), 5, static_cast<std::int64_t>(completedPrefix));
        bindValue(q.get(), 6, groupId);
        next(q.get());
        if (!sqlite3_changes(db))
            throw std::invalid_argument("Invalid transfer checkpoint");
        auto range = prepare(db, completedPrefix ?
            "INSERT INTO completed_ranges VALUES (?,0,?) ON CONFLICT(group_id,begin_byte) "
            "DO UPDATE SET end_byte=excluded.end_byte" :
            "DELETE FROM completed_ranges WHERE group_id=? AND begin_byte=0");
        bindValue(range.get(), 1, groupId);
        if (completedPrefix)
            bindValue(range.get(), 2, static_cast<std::int64_t>(completedPrefix));
        next(range.get());
        sql(db, "COMMIT");
    } catch (...) {
        sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr);
        throw;
    }
}

void Settings::writeDiagnostic(const std::string &message) const
{
    const auto file = directory / "ironmx.log";
    if (std::filesystem::is_symlink(file))
        throw std::runtime_error("The diagnostic log path is a symbolic link.");
    std::ofstream output(file);
    output << message << '\n';
    output.close();
    if (!output)
        throw std::runtime_error("Could not write the local diagnostic log.");
}

} // namespace ironmx
