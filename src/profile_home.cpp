#include "ironmx/profile_home.h"

#include <sqlite3.h>

#include <chrono>
#include <ctime>
#include <fstream>
#include <system_error>

namespace ironmx {
namespace {

bool regularFile(const std::filesystem::path &path)
{
    std::error_code error;
    return std::filesystem::is_regular_file(path, error);
}

bool emptyDirectory(const std::filesystem::path &path)
{
    std::error_code error;
    if (!std::filesystem::exists(path, error))
        return !error;
    if (!std::filesystem::is_directory(path, error))
        return false;
    return std::filesystem::directory_iterator(path, error) == std::filesystem::directory_iterator() && !error;
}

std::string stamp()
{
    const auto time = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
    std::tm parts{};
    gmtime_r(&time, &parts);
    char buffer[32];
    if (!std::strftime(buffer, sizeof buffer, "%Y%m%dT%H%M%SZ", &parts))
        return "backup";
    return buffer;
}

std::string markerText(const std::filesystem::path &path)
{
    std::ifstream input(path);
    std::string line;
    std::getline(input, line);
    return line;
}

void removeTree(const std::filesystem::path &path)
{
    std::error_code error;
    std::filesystem::remove_all(path, error);
}

void copyRegular(const std::filesystem::path &from, const std::filesystem::path &to)
{
    if (std::filesystem::is_symlink(from))
        throw std::runtime_error("Refusing to copy a symbolic link from the evaluation folder.");
    std::filesystem::create_directories(to.parent_path());
    std::filesystem::copy_file(from, to);
}

void copyTreeExceptDatabase(const std::filesystem::path &from, const std::filesystem::path &to)
{
    std::filesystem::create_directories(to);
    for (const auto &entry : std::filesystem::recursive_directory_iterator(from)) {
        if (entry.is_symlink())
            throw std::runtime_error("Refusing to copy a symbolic link from the evaluation folder.");
        const auto dest = to / std::filesystem::relative(entry.path(), from);
        if (entry.is_directory())
            std::filesystem::create_directories(dest);
        else if (entry.is_regular_file() && entry.path().filename() != "state.sqlite3")
            copyRegular(entry.path(), dest);
    }
}

void copyDatabase(const std::filesystem::path &from, const std::filesystem::path &to)
{
    if (std::filesystem::is_symlink(from))
        throw std::runtime_error("Refusing to copy a symbolic link from the evaluation folder.");
    sqlite3 *source = nullptr;
    sqlite3 *destination = nullptr;
    const auto fail = [&](const char *fallback) {
        const auto message = destination && sqlite3_errmsg(destination) ? sqlite3_errmsg(destination) :
                             source && sqlite3_errmsg(source) ? sqlite3_errmsg(source) : fallback;
        sqlite3_close(destination);
        sqlite3_close(source);
        throw std::runtime_error(message);
    };
    if (sqlite3_open_v2(from.u8string().c_str(), &source, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK)
        fail("Could not open the evaluation database.");
    std::filesystem::create_directories(to.parent_path());
    if (sqlite3_open_v2(to.u8string().c_str(), &destination,
                        SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr) != SQLITE_OK)
        fail("Could not create the copied database.");
    sqlite3_backup *backup = sqlite3_backup_init(destination, "main", source, "main");
    if (!backup)
        fail("Could not back up the evaluation database.");
    const auto step = sqlite3_backup_step(backup, -1);
    const auto finished = sqlite3_backup_finish(backup);
    sqlite3_close(destination);
    sqlite3_close(source);
    if (step != SQLITE_DONE || finished != SQLITE_OK)
        throw std::runtime_error("Could not back up the evaluation database.");
}

void writeText(const std::filesystem::path &path, const std::string &text)
{
    std::ofstream output(path);
    output << text;
    if (!output)
        throw std::runtime_error("Could not record the configuration migration.");
}

} // namespace

ProfileMigration migrateClassicReview(const std::filesystem::path &standard,
                                      const std::filesystem::path &review)
{
    ProfileMigration report;
    const auto database = review / "state.sqlite3";
    if (review.empty() || !regularFile(database))
        return report;

    const auto marker = standard / "migration-source.txt";
    if (regularFile(marker) && markerText(marker) == review.u8string()) {
        report.status = ProfileMigration::Status::AlreadyDone;
        return report;
    }

    if (!emptyDirectory(standard)) {
        report.status = ProfileMigration::Status::Conflict;
        report.message = "IronMX found an existing configuration at " + standard.u8string() +
            " and evaluation data at " + review.u8string() +
            ". Neither folder was changed. Quit IronMX, back up both folders, and copy the one you want to keep.";
        std::error_code error;
        if (std::filesystem::is_directory(standard, error)) {
            const auto note = standard / "migration-conflict.txt";
            if (!regularFile(note)) {
                std::ofstream output(note);
                output << report.message << '\n';
            }
        }
        return report;
    }

    const auto backup = review.parent_path() / (review.filename().string() + ".backup-" + stamp());
    const auto staging = standard.parent_path() / (standard.filename().string() + ".migration-" + stamp());
    try {
        copyTreeExceptDatabase(review, backup);
        copyDatabase(database, backup / "state.sqlite3");
        copyTreeExceptDatabase(review, staging);
        copyDatabase(database, staging / "state.sqlite3");
        writeText(staging / "migration-source.txt",
                  review.u8string() + "\nCopied into the ordinary IronMX folder. The evaluation folder was left in place.\nBackup: " +
                  backup.u8string() + "\n");
        std::filesystem::create_directories(standard.parent_path());
        if (std::filesystem::exists(standard))
            std::filesystem::remove(standard);
        std::filesystem::rename(staging, standard);
        report.status = ProfileMigration::Status::Copied;
        report.backup = backup;
        report.message = "Evaluation settings were copied to " + standard.u8string() +
            ". A backup is at " + backup.u8string() +
            ". The original evaluation folder was left in place.";
    } catch (const std::exception &failure) {
        removeTree(staging);
        if (!regularFile(backup / "state.sqlite3"))
            removeTree(backup);
        report.status = ProfileMigration::Status::Failed;
        report.message = failure.what();
    }
    return report;
}

} // namespace ironmx
