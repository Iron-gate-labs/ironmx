#include "ironmx/wpn_hub.h"
#include "ironmx/share_index.h"
#include "ironmx/wpn_identity.h"
#include "ironmx/wpn_transfer.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <map>
#include <mutex>
#include <set>
#include <thread>

namespace ironmx {
namespace {

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;
using Phase = TransferPhase;
using Kind = SecondaryEvent::Kind;
using namespace std::chrono_literals;

constexpr std::uint32_t firstSearch = 0x40000000; // Away from the ids of search windows.
constexpr std::size_t maxSources = 32;

std::string lower(std::string value)
{
    for (auto &c : value)
        if (c >= 'A' && c <= 'Z')
            c += 'a' - 'A';
    return value;
}

// Measured over the last few seconds from real byte counts.
struct Meter {
    std::uint64_t last = 0, rate = 0;
    Clock::time_point at = Clock::now();

    void sample(std::uint64_t bytes)
    {
        const auto now = Clock::now();
        const auto seconds = std::chrono::duration<double>(now - at).count();
        if (seconds < 0.9)
            return;
        const auto current = static_cast<std::uint64_t>(bytes > last ? (bytes - last) / seconds : 0);
        rate = current && rate ? (rate * 2 + current) / 3 : current;
        last = bytes;
        at = now;
    }
};

// Filled by the listener thread, emptied by the owner.
struct Mailbox {
    std::mutex mutex;
    std::optional<NativeSocket> socket;
    ~Mailbox()
    {
        if (socket)
            closeNativeSocket(*socket);
    }
    std::optional<NativeSocket> take()
    {
        std::lock_guard lock(mutex);
        return std::exchange(socket, std::nullopt);
    }
};

struct Source {
    WpnSourceRow row;
    std::string legacyHash;
    std::uint64_t ticket = 0;
    std::shared_ptr<Mailbox> mailbox;
    Clock::time_point deadline{}, retryAt{};
    unsigned attempts = 0;
    bool wanted = true, enterQueue = true, oneAtATime = false;
    std::uint64_t moved = 0;
    Meter meter;
};

// Shared with the worker thread that runs one file.
struct Job {
    std::atomic<bool> cancel{false}, finished{false};
    std::mutex mutex;
    std::vector<WpnLink> links;
    std::map<std::int64_t, WpnTransferProgress> progress;
    std::uint64_t completed = 0;
    std::string error;
    bool success = false;
    std::thread thread;
    ~Job()
    {
        cancel = true;
        if (thread.joinable())
            thread.join();
        for (auto &link : links)
            if (link.socket)
                closeNativeSocket(*link.socket);
    }
};

struct Download {
    WpnDownloadRow row;
    std::vector<Source> sources;
    std::vector<WpnLink> ready;
    std::unique_ptr<Job> job;
    bool wanted = false;
    Phase stopAs = Phase::Paused;
    Clock::time_point lastFind{};
    std::uint32_t search = 0;
    unsigned found = 0;
    Meter meter;
};

struct UploadJob {
    std::atomic<bool> cancel{false}, finished{false};
    std::atomic<std::uint64_t> sent{0}, position{0};
    std::string error;
    bool success = false;
    std::thread thread;
    ~UploadJob()
    {
        cancel = true;
        if (thread.joinable())
            thread.join();
    }
};

struct Upload {
    WpnUploadRow row;
    SharedFile file;
    std::uint64_t ticket = 0;
    std::shared_ptr<Mailbox> mailbox;
    std::unique_ptr<UploadJob> job;
    Clock::time_point deadline{};
    unsigned reported = 0;
    Meter meter;
};

} // namespace

bool transferRunning(TransferPhase phase)
{
    switch (phase) {
    case Phase::WaitingReply: case Phase::Connecting: case Phase::WaitingIncoming: case Phase::RemotelyQueued:
    case Phase::Receiving: case Phase::Sending: case Phase::Verifying:
        return true;
    default:
        return false;
    }
}

struct WpnHub::Impl {
    fs::path profile;
    WpnSecondary &session;
    TransferPreferences preferences;
    std::shared_ptr<DataPort> port;
    std::map<std::int64_t, std::unique_ptr<Download>> downloads;
    std::map<std::uint64_t, std::unique_ptr<Upload>> uploads;
    std::map<std::string, SharedFile> shared;
    std::shared_ptr<const ShareIndex> library;
    std::uint64_t nextUpload = 0, sessionId = 0;
    std::uint32_t nextSearch = firstSearch;
    bool online = false;
    std::string assignedName;

    Impl(fs::path path, WpnSecondary &owner) : profile(std::move(path)), session(owner) {}

    Settings settings() const { return Settings(profile); }

    std::optional<SharedFile> offered(const std::string &path) const
    {
        if (library)
            return library->find(path);
        const auto found = shared.find(path);
        return found == shared.end() ? std::nullopt : std::optional(found->second);
    }

    // Withdrawing a file also ends its uploads.
    void withdrawn()
    {
        for (auto &[id, upload] : uploads) {
            const bool waiting = upload->row.phase == Phase::LocallyQueued || upload->row.phase == Phase::WaitingIncoming;
            if ((!waiting && !upload->job) || offered(upload->row.path))
                continue;
            if (waiting)
                finish(*upload, Phase::Cancelled, "No longer shared");
            else
                upload->job->cancel = true;
        }
        slots();
    }

