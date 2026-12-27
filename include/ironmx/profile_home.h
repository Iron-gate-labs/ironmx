#pragma once

#include <filesystem>
#include <string>

namespace ironmx {

// Copies the founder's evaluation directory into the ordinary configuration
// directory. The evaluation directory is left in place. A conflicting ordinary
// directory is left unchanged.
struct ProfileMigration {
    enum class Status { Unchanged, Copied, AlreadyDone, Conflict, Failed };
    Status status = Status::Unchanged;
    std::string message;
    std::filesystem::path backup;
};

ProfileMigration migrateClassicReview(const std::filesystem::path &standard,
                                      const std::filesystem::path &review);

} // namespace ironmx
