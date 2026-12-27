#include "ironmx/profile_home.h"

#include <sqlite3.h>

#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>

namespace {

void require(bool condition, const char *label)
{
    if (!condition)
        throw std::runtime_error(label);
}

void writeDatabase(const std::filesystem::path &path, const char *value)
{
    sqlite3 *database = nullptr;
    require(sqlite3_open(path.u8string().c_str(), &database) == SQLITE_OK, "open test database");
    const auto sql = std::string("CREATE TABLE preferences(key TEXT PRIMARY KEY, value TEXT);"
                                 "INSERT INTO preferences VALUES('appearance','") + value + "');";
    char *error = nullptr;
    const auto result = sqlite3_exec(database, sql.c_str(), nullptr, nullptr, &error);
    std::string message = error ? error : "";
    sqlite3_free(error);
    sqlite3_close(database);
    require(result == SQLITE_OK, message.empty() ? "write test database" : message.c_str());
}

std::string appearance(const std::filesystem::path &path)
{
    sqlite3 *database = nullptr;
    require(sqlite3_open_v2(path.u8string().c_str(), &database, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK,
            "read copied database");
    sqlite3_stmt *statement = nullptr;
    require(sqlite3_prepare_v2(database, "SELECT value FROM preferences WHERE key='appearance'", -1,
                               &statement, nullptr) == SQLITE_OK, "query copied database");
    require(sqlite3_step(statement) == SQLITE_ROW, "copied appearance row");
    std::string value(reinterpret_cast<const char *>(sqlite3_column_text(statement, 0)));
    sqlite3_finalize(statement);
    sqlite3_close(database);
    return value;
}

} // namespace

int main()
{
    const auto root = std::filesystem::temp_directory_path() / "ironmx-profile-migration-test";
    std::filesystem::remove_all(root);
    const auto review = root / "review";
    const auto standard = root / "standard";
    std::filesystem::create_directories(review);
    writeDatabase(review / "state.sqlite3", "dark");
    std::ofstream(review / "notes.txt") << "keep";

    const auto missing = ironmx::migrateClassicReview(standard, root / "absent");
    require(missing.status == ironmx::ProfileMigration::Status::Unchanged, "missing review is unchanged");

    const auto copied = ironmx::migrateClassicReview(standard, review);
    require(copied.status == ironmx::ProfileMigration::Status::Copied, "first copy");
    require(std::filesystem::is_regular_file(review / "state.sqlite3"), "review left in place");
    require(std::filesystem::is_regular_file(copied.backup / "state.sqlite3"), "backup database");
    require(appearance(standard / "state.sqlite3") == "dark", "copied appearance");
    require(std::filesystem::file_size(standard / "notes.txt") == 4, "copied extra file");

    const auto again = ironmx::migrateClassicReview(standard, review);
    require(again.status == ironmx::ProfileMigration::Status::AlreadyDone, "second copy is a no-op");

    const auto other = root / "other-standard";
    std::filesystem::create_directories(other);
    writeDatabase(other / "state.sqlite3", "classic");
    const auto before = appearance(other / "state.sqlite3");
    const auto conflict = ironmx::migrateClassicReview(other, review);
    require(conflict.status == ironmx::ProfileMigration::Status::Conflict, "conflict preserves both");
    require(appearance(other / "state.sqlite3") == before, "standard database unchanged");
    require(std::filesystem::is_regular_file(review / "state.sqlite3"), "review unchanged after conflict");
    require(std::filesystem::is_regular_file(other / "migration-conflict.txt"), "conflict note");

    const auto linked = root / "linked-review";
    std::filesystem::create_directories(linked);
    writeDatabase(linked / "state.sqlite3", "dark");
    std::filesystem::create_symlink(review / "notes.txt", linked / "alias.txt");
    const auto destination = root / "linked-standard";
    const auto failed = ironmx::migrateClassicReview(destination, linked);
    require(failed.status == ironmx::ProfileMigration::Status::Failed, "symlink is refused");
    require(!std::filesystem::exists(destination), "failed migration creates no standard folder");

    std::filesystem::remove_all(root);
    std::cout << "profile migration passed\n";
    return 0;
}