    void forget(std::uint64_t &ticket, std::shared_ptr<Mailbox> &mailbox)
    {
        if (ticket && port)
            port->forget(ticket);
        ticket = 0;
        mailbox.reset();
    }

    std::uint64_t expect(DataPort::Direction direction, const std::string &user, const std::string &path,
                         std::shared_ptr<Mailbox> &mailbox)
    {
        mailbox = std::make_shared<Mailbox>();
        return port->expect(DataPort::Network::WinMx, direction, user, path, [box = mailbox](NativeSocket socket) {
            std::lock_guard lock(box->mutex);
            box->socket = socket;
        });
    }

    // ---- Downloads

    void set(Source &source, Phase phase, std::string text, std::chrono::seconds limit = 0s)
    {
        source.row.phase = phase;
        source.row.text = std::move(text);
        source.deadline = limit.count() ? Clock::now() + limit : Clock::time_point{};
        source.row.bytesPerSecond = 0;
    }

    void fail(Source &source, Phase phase, std::string text)
    {
        forget(source.ticket, source.mailbox);
        set(source, phase, std::move(text));
        // Try again later a few times, as a person would. Never in a tight loop.
        ++source.attempts;
        source.retryAt = Clock::now() + (phase == Phase::Busy ? 300s : 120s * std::min(source.attempts, 5u));
        if (phase == Phase::Mismatch || source.attempts >= 6)
            source.wanted = false;
    }

    Source *find(Download &download, std::int64_t id)
    {
        for (auto &source : download.sources)
            if (source.row.id == id)
                return &source;
        return nullptr;
    }

    Source *find(const SecondaryEvent &event, Download **owner)
    {
        for (auto &[id, download] : downloads)
            for (auto &source : download->sources)
                if (source.row.path == event.path && source.row.user == event.user &&
                    lower(source.row.peerId) == lower(event.peerId) && transferRunning(source.row.phase)) {
                    *owner = download.get();
                    return &source;
                }
        return nullptr;
    }

    void request(Download &download, Source &source, bool enterQueue)
    {
        forget(source.ticket, source.mailbox);
        source.enterQueue = enterQueue;
        if (session.requestDownload(source.row.peerId, source.row.user, source.row.path, enterQueue))
            set(source, Phase::WaitingReply, "Waiting for network reply...", 45s);
        else
            fail(source, Phase::Failed, "File cannot be requested by its name");
        (void)download;
    }

    void activate(Download &download)
    {
        const auto active = std::count_if(downloads.begin(), downloads.end(), [&](const auto &item) {
            return item.second.get() != &download && item.second->wanted &&
                   std::any_of(item.second->sources.begin(), item.second->sources.end(), [](const auto &source) {
                       return source.row.phase == Phase::Receiving || source.row.phase == Phase::Connecting ||
                              source.row.phase == Phase::WaitingIncoming || source.row.phase == Phase::WaitingReply;
                   });
        });
        if (static_cast<unsigned>(active) >= preferences.downloads)
            return;
        unsigned running = 0;
        for (const auto &source : download.sources)
            running += source.row.phase != Phase::RemotelyQueued && transferRunning(source.row.phase);
        for (auto &source : download.sources) {
            if (running >= preferences.sources)
                break;
            if (!source.wanted || source.row.peerId.empty() || transferRunning(source.row.phase) ||
                Clock::now() < source.retryAt)
                continue;
            if (download.job && source.row.phase == Phase::Complete)
                continue; // The file is being finished. Another request would hold a slot of the uploader.
            request(download, source, download.row.enterQueue != 0);
            ++running;
        }
    }

    void launch(Download &download)
    {
        if (download.job || download.ready.empty())
            return;
        auto job = std::make_unique<Job>();
        job->links = std::exchange(download.ready, {});
        job->completed = download.row.completed;
        auto *p = job.get();
        const auto id = download.row.id;
        job->thread = std::thread([p, id, profile = profile, preferences = preferences] {
            WpnTransferLimits limits;
            limits.sources = preferences.sources;
            limits.links = [p] {
                std::lock_guard lock(p->mutex);
                return std::exchange(p->links, {});
            };
            try {
                p->success = runWpnGroup(profile, id, std::move(limits), p->cancel, [p](const auto &progress) {
                    std::lock_guard lock(p->mutex);
                    p->progress[progress.sourceId] = progress;
                    p->completed = progress.completed;
                });
            } catch (const std::exception &error) {
                std::lock_guard lock(p->mutex);
                p->error = error.what();
            }
            p->finished = true;
        });
        download.job = std::move(job);
    }

    void connect(Download &download, Source &source, WpnLink link)
    {
        source.moved = 0;
        source.meter = {};
        set(source, Phase::Connecting, link.socket ? "Connected, negotiating..." : "Connecting to remote user", 0s);
        link.sourceId = source.row.id;
        link.localName = assignedName;
        link.oneAtATime = source.oneAtATime;
        if (download.job && !download.job->finished) {
            std::lock_guard lock(download.job->mutex);
            download.job->progress.erase(source.row.id);
            download.job->links.push_back(std::move(link));
        } else {
            download.ready.push_back(std::move(link));
        }
    }

