#pragma once

#include "ironmx/data_port.h"
#include "ironmx/legacy_frame.h"

#include <chrono>
#include <filesystem>
#include <memory>
#include <optional>

namespace ironmx {

enum class RoomTransport { FrameFixture, Native };
// How a connection to a channel ended. Left is our own wish, Closed that of the host.
// Refused is a host that ends it before we are in. Lost and Silent are the network.
enum class RoomEnd { None, Left, Closed, Lost, Silent, Refused, Unreachable, Broken };
struct RoomEvent {
    enum class Kind { Status, Joined, User, Left, Rename, Message, Action, Formatted, Topic, Motd, Redirect, Notice,
                      Server, Admin, Channel };
    Kind kind;
    std::string name;
    std::string text;
    int rank = -1; // 3.53: 1 operator, 2 voice, 0 neither. Absent for 3.31.
    // Published roster fields. peerId is the network address form that whois,
    // browse and private messages need. Names and text keep their colour codes.
    std::string peerId = {};
    int line = -1;
    std::uint32_t files = 0;
    bool entered = false; // Arrived after we joined, rather than listed.
    RoomEnd end = RoomEnd::None; // With a Status that ends the connection.
};

// Of the present or last connection. Counts only.
struct RoomStats {
    std::uint64_t seconds = 0, silentSeconds = 0; // In the channel, and since the host last sent something.
    std::uint64_t framesIn = 0, framesOut = 0, keepalivesIn = 0, keepalivesOut = 0, ignored = 0;
    int error = 0; // Of the system, when the connection broke.
};

// The host as a user of the network, as others see them.
struct RoomSelf {
    std::string name;           // With the number after it, as the primary user gave it.
    std::string address;        // Of the primary user, that is this computer.
    std::uint16_t udpPort = 0, lineType = 0;
    std::uint32_t files = 0;
};

struct RoomHostConfig {
    std::uint16_t port = 0;
    std::string room;
    std::string topic;
    std::string motd;
    unsigned capacity = 32;
    EncryptionPolicy encryption = EncryptionPolicy::RequireEncryption;
    std::filesystem::path logFile;
    std::optional<RoomSelf> self; // For a channel on the network, see FixtureRoomHost::open().
};

enum class RoomModeration { Kick, Ban, Mute, Unmute, Unban };

class FixtureRoomHost {
public:
    explicit FixtureRoomHost(RoomTransport transport = RoomTransport::FrameFixture);
    ~FixtureRoomHost();
    // Binds 127.0.0.1. Zero requests an ephemeral port.
    std::uint16_t start(RoomHostConfig config);
    // A channel on the network. It has no port of its own. The primary connection hands
    // over whoever asks for the channel, see WpnPrimary::setRoom(). Its rules for names,
    // announcements and quiet connections are those of the network.
    void open(RoomHostConfig config);
    DataPort::Sessions calls(); // Can be called from any thread, also after the host is gone.
    void setSelf(RoomSelf self);
    unsigned users() const;     // With the host, if this is a channel on the network.
    void stop();
    bool send(std::string message);
    bool setRoomText(std::string topic, std::string motd);
    bool moderate(RoomModeration action, std::string nickname);
    std::vector<RoomEvent> drain();

private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};

class FixtureChatClient {
public:
    explicit FixtureChatClient(RoomTransport transport = RoomTransport::FrameFixture);
    ~FixtureChatClient();
    bool connect(WinMxRoomEndpoint room, std::string nickname);
    void disconnect();
    bool send(std::string message);
    bool sendAction(std::string message);
    bool sendCommand(std::string text);
    bool rename(std::string nickname);
    bool joined() const;
    RoomStats stats() const;
    // After how long without a word we send a sign of life, and after how long the host is gone.
    void setPace(std::chrono::milliseconds quiet, std::chrono::milliseconds gone);
    std::vector<RoomEvent> drain();

private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};

} // namespace ironmx
