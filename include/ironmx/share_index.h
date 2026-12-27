#pragma once

#include "ironmx/share_library.h"

#include <atomic>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ironmx {

namespace wpn { class Query; struct IndexedFile; }
struct WpnShareRecord;

struct ShareTotals {
    std::size_t files = 0;    // In the index, which is not what any network shows.
    std::uint64_t bytes = 0;
    std::size_t winmx = 0;    // Read completely and small enough for WinMX.
    std::size_t opennap = 0;  // The same for an OpenNap server with 32-bit sizes.
    std::size_t tooLarge = 0; // WinMX has no way to write this size.
    std::size_t unread = 0;   // New or changed. Nobody is told about these yet.
    unsigned skipped = 0;     // Left out by the last scan.
};

struct ShareFolder {
    std::string path; // UTF-8
    std::size_t files = 0;
    std::uint64_t bytes = 0;
};

// The files of the shared folders, in a database next to the settings. Only what a query needs
// is in memory. The database is a copy of what is on the disk, and may be deleted at any time.
//
// scan() works on one thread at a time. Everything else may be called from any thread, also
// during a scan, and sees the last finished step of it. This never opens sockets.
class ShareIndex {
public:
    explicit ShareIndex(const std::filesystem::path &profile);
    ~ShareIndex();

    struct Progress {
        std::atomic<bool> cancel{false};
        std::atomic<bool> listed{false};      // Every folder has been compared with the index.
        std::atomic<std::size_t> found{0};    // Files seen so far.
        std::atomic<std::size_t> read{0}, toRead{0}; // Contents, of new and changed files only.
    };
    // Files outside the rules leave the index first. "changed" is called after that, when the
    // folders were compared, now and then while files are read, and at the end. False when cancelled.
    bool scan(const std::vector<SharedFolderRule> &rules, Progress &progress, const std::function<void()> &changed = {});

    ShareTotals totals() const;
    std::vector<ShareFolder> folders() const; // By path.
    enum class Order { Name, Size, Bitrate, Frequency, Seconds };
    std::vector<SharedFile> page(const std::string &folder, Order order, bool ascending, std::size_t offset, std::size_t limit) const;

    std::optional<SharedFile> find(const std::string &wireName) const; // Not checked against the disk.
    // The files that were indexed first, so the choice stays the same when others are added.
    std::vector<WpnShareRecord> winmxRecords(std::size_t limit) const;
    std::vector<SharedFile> openNapFiles(std::size_t limit, std::uint64_t largest) const;

    // For a primary user, who answers searches and file lists for this person.
    std::vector<wpn::IndexedFile> search(const wpn::Query &query, std::size_t limit) const;
    void list(std::size_t limit, const std::function<void(const wpn::IndexedFile &)> &each) const;
    std::size_t memory() const; // Of the word list used for searches.

private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};

} // namespace ironmx