    void apply(Download &download, const WpnTransferProgress &progress)
    {
        auto *source = find(download, progress.sourceId);
        if (!source)
            return;
        switch (progress.state) {
        case TransferState::Connecting:
            break;
        case TransferState::Receiving:
            source->row.phase = Phase::Receiving;
            source->row.text = "Downloading";
            source->attempts = 0;
            source->moved = progress.bytes;
            source->meter.sample(progress.bytes);
            source->row.bytesPerSecond = source->meter.rate;
            break;
        case TransferState::Mismatch:
            if (source->row.phase != Phase::Mismatch)
                fail(*source, Phase::Mismatch, "File mismatch: " + progress.detail);
            break;
        case TransferState::Complete:
            set(*source, Phase::Complete, "Completed");
            break;
        default:
            stopped(*source, progress);
        }
    }

    void stopped(Source &source, const WpnTransferProgress &progress)
    {
        if (source.row.phase != Phase::Connecting && source.row.phase != Phase::Receiving)
            return;
        if (progress.detail == "Range saved") {
            set(source, Phase::Idle, "Finished its part");
            source.retryAt = Clock::now() + 30s; // Only needed if another source fails.
        } else if (progress.askOneAtATime && !source.oneAtATime) {
            source.oneAtATime = true;
            set(source, Phase::Idle, "Asking again");
            source.retryAt = Clock::now() + 2s;
        } else {
            fail(source, Phase::Failed, progress.detail);
        }
    }

    void updateJob(Download &download)
    {
        auto &job = *download.job;
        std::map<std::int64_t, WpnTransferProgress> progress;
        const bool finished = job.finished;
        {
            std::lock_guard lock(job.mutex);
            progress = job.progress;
            for (auto item = job.progress.begin(); item != job.progress.end();)
                item = item->second.state == TransferState::Receiving || item->second.state == TransferState::Connecting ?
                       std::next(item) : job.progress.erase(item);
            download.row.completed = job.completed;
        }
        for (const auto &[id, item] : progress)
            apply(download, item);
        download.meter.sample(download.row.completed);
        download.row.bytesPerSecond = download.meter.rate;
        if (!finished)
            return;
        job.thread.join();
        const bool success = job.success;
        const auto error = job.error;
        auto leftover = std::exchange(job.links, {});
        download.job.reset();
        download.row.bytesPerSecond = 0;
        download.meter = {};
        for (auto &source : download.sources)
            if (source.row.phase == Phase::Receiving)
                set(source, Phase::Idle, "Finished its part");
        if (success) {
            download.wanted = false;
            download.row.phase = Phase::Complete;
            download.row.text = "Completed";
            download.row.completed = download.row.size;
            for (auto &source : download.sources) {
                forget(source.ticket, source.mailbox);
                if (transferRunning(source.row.phase) || source.row.phase == Phase::Idle)
                    set(source, Phase::Complete, "Completed");
            }
            stopSearch(download);
            for (auto &link : leftover)
                if (link.socket)
                    closeNativeSocket(*link.socket);
            finishedNow.push_back(download.row.id);
            return;
        }
        if (!error.empty()) {
            // A local problem, such as a full disk or an occupied name. Repeating would not help.
            stop(download, Phase::Failed, error);
            for (auto &link : leftover)
                if (link.socket)
                    closeNativeSocket(*link.socket);
            return;
        }
        reload(download);
        for (auto &link : leftover)
            download.ready.push_back(std::move(link));
        if (!download.wanted) {
            stop(download, download.stopAs, download.stopAs == Phase::Cancelled ? "Cancelled" : "Paused");
            return;
        }
        launch(download);
    }

    std::vector<std::int64_t> finishedNow;

    void reload(Download &download)
    {
        for (const auto &entry : settings().transferQueue())
            if (entry.group.id == download.row.id) {
                download.row.completed = 0;
                for (const auto &range : entry.group.completed)
                    download.row.completed += range.end - range.begin;
            }
    }

    void stopSearch(Download &download)
    {
        if (download.search && online)
            session.stopSearch(download.search);
        download.search = 0;
    }

    void stop(Download &download, Phase phase, std::string text)
    {
        download.wanted = false;
        download.stopAs = phase;
        stopSearch(download);
        if (download.job)
            download.job->cancel = true;
        for (auto &link : download.ready)
            if (link.socket)
                closeNativeSocket(*link.socket);
        download.ready.clear();
        for (auto &source : download.sources) {
            forget(source.ticket, source.mailbox);
            if (transferRunning(source.row.phase))
                set(source, phase == Phase::Failed ? Phase::Idle : phase, phase == Phase::Cancelled ? "Cancelled" : "Stopped");
        }
        download.row.phase = phase;
        download.row.text = std::move(text);
        download.row.bytesPerSecond = 0;
    }

    void tick(Download &download)
    {
        if (download.job)
            updateJob(download);
        if (download.row.phase == Phase::Complete || !download.wanted)
            return;
        for (auto &source : download.sources) {
            if (source.mailbox)
                if (auto socket = source.mailbox->take()) {
                    source.ticket = 0;
                    source.mailbox.reset();
                    connect(download, source, {source.row.id, {}, *socket, {}});
                    continue;
                }
            if (source.deadline != Clock::time_point{} && Clock::now() > source.deadline) {
                if (source.row.phase == Phase::RemotelyQueued)
                    request(download, source, true); // Ask again in case the uploader lost its queue.
                else
                    fail(source, Phase::Failed, source.row.phase == Phase::WaitingIncoming ?
                         "Timed out (waiting for incoming connection)" : "Timed out (waiting for network reply)");
            }
        }
        launch(download);
        if (online)
            activate(download);

        const auto interval = std::chrono::minutes(download.row.findMinutes);
        const bool stale = std::none_of(download.sources.begin(), download.sources.end(),
                                        [](const auto &source) { return !source.row.peerId.empty(); });
        if (online && !download.row.legacyHash.empty() &&
            ((download.row.findMinutes && Clock::now() - download.lastFind > interval) ||
             (stale && Clock::now() - download.lastFind > 10min)))
            search(download);
        if (download.search && Clock::now() - download.lastFind > 60s)
            stopSearch(download);
        describe(download);
    }

