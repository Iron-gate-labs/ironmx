#pragma once

#include "ironmx/media_info.h"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace ironmx {

struct SharedFile {
    std::filesystem::path root;
    std::filesystem::path path;
    std::string wireName;
    std::uint64_t size = 0;
    std::filesystem::file_time_type modified;
    MediaInfo media; // Filled in by indexing.
};

struct SharedFolderRule {
    std::filesystem::path path;
    std::string extensions; // Space-separated lowercase extensions, without dots. Empty means all.
    bool recursive = true;
};

// What can be announced. The index itself has no such limits, see ShareIndex.
//
// Every WinMX message has 32 bits for a size, and byte ranges reserve the two highest values.
// Clients of the time stop at 2 GB. They see larger files but cannot download them.
inline constexpr std::uint64_t wpnSizeLimit = 0xfffffffdu;
// OpenNap writes sizes as text, but the known servers keep 32 bits of them.
inline constexpr std::uint64_t openNapSizeLimit = 0xffffffffu;
// How many files we announce to a primary user or a server, unless the user chooses another
// number. Nobody tells us what they really accept: old primary users are said to keep 3,000 for
// one user, and OpenNap 0.44 keeps 5,000.
inline constexpr std::size_t defaultAnnounced = 5000, maxAnnounced = 50000;

struct SharedIndex {
    std::vector<SharedFile> files;
    unsigned skipped = 0;
};

// Lists explicitly supplied local folders in memory, for the console and for tests. The desktop
// uses ShareIndex. This operation never opens sockets.
SharedIndex indexSharedFolders(const std::vector<std::filesystem::path> &folders);
SharedIndex indexSharedFolderRules(const std::vector<SharedFolderRule> &folders);
bool sharedFileUnchanged(const SharedFile &file);

// One folder at a time. "folder" returns false to stop. Files it does not name were left out.
struct FoundFolder {
    std::filesystem::path root, path;
    std::string wireName;
    std::vector<SharedFile> files; // Without media data.
    unsigned skipped = 0;
};
bool walkSharedFolders(const std::vector<SharedFolderRule> &rules, const std::function<bool(FoundFolder &)> &folder);
// Whether a file name belongs to the types of a rule.
bool sharedType(const std::string &extensions, const std::filesystem::path &file);

struct TransferLimits {
    unsigned kibPerSecond = 0; // Both directions combined, zero means unlimited.
    unsigned queuedPerUser = 2;
};

// File transfer settings shared by both networks.
struct TransferPreferences {
    unsigned downloads = 4;   // Files downloading at once.
    unsigned uploads = 3;     // Upload slots.
    unsigned perUser = 2;     // Uploads one user may have running or queued.
    unsigned queueLimit = 40; // People waiting for an upload slot.
    unsigned sources = 8;     // Simultaneous sources for one file.
    unsigned downKiB = 0, upKiB = 0;
    unsigned findMinutes = 0; // Auto find sources. Zero is never.
    unsigned enterQueue = 100; // Longest remote queue to wait in. Zero is never.
};

} // namespace ironmx
