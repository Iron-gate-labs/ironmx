#pragma once

#include "ironmx/wpn_blocklist.h"
#include "ironmx/wpn_primary.h"

#include "ironmx/server_profiles.h"
#include "ironmx/share_library.h"
#include "ironmx/legacy_frame.h"

#include <filesystem>
#include <functional>
#include <memory>
#include <string>

namespace ironmx {

enum class Appearance { System, Classic, Dark, Custom };

struct Preferences {
    Appearance appearance = Appearance::Dark;
    bool showFixtures = false;
    bool chatHistory = false;
};

const char *appearanceId(Appearance appearance);
bool parseAppearance(const std::string &id, Appearance &appearance);

struct WpnProfilePreferences {
    std::string host = "127.0.0.1", nickname = "IronMX123";
    std::uint16_t port = 6699, dataPort = 0, lineType = 0;
    bool retry = false;
    std::string caches;
    // Forward the ports on the router. Only ever set by the user.
    bool forward = false, forwardUdp = false;
    std::uint16_t udpPort = 6257;
};

// Being a primary user of the WinMX network. Off unless the user chose it.
struct PrimaryPreferences {
    bool wanted = false;
    PrimaryLimits limits;
    PrimaryGuests guests;
};

class Settings {
public:
    // Opens (and if necessary creates) a profile. Failures throw std::runtime_error
    // or std::filesystem::filesystem_error.
    explicit Settings(const std::filesystem::path &directory);
    ~Settings();

    Preferences load() const;
    // Either every change made inside is saved, or none is.
    void atomically(const std::function<void()> &changes);
    WpnProfilePreferences wpnProfile() const;
    PrimaryPreferences primary() const;
    void setPrimary(const PrimaryPreferences &value);
    WpnBlocklist wpnBlocklist() const;
    void saveCommunitySnapshot(const WpnBlocklist &remote);
    std::string communitySnapshotDate() const;
    void setWpnBlocklist(const WpnBlocklist &list);
    void setWpnProfile(const WpnProfilePreferences &profile);
    void setAppearance(Appearance appearance);
    void setFixtures(bool enabled);
    void setChatHistory(bool enabled);
    TransferLimits transferLimits() const;
    void setTransferLimits(TransferLimits limits);
    TransferPreferences transferPreferences() const;
    void setTransferPreferences(const TransferPreferences &value);
    std::vector<std::filesystem::path> sharedFolders() const;
    std::vector<SharedFolderRule> sharedFolderRules() const;
    void setSharedFolderRule(const SharedFolderRule &rule);
    std::string desktopLayout(std::string_view key) const;
    void setDesktopLayout(std::string_view key, const std::string &value);
    void setSharedFolder(const std::filesystem::path &folder, bool enabled);
    void saveRoomFavourite(const WinMxRoomEndpoint &endpoint);
    void removeRoomFavourite(const WinMxRoomEndpoint &endpoint);
    std::vector<WinMxRoomEndpoint> roomFavourites() const;
    std::vector<std::string> openNapRoomFavourites(std::int64_t server) const;
    void setOpenNapRoomFavourite(std::int64_t server, const std::string &room, bool enabled);
    bool chatIgnored(const std::string &scope, const std::string &nickname) const;
    std::vector<std::pair<std::string, std::string>> ignoredChatUsers() const;
    void setChatIgnored(const std::string &scope, const std::string &nickname, bool enabled);
    void saveChatLine(const std::string &scope, const std::string &conversation, const std::string &line);
    std::vector<std::string> chatLines(const std::string &scope, const std::string &conversation) const;
    std::vector<ServerProfile> servers() const;
    std::vector<ServerProfile> openNapDirectory() const;
    void restoreOpenNapDirectory();
    void recordNapLogin(std::int64_t id);
    std::string lastNapLogin(std::int64_t id) const;
    std::size_t replaceOpenNapDirectory(std::istream &input);
    std::int64_t saveWpnRoute(Endpoint endpoint, const std::string &localName);
    std::int64_t pendingWpnRoute();
    void removeTransfer(std::int64_t groupId);
    std::optional<ServerProfile> wpnRoute(std::int64_t id) const;
    bool renewWpnRoute(std::int64_t sourceId, const FileIdentity &source, std::uint64_t size);
    // Additional sources require strict integrity or explicit legacy grouping.
    std::int64_t addWpnSource(std::int64_t groupId, const FileIdentity &source,
                              const std::string &sha256, std::uint64_t expectedSize);
    bool moveWpnGroup(std::int64_t groupId, int direction);
    bool removeWpnSource(std::int64_t sourceId);
    std::size_t clearCompletedTransfers(const std::string &protocol);
    void invalidateWpnRanges(std::int64_t groupId);
    void updateWpnSource(std::int64_t groupId, std::int64_t sourceId, TransferState state,
                         ByteRange position, std::optional<ByteRange> received = std::nullopt);
    // Returns the assigned ID, or zero for an existing host/port/account.
    std::int64_t saveServer(const ServerProfile &profile);
    bool removeServer(std::int64_t id); // False while a transfer refers to it.
    void saveWatch(std::int64_t serverId, const std::string &nickname, bool enabled);
    std::vector<std::string> watches(std::int64_t serverId) const;
    std::int64_t queueTransfer(const TransferGroup &group, const FileIdentity &source);
    // Source grouping requires an independently verified whole-file SHA-256.
    std::int64_t addVerifiedTransferSource(std::int64_t groupId, const FileIdentity &source,
                                           const std::string &verifiedSha256, std::uint64_t offset,
                                           std::optional<std::uint64_t> end);
    void checkpointTransfer(std::int64_t groupId, std::int64_t sourceId, TransferState state,
                            std::uint64_t completedPrefix);
    std::vector<TransferEntry> transferQueue() const;
    void writeDiagnostic(const std::string &message) const;

private:
    struct Database;
    std::unique_ptr<Database> database;
    std::filesystem::path directory;
    void set(const char *key, const char *value);
};

} // namespace ironmx