    void describe(Download &download)
    {
        auto &row = download.row;
        const auto has = [&](Phase phase) {
            return std::find_if(download.sources.begin(), download.sources.end(),
                [phase](const auto &source) { return source.row.phase == phase; });
        };
        for (const auto phase : {Phase::Receiving, Phase::Connecting, Phase::WaitingIncoming, Phase::WaitingReply,
                                 Phase::RemotelyQueued}) {
            const auto found = has(phase);
            if (found != download.sources.end()) {
                row.phase = phase;
                row.text = found->row.text;
                return;
            }
        }
        if (!online) {
            row.phase = Phase::LocallyQueued;
            row.text = "Waiting for the WinMX network";
        } else if (download.search) {
            row.phase = Phase::WaitingReply;
            row.text = "Finding sources...";
        } else if (std::any_of(download.sources.begin(), download.sources.end(), [](const auto &source) {
                       return source.wanted && !source.row.peerId.empty() && Clock::now() >= source.retryAt;
                   })) {
            row.phase = Phase::LocallyQueued;
            row.text = "Locally queued";
        } else {
            for (const auto phase : {Phase::Busy, Phase::Failed, Phase::Mismatch}) {
                const auto found = has(phase);
                if (found != download.sources.end()) {
                    row.phase = phase;
                    row.text = found->row.text;
                    return;
                }
            }
            row.phase = Phase::Failed;
            row.text = "No sources found";
        }
    }

    bool search(Download &download)
    {
        if (!online || download.row.legacyHash.empty())
            return false;
        stopSearch(download);
        const auto id = ++nextSearch;
        if (!session.searchHash(id, download.row.legacyHash))
            return false;
        download.search = id;
        download.found = 0;
        download.lastFind = Clock::now();
        return true;
    }

    bool addSource(Download &download, const WpnOffer &offer)
    {
        if (offer.size != download.row.size || download.row.phase == Phase::Complete ||
            lower(offer.legacyHash) != lower(download.row.legacyHash))
            return false;
        for (auto &source : download.sources)
            if (source.row.user == offer.user && source.row.path == offer.path) {
                const bool changed = lower(source.row.peerId) != lower(offer.peerId);
                source.row.peerId = offer.peerId;
                source.row.lineType = offer.lineType;
                if (changed && !transferRunning(source.row.phase)) {
                    source.retryAt = {};
                    source.wanted = source.row.phase != Phase::Mismatch;
                }
                return changed;
            }
        auto store = settings();
        if (download.sources.size() >= maxSources) {
            // Make room by dropping a source that has already failed or gone away.
            const auto old = std::find_if(download.sources.begin(), download.sources.end(), [](const auto &source) {
                return !transferRunning(source.row.phase) && (source.row.peerId.empty() || !source.wanted);
            });
            if (old == download.sources.end() || !store.removeWpnSource(old->row.id))
                return false;
            download.sources.erase(old);
        }
        const auto id = store.addWpnSource(download.row.id, {"wpn", store.pendingWpnRoute(), offer.user,
                                           offer.path, offer.legacyHash}, {}, offer.size);
        if (!id)
            return false;
        Source source;
        source.row = {id, offer.user, offer.peerId, offer.path, offer.lineType, Phase::Idle, "Found", 0};
        source.legacyHash = offer.legacyHash;
        download.sources.push_back(std::move(source));
        return true;
    }

    std::unique_ptr<Download> restored(const TransferEntry &entry) const
    {
        auto download = std::make_unique<Download>();
        auto &row = download->row;
        row.id = entry.group.id;
        row.destination = entry.group.destination;
        row.size = entry.group.size;
        row.legacyHash = entry.group.approvedLegacyWpnHash;
        row.findMinutes = preferences.findMinutes;
        row.enterQueue = preferences.enterQueue;
        for (const auto &range : entry.group.completed)
            row.completed += range.end - range.begin;
        bool complete = true;
        for (const auto &saved : entry.sources) {
            Source source;
            source.row = {saved.id, saved.identity.peer, {}, saved.identity.remotePath, -1,
                          saved.state == TransferState::Mismatch ? Phase::Mismatch : Phase::Idle, "Offline", 0};
            source.wanted = saved.state != TransferState::Mismatch;
            source.legacyHash = saved.identity.legacyHash;
            complete = complete && saved.state == TransferState::Complete;
            download->sources.push_back(std::move(source));
        }
        row.phase = complete ? Phase::Complete : Phase::Idle;
        row.text = complete ? "Completed" : "Incomplete";
        return download;
    }

    // ---- Uploads

    unsigned activeUploads(const std::string &user = {}) const
    {
        unsigned count = 0;
        for (const auto &[id, upload] : uploads)
            count += transferRunning(upload->row.phase) && (user.empty() || upload->row.user == user);
        return count;
    }

    unsigned queuedUploads(const std::string &user = {}) const
    {
        unsigned count = 0;
        for (const auto &[id, upload] : uploads)
            count += upload->row.phase == Phase::LocallyQueued && (user.empty() || upload->row.user == user);
        return count;
    }

