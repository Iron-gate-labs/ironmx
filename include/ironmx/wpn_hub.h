#pragma once

#include "ironmx/data_port.h"
#include "ironmx/settings.h"
#include "ironmx/wpn_secondary.h"

#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace ironmx {

// What a transfer is really doing. Text next to it comes from the same event.
enum class TransferPhase {
    Idle, LocallyQueued, WaitingReply, Connecting, WaitingIncoming, RemotelyQueued, Busy,
    Receiving, Sending, Verifying, Complete, Paused, Cancelled, Failed, Mismatch
};
bool transferRunning(TransferPhase phase);

struct WpnOffer {
    std::string user, peerId, path, legacyHash;
    std::uint64_t size = 0;
    int lineType = -1;
};

struct WpnSourceRow {
    std::int64_t id = 0;
    std::string user, peerId, path;
    int lineType = -1;
    TransferPhase phase = TransferPhase::Idle;
    std::string text;
    std::uint64_t bytesPerSecond = 0;
};

struct WpnDownloadRow {
    std::int64_t id = 0;
    std::string destination, legacyHash;
    std::uint64_t size = 0, completed = 0, bytesPerSecond = 0;
    TransferPhase phase = TransferPhase::Idle;
    std::string text;
    unsigned findMinutes = 0, enterQueue = 0;
    std::vector<WpnSourceRow> sources;
};

struct WpnUploadRow {
    std::uint64_t id = 0;
    std::string user, peerId, path;
    int lineType = -1;
    std::uint64_t size = 0, position = 0, bytesPerSecond = 0;
    TransferPhase phase = TransferPhase::Idle;
    std::string text;
};

// Runs WinMX downloads and uploads from start to finish over one session.
// Call every member from one thread. Data moves on worker threads.
class WpnHub {
public:
    WpnHub(std::filesystem::path profile, WpnSecondary &session);
    ~WpnHub();

    void configure(const TransferPreferences &preferences);
    // Null means that no incoming connections are possible.
    void setPort(std::shared_ptr<DataPort> port);
    // Return false for a user who must not receive files.
    std::function<bool(const std::string &user, const std::string &peerId)> permitted;
    std::function<void(std::int64_t group, const std::string &destination)> completed;

    // Downloads. add() returns zero when this source already belongs to the file.
    std::int64_t add(const WpnOffer &offer, const std::filesystem::path &destination);
    bool addSource(std::int64_t group, const WpnOffer &offer);
    std::int64_t matching(const WpnOffer &offer) const; // An unfinished download of the same file.
    void loadIncomplete();
    void start(std::int64_t group);
    void pause(std::int64_t group);
    void cancel(std::int64_t group);
    bool clear(std::int64_t group);         // Leaves the list. Partial data stays for loadIncomplete().
    bool discard(std::int64_t group);       // Deletes the partial data as well.
    void clearFinished();
    void retrySource(std::int64_t group, std::int64_t source, bool enterQueue);
    void removeSource(std::int64_t group, std::int64_t source);
    bool findSources(std::int64_t group);
    void setAutomatic(std::int64_t group, unsigned findMinutes, unsigned enterQueue);
    std::vector<WpnDownloadRow> downloads() const;

    // Uploads. Only files passed here can ever be sent.
    void share(std::vector<SharedFile> files);
    void share(std::shared_ptr<const ShareIndex> library); // Null for nothing.
    void startUpload(std::uint64_t id); // Ahead of the queue, beyond the slot limit.
    void cancelUpload(std::uint64_t id);
    void clearUpload(std::uint64_t id);
    void clearUploads(bool completeOnly);
    std::vector<WpnUploadRow> uploads() const;
    unsigned uploadsQueued() const;

    // Returns true when the event belonged to a transfer.
    bool handle(const SecondaryEvent &event);
    void tick(); // A few times each second.
    bool busy() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};

} // namespace ironmx
