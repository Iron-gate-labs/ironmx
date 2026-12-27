#pragma once

#include "ironmx/wpn_blocklist.h"

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace ironmx {

// A connected socket handed from the listener to a transfer. The receiver owns it.
using NativeSocket = std::intptr_t;
void closeNativeSocket(NativeSocket socket);

// The one incoming TCP port. WinMX and OpenNap peers open the same greeting:
// we send "1", they answer GET or SEND, a user name and a quoted file name.
// Nothing is accepted unless a transfer already expects that user and file.
class DataPort {
public:
    enum class Network { WinMx, OpenNap };
    enum class Direction { Get, Send };
    // Runs on the listener thread. After WinMx Get the request is complete.
    // After an OpenNap request the socket is positioned at its decimal number.
    using Claim = std::function<void(NativeSocket)>;

    // Throws std::runtime_error when the port cannot be opened. Port 0 picks one.
    explicit DataPort(std::uint16_t port, bool loopbackOnly = false, const std::string &address = {});
    ~DataPort();
    std::uint16_t port() const;
    // The port other users must connect to. A router can forward another number.
    // 0 while nobody could get in. The address is ours, as the router sees it.
    void advertise(std::uint16_t port, const std::string &ownAddress = {});
    std::uint16_t advertised() const;
    // Whether anybody on the public Internet has connected, since doubt() if it was called.
    bool reached() const;
    void doubt();
    // Where connections go that start with a key block instead of a request: users who want
    // to use this computer as a primary user. Without a receiver they are closed. The
    // receiver owns the socket. After this returns, the old one is not called any more.
    using Block = std::array<unsigned char, 16>;
    using Sessions = std::function<void(NativeSocket, const Block &, const std::string &address)>;
    void setSessions(Sessions receiver);
    void setRules(std::shared_ptr<const WpnBlocklist> rules);

    std::uint64_t expect(Network network, Direction direction, std::string user, std::string file, Claim claim);
    // After this returns, the claim has either already run or never will.
    void forget(std::uint64_t ticket);

    // Test whether a port can be bound now, without keeping it open.
    static bool available(std::uint16_t port, std::string &problem, bool udp = false);

private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};

} // namespace ironmx