    void slots()
    {
        const auto active = activeUploads();
        // Someone who is not sharing must not advertise places to download from.
        const auto all = shared.empty() && !(library && library->totals().winmx) ? 0 : preferences.uploads;
        session.setSlots(all > active ? all - active : 0, all);
    }

    void finish(Upload &upload, Phase phase, std::string text)
    {
        forget(upload.ticket, upload.mailbox);
        upload.row.phase = phase;
        upload.row.text = std::move(text);
        upload.row.bytesPerSecond = 0;
        upload.deadline = {};
        slots();
    }

    void begin(Upload &upload)
    {
        if (!sharedFileUnchanged(upload.file)) {
            session.rejectUpload(upload.row.peerId, upload.row.user, upload.row.path, 0,
                                 WpnSecondary::UploadRejection::NotShared);
            finish(upload, Phase::Failed, "The shared file changed");
            return;
        }
        forget(upload.ticket, upload.mailbox); // They asked again. Their connection must not go to the old one.
        if (port)
            upload.ticket = expect(DataPort::Direction::Get, upload.row.user, upload.row.path, upload.mailbox);
        if (!session.confirmUpload(upload.row.peerId, upload.row.user, upload.row.path)) {
            finish(upload, Phase::Failed, "Not connected");
            return;
        }
        upload.row.phase = Phase::WaitingIncoming;
        upload.row.text = port ? "Waiting for incoming connection" : "Waiting for network reply...";
        upload.deadline = Clock::now() + 60s;
        slots();
    }

    void run(Upload &upload, std::optional<NativeSocket> socket, std::optional<Endpoint> dial)
    {
        forget(upload.ticket, upload.mailbox);
        upload.row.phase = Phase::Connecting;
        upload.row.text = socket ? "Connected, negotiating..." : "Connecting to remote user";
        upload.deadline = {};
        upload.meter = {};
        auto job = std::make_unique<UploadJob>();
        auto *p = job.get();
        job->thread = std::thread([p, socket, dial, file = upload.file, name = assignedName] {
            const auto progress = [p](const WpnTransferProgress &value) {
                p->sent = value.bytes;
                p->position = value.completed;
            };
            try {
                p->success = socket ? serveWpnSocket(*socket, file, 0, p->cancel, progress) :
                                      pushWpnFile(*dial, name, file, 0, p->cancel, dial, progress);
            } catch (const std::exception &error) {
                p->error = error.what();
            }
            p->finished = true;
        });
        upload.job = std::move(job);
    }

    void tick(Upload &upload)
    {
        if (upload.mailbox)
            if (const auto socket = upload.mailbox->take()) {
                upload.ticket = 0;
                run(upload, *socket, {});
            }
        if (upload.deadline != Clock::time_point{} && Clock::now() > upload.deadline)
            finish(upload, Phase::Failed, "Timed out (waiting for incoming connection)");
        if (!upload.job)
            return;
        auto &job = *upload.job;
        const std::uint64_t sent = job.sent;
        if (sent && upload.row.phase == Phase::Connecting) {
            upload.row.phase = Phase::Sending;
            upload.row.text = "Uploading";
        }
        upload.row.position = job.position;
        upload.meter.sample(sent);
        upload.row.bytesPerSecond = upload.meter.rate;
        if (!job.finished)
            return;
        job.thread.join();
        const bool cancelled = job.cancel, success = job.success;
        const auto error = job.error;
        upload.job.reset();
        if (success)
            finish(upload, Phase::Complete, "Completed");
        else if (cancelled)
            finish(upload, Phase::Cancelled, "Cancelled");
        else
            finish(upload, Phase::Failed, error.empty() ? "Closed by the remote user" : error);
    }

    void advanceUploads()
    {
        unsigned position = 0;
        for (auto &[id, upload] : uploads) {
            if (upload->row.phase != Phase::LocallyQueued)
                continue;
            if (online && activeUploads() < preferences.uploads && activeUploads(upload->row.user) < preferences.perUser) {
                begin(*upload);
                continue;
            }
            ++position;
            upload->row.text = "Locally queued " + std::to_string(position);
            if (online && upload->reported != position) {
                upload->reported = position;
                session.reportUploadQueue(upload->row.peerId, upload->row.user, upload->row.path,
                                          static_cast<std::uint16_t>(position));
            }
        }
    }

    void requested(const SecondaryEvent &event, bool allowed)
    {
        const auto reject = [&](WpnSecondary::UploadRejection reason) {
            session.rejectUpload(event.peerId, event.user, event.path,
                                 static_cast<std::uint16_t>(queuedUploads()), reason);
        };
        const auto file = offered(event.path);
        if (!allowed || !file || !file->size || file->size > wpnSizeLimit || !sharedFileUnchanged(*file)) {
            reject(WpnSecondary::UploadRejection::NotShared);
            return;
        }
        for (auto &[id, upload] : uploads)
            if (upload->row.user == event.user && upload->row.path == event.path) {
                if (upload->row.phase == Phase::LocallyQueued) {
                    upload->row.peerId = event.peerId;
                    upload->reported = 0; // Tell them their position again.
                    return;
                }
                if (upload->row.phase == Phase::WaitingIncoming) {
                    begin(*upload);
                    return;
                }
                if (transferRunning(upload->row.phase))
                    return;
            }
        const bool open = activeUploads() < preferences.uploads && !queuedUploads() &&
                          activeUploads(event.user) < preferences.perUser;
        if (!open && (!event.enterQueue || queuedUploads() >= preferences.queueLimit ||
                      activeUploads(event.user) + queuedUploads(event.user) >= preferences.perUser)) {
            reject(WpnSecondary::UploadRejection::Busy);
            return;
        }
        // Keep a bounded history of finished uploads.
        while (uploads.size() >= 500) {
            const auto old = std::find_if(uploads.begin(), uploads.end(), [](const auto &item) {
                return !transferRunning(item.second->row.phase) && item.second->row.phase != Phase::LocallyQueued;
            });
            if (old == uploads.end())
                break;
            uploads.erase(old);
        }
        auto upload = std::make_unique<Upload>();
        upload->file = *file;
        upload->row = {++nextUpload, event.user, event.peerId, event.path, event.lineType,
                       file->size, 0, 0, Phase::LocallyQueued, "Locally queued"};
        uploads.emplace(nextUpload, std::move(upload));
        advanceUploads();
    }
};

WpnHub::WpnHub(fs::path profile, WpnSecondary &session)
    : impl(std::make_unique<Impl>(std::move(profile), session)) {}

WpnHub::~WpnHub()
{
    for (auto &[id, download] : impl->downloads)
        impl->stop(*download, Phase::Paused, {});
    for (auto &[id, upload] : impl->uploads) {
        impl->forget(upload->ticket, upload->mailbox);
        if (upload->job)
            upload->job->cancel = true;
    }
}

void WpnHub::configure(const TransferPreferences &preferences)
{
    const auto old = std::exchange(impl->preferences, preferences);
    for (auto &[id, download] : impl->downloads) {
        if (download->row.findMinutes == old.findMinutes)
            download->row.findMinutes = preferences.findMinutes;
        if (download->row.enterQueue == old.enterQueue)
            download->row.enterQueue = preferences.enterQueue;
    }
    impl->slots();
}

void WpnHub::setPort(std::shared_ptr<DataPort> port)
{
    if (port == impl->port)
        return;
    for (auto &[id, download] : impl->downloads)
        for (auto &source : download->sources)
            if (source.ticket)
                impl->fail(source, Phase::Failed, "The incoming port was closed");
    for (auto &[id, upload] : impl->uploads)
        if (upload->ticket)
            impl->finish(*upload, Phase::Failed, "The incoming port was closed");
    impl->port = std::move(port);
}

std::int64_t WpnHub::matching(const WpnOffer &offer) const
{
    for (const auto &[id, download] : impl->downloads)
        if (!offer.legacyHash.empty() && download->row.size == offer.size && download->row.phase != Phase::Complete &&
            lower(download->row.legacyHash) == lower(offer.legacyHash))
            return id;
    return 0;
}

std::int64_t WpnHub::add(const WpnOffer &offer, const fs::path &destination)
{
    if (!offer.size || offer.size > wpnSizeLimit)
        throw std::invalid_argument("This file is empty or larger than WinMX can transfer");
    auto settings = impl->settings();
    const auto route = settings.pendingWpnRoute();
    TransferGroup group;
    group.destination = destination.u8string();
    group.size = offer.size;
    // Check the finished file against the WinMX hash whenever the result has one.
    if (validWpnLegacyIdentity(offer.legacyHash, offer.size))
        group.approvedLegacyWpnHash = offer.legacyHash;
    const auto id = settings.queueTransfer(group, {"wpn", route, offer.user, offer.path, offer.legacyHash});
    for (const auto &entry : settings.transferQueue())
        if (entry.group.id == id) {
            auto download = impl->restored(entry);
            for (auto &source : download->sources) {
                source.row.peerId = offer.peerId;
                source.row.lineType = offer.lineType;
                source.row.text = {};
            }
            download->lastFind = Clock::now();
            download->wanted = true;
            impl->describe(*download);
            impl->downloads.emplace(id, std::move(download));
        }
    return id;
}

bool WpnHub::addSource(std::int64_t group, const WpnOffer &offer)
{
    const auto found = impl->downloads.find(group);
    return found != impl->downloads.end() && !found->second->row.legacyHash.empty() &&
           impl->addSource(*found->second, offer);
}

void WpnHub::loadIncomplete()
{
    for (const auto &entry : impl->settings().transferQueue()) {
        if (entry.sources.empty() || entry.sources.front().identity.protocol != "wpn" ||
            impl->downloads.count(entry.group.id))
            continue;
        impl->downloads.emplace(entry.group.id, impl->restored(entry));
    }
}

void WpnHub::start(std::int64_t group)
{
    const auto found = impl->downloads.find(group);
    if (found == impl->downloads.end() || found->second->row.phase == Phase::Complete)
        return;
    auto &download = *found->second;
    download.wanted = true;
    for (auto &source : download.sources) {
        if (transferRunning(source.row.phase))
            continue;
        source.attempts = 0;
        source.retryAt = {};
        source.wanted = source.row.phase != Phase::Mismatch;
    }
    download.lastFind = {};
    impl->describe(download);
}

void WpnHub::pause(std::int64_t group)
{
    if (const auto found = impl->downloads.find(group);
        found != impl->downloads.end() && found->second->row.phase != Phase::Complete)
        impl->stop(*found->second, Phase::Paused, "Paused");
}

void WpnHub::cancel(std::int64_t group)
{
    if (const auto found = impl->downloads.find(group);
        found != impl->downloads.end() && found->second->row.phase != Phase::Complete)
        impl->stop(*found->second, Phase::Cancelled, "Cancelled");
}

bool WpnHub::clear(std::int64_t group)
{
    const auto found = impl->downloads.find(group);
    if (found == impl->downloads.end())
        return false;
    const bool complete = found->second->row.phase == Phase::Complete;
    if (!complete)
        impl->stop(*found->second, Phase::Cancelled, "Cancelled");
    impl->downloads.erase(found); // Waits for its worker to save the last checkpoint.
    if (complete)
        impl->settings().removeTransfer(group);
    return true;
}

bool WpnHub::discard(std::int64_t group)
{
    const auto found = impl->downloads.find(group);
    if (found == impl->downloads.end() || found->second->row.phase == Phase::Complete)
        return false;
    impl->stop(*found->second, Phase::Cancelled, "Cancelled");
    auto work = fs::u8path(found->second->row.destination);
    work += fs::u8path(".ironmx-wpn-" + std::to_string(group));
    impl->downloads.erase(found);
    // Only our own staging files. Anything else keeps the folder in place.
    std::error_code error;
    if (fs::is_directory(fs::symlink_status(work, error))) {
        fs::remove(work / "payload.partial", error);
        fs::remove(work, error);
    }
    impl->settings().removeTransfer(group);
    return true;
}

void WpnHub::clearFinished()
{
    std::vector<std::int64_t> done;
    for (const auto &[id, download] : impl->downloads)
        if (download->row.phase == Phase::Complete)
            done.push_back(id);
    for (const auto id : done)
        clear(id);
}

void WpnHub::retrySource(std::int64_t group, std::int64_t id, bool enterQueue)
{
    const auto found = impl->downloads.find(group);
    if (found == impl->downloads.end() || found->second->row.phase == Phase::Complete)
        return;
    auto *source = impl->find(*found->second, id);
    if (!source || transferRunning(source->row.phase))
        return;
    found->second->wanted = true;
    source->attempts = 0;
    source->wanted = true;
    source->retryAt = {};
    if (source->row.phase == Phase::Mismatch)
        impl->settings().updateWpnSource(group, id, TransferState::Queued, {0, 0});
    if (impl->online && !source->row.peerId.empty())
        impl->request(*found->second, *source, enterQueue);
    else
        impl->set(*source, Phase::Idle, {});
}

void WpnHub::removeSource(std::int64_t group, std::int64_t id)
{
    const auto found = impl->downloads.find(group);
    if (found == impl->downloads.end())
        return;
    auto &sources = found->second->sources;
    const auto source = std::find_if(sources.begin(), sources.end(), [id](const auto &item) { return item.row.id == id; });
    if (source == sources.end() || transferRunning(source->row.phase) || !impl->settings().removeWpnSource(id))
        return;
    sources.erase(source);
}

bool WpnHub::findSources(std::int64_t group)
{
    const auto found = impl->downloads.find(group);
    return found != impl->downloads.end() && found->second->row.phase != Phase::Complete && impl->search(*found->second);
}

void WpnHub::setAutomatic(std::int64_t group, unsigned findMinutes, unsigned enterQueue)
{
    if (const auto found = impl->downloads.find(group); found != impl->downloads.end()) {
        found->second->row.findMinutes = findMinutes;
        found->second->row.enterQueue = enterQueue;
    }
}

std::vector<WpnDownloadRow> WpnHub::downloads() const
{
    std::vector<WpnDownloadRow> rows;
    for (const auto &[id, download] : impl->downloads) {
        rows.push_back(download->row);
        for (const auto &source : download->sources)
            rows.back().sources.push_back(source.row);
    }
    return rows;
}

void WpnHub::share(std::vector<SharedFile> files)
{
    impl->library.reset();
    impl->shared.clear();
    for (auto &file : files) {
        auto name = file.wireName;
        impl->shared.emplace(std::move(name), std::move(file));
    }
    impl->withdrawn();
}

void WpnHub::share(std::shared_ptr<const ShareIndex> library)
{
    impl->shared.clear();
    impl->library = std::move(library);
    impl->withdrawn();
}

void WpnHub::startUpload(std::uint64_t id)
{
    const auto found = impl->uploads.find(id);
    if (found != impl->uploads.end() && impl->online && found->second->row.phase == Phase::LocallyQueued)
        impl->begin(*found->second);
}

void WpnHub::cancelUpload(std::uint64_t id)
{
    const auto found = impl->uploads.find(id);
    if (found == impl->uploads.end())
        return;
    auto &upload = *found->second;
    if (upload.job)
        upload.job->cancel = true;
    else if (upload.row.phase == Phase::LocallyQueued || upload.row.phase == Phase::WaitingIncoming) {
        if (impl->online)
            impl->session.rejectUpload(upload.row.peerId, upload.row.user, upload.row.path, 0,
                                       WpnSecondary::UploadRejection::Busy);
        impl->finish(upload, Phase::Cancelled, "Cancelled");
    }
}

void WpnHub::clearUpload(std::uint64_t id)
{
    cancelUpload(id);
    impl->uploads.erase(id);
    impl->slots();
}

void WpnHub::clearUploads(bool completeOnly)
{
    for (auto item = impl->uploads.begin(); item != impl->uploads.end();) {
        const auto phase = item->second->row.phase;
        const bool remove = completeOnly ? phase == Phase::Complete : phase == Phase::Failed || phase == Phase::Cancelled;
        item = remove ? impl->uploads.erase(item) : std::next(item);
    }
}

std::vector<WpnUploadRow> WpnHub::uploads() const
{
    std::vector<WpnUploadRow> rows;
    for (const auto &[id, upload] : impl->uploads)
        rows.push_back(upload->row);
    return rows;
}

unsigned WpnHub::uploadsQueued() const { return impl->queuedUploads(); }

bool WpnHub::handle(const SecondaryEvent &event)
{
    auto &p = *impl;
    Download *download = nullptr;
    switch (event.kind) {
    case Kind::SearchHit: {
        if (event.searchId <= firstSearch)
            return false;
        for (auto &[id, item] : p.downloads)
            if (item->search == event.searchId && item->found < 100) {
                ++item->found;
                if (!permitted || permitted(event.user, event.peerId))
                    p.addSource(*item, {event.user, event.peerId, event.path, event.legacyHash, event.size, event.lineType});
            }
        return true;
    }
    case Kind::DownloadReady: {
        auto *source = p.find(event, &download);
        if (!source)
            return true; // Nothing here asked for it, so nothing is dialled.
        if (source->row.phase == Phase::Receiving || source->row.phase == Phase::Connecting)
            return true;
        if (event.dataEndpoint) {
            p.connect(*download, *source, {source->row.id, event.dataEndpoint, {}, {}});
        } else if (!p.port) {
            p.fail(*source, Phase::Failed, "Both users are firewalled. Open an incoming TCP port to receive this file");
        } else {
            p.forget(source->ticket, source->mailbox);
            source->ticket = p.expect(DataPort::Direction::Send, source->row.user, source->row.path, source->mailbox);
            if (p.session.requestPush(source->row.peerId, source->row.user, source->row.path))
                p.set(*source, Phase::WaitingIncoming, "Waiting for incoming connection", 60s);
            else
                p.fail(*source, Phase::Failed, "Not connected");
        }
        return true;
    }
    case Kind::DownloadQueued:
        if (auto *source = p.find(event, &download)) {
            const unsigned position = event.queuePosition.value_or(0);
            if (source->row.phase != Phase::WaitingReply && source->row.phase != Phase::RemotelyQueued)
                return true;
            if (position > download->row.enterQueue)
                p.fail(*source, Phase::Busy, "Busy (" + std::to_string(position) + " users in queue)");
            else
                p.set(*source, Phase::RemotelyQueued, "Remotely queued " + std::to_string(position), 600s);
        }
        return true;
    case Kind::DownloadFailed:
        if (auto *source = p.find(event, &download);
            source && source->row.phase != Phase::Receiving && source->row.phase != Phase::Connecting) {
            const bool busy = lower(event.text).find("busy") != std::string::npos ||
                              lower(event.text).find("queue") != std::string::npos;
            p.fail(*source, busy ? Phase::Busy : Phase::Failed, event.text.empty() ? "File or user unavailable" : event.text);
        }
        return true;
    case Kind::UploadRequested:
        p.requested(event, !permitted || permitted(event.user, event.peerId));
        return true;
    case Kind::UploadReady:
        // The downloader asks for this when we announced no port. If we have one, it is
        // already on its way.
        if (p.port)
            return true;
        for (auto &[id, upload] : p.uploads)
            if (upload->row.phase == Phase::WaitingIncoming && upload->row.user == event.user &&
                upload->row.path == event.path && event.dataEndpoint) {
                p.run(*upload, {}, event.dataEndpoint);
                break;
            }
        return true;
    case Kind::UploadFailed:
        for (auto &[id, upload] : p.uploads)
            if ((upload->row.phase == Phase::WaitingIncoming || upload->row.phase == Phase::LocallyQueued) &&
                upload->row.user == event.user && upload->row.path == event.path)
                p.finish(*upload, Phase::Failed, "Cancelled by the remote user");
        return true;
    default:
        return false;
    }
}

void WpnHub::tick()
{
    auto &p = *impl;
    const auto state = p.session.stats();
    const bool online = state.state == SecondaryStats::State::Online;
    if (online != p.online || (online && state.sessionId != p.sessionId)) {
        p.online = online;
        p.sessionId = state.sessionId;
        // Requests belong to one login. Connections already moving data continue.
        for (auto &[id, download] : p.downloads) {
            download->search = 0;
            for (auto &source : download->sources)
                if (source.row.phase == Phase::WaitingReply || source.row.phase == Phase::RemotelyQueued ||
                    source.row.phase == Phase::WaitingIncoming) {
                    p.forget(source.ticket, source.mailbox);
                    p.set(source, Phase::Idle, "Disconnected from the network");
                    source.retryAt = Clock::now() + 5s;
                }
        }
        for (auto &[id, upload] : p.uploads)
            if (upload->row.phase == Phase::WaitingIncoming || upload->row.phase == Phase::LocallyQueued)
                p.finish(*upload, Phase::Failed, "Disconnected from the network");
    }
    if (online && !state.assignedName.empty())
        p.assignedName = state.assignedName;
    for (auto &[id, download] : p.downloads)
        p.tick(*download);
    for (auto &[id, upload] : p.uploads)
        p.tick(*upload);
    p.advanceUploads();
    for (const auto id : std::exchange(p.finishedNow, {}))
        if (completed)
            completed(id, p.downloads.at(id)->row.destination);
}

bool WpnHub::busy() const
{
    const auto moving = [](const auto &item) { return item.second->job != nullptr; };
    return std::any_of(impl->downloads.begin(), impl->downloads.end(), moving) ||
           std::any_of(impl->uploads.begin(), impl->uploads.end(), moving);
}

} // namespace ironmx
