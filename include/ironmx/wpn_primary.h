#pragma once

#include "ironmx/data_port.h"
#include "ironmx/protocol_adapter.h"

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ironmx {

class ShareIndex;

// What a primary user is willing to spend. Values out of range are moved into it.
struct PrimaryLimits {
    unsigned links = 10;         // Other primary users we want to be connected to, and the most. 4 to 16, on the public network 10.
    unsigned secondaries = 10;   // Users who use the network through us, 0 to 50.
    unsigned kibPerSecond = 32;  // Network traffic in each direction, 8 to 1024. No file data is in it.
    unsigned searches = 50;      // Searches of others that are looked up each second, 1 to 500.
    unsigned memoryMiB = 64;     // For file lists and network tables, 16 to 512.
    unsigned pending = 256;      // Requests waiting for an answer, 32 to 1024.
    unsigned timeout = 15;       // Seconds for a connection to be set up, 5 to 60.
    PrimaryLimits checked() const; // Lower ones on the public network, see WpnPrimary::publicLimits().
};

// Who may use the network through us, if not everybody. An address is the one a connection
// really comes from. A name is only what somebody types, so whoever knows it can use it.
// Neither is proof of who it is: the network has no such thing.
struct PrimaryGuests {
    bool only = false;                // Just these. Otherwise anybody, while there is a place.
    std::vector<std::string> allowed; // Addresses, networks such as 192.0.2.0/28, and user names. 100 at most.

    bool address(std::uint32_t ip) const;
    bool names() const;               // Whether there are any.
    bool name(std::string_view typed) const;
    // One in each line. Throws std::runtime_error with the line that is wrong.
    static std::vector<std::string> read(const std::string &text);
};

struct PrimaryRoom {
    std::string name, topic; // The name without the address after it.
    unsigned users = 0, capacity = 0;
    std::uint16_t port = 0;  // 0 is the port of the primary user itself.
};

struct PrimaryConfig {
    std::string bind;              // An address of this computer. Empty is all.
    std::uint16_t udpPort = 6257;
    std::uint16_t outsideUdp = 0;  // When the router forwards another number.
    std::string address;           // Ours on the Internet, if the router told it.
    std::vector<std::string> caches;
    std::vector<Endpoint> nodes;
    std::shared_ptr<const WpnBlocklist> rules;
    PrimaryLimits limits;
    PrimaryGuests guests;
};

// Counted while it runs. Nothing here is an estimate, except memory.
struct PrimaryStatus {
    std::string problem;           // Why it does not work. Empty while it does.
    std::string address;           // Ours, once others told it.
    std::uint16_t tcp = 0, udp = 0;
    bool tcpReached = false;       // Somebody connected to us.
    bool udpReached = false;       // Somebody sent us a packet we had not asked for.
    std::uint64_t seconds = 0;     // Since the start.
    struct Peer { std::string address; bool outgoing = false; std::uint64_t seconds = 0; };
    std::vector<Peer> links;
    struct Guest { std::string name, address; unsigned files = 0; std::uint64_t seconds = 0; };
    std::vector<Guest> guests;     // Secondary users. We are not among them.
    unsigned known = 0;            // Primary users heard of in the last three minutes.
    std::uint64_t searchesOwn = 0, searchesSeen = 0, searchesDone = 0, searchesDropped = 0;
    std::uint64_t turnedAway = 0;  // Users who are not on the list of guests.
    std::uint64_t resultsSent = 0, resultsReceived = 0;
    std::uint64_t framesRelayed = 0, duplicates = 0, malformed = 0, refused = 0, overBudget = 0;
    // What "malformed" is made of, by kind of message. No contents, no senders.
    struct Odd { std::uint64_t count = 0; std::size_t least = 0, most = 0; };
    std::map<std::string, Odd> odd;
    std::uint64_t blocked = 0;     // From addresses on the block list. Also in "refused".
    std::uint64_t bytesIn = 0, bytesOut = 0;
    std::uint64_t memory = 0;
    unsigned files = 0, waiting = 0;
    // The way to the first link, and what became of the links.
    unsigned lists = 0, listsFailed = 0;                          // Asked of peer caches.
    unsigned asked = 0, answered = 0, full = 0;                   // Primary users asked by UDP.
    unsigned tried = 0, made = 0, lost = 0;                       // Links, those of others included.
    std::string listProblem, linkProblem;                         // Why the last one failed.
};

// Takes part in the WinMX Peer Network as a primary user: keeps connections to others,
// carries searches, messages and requests between them, and lets secondary users in.
// Everything arrives over the network, so every table, queue and rate has a limit.
class WpnPrimary {
public:
    // Whether this program may join the public network this way. Otherwise a test network
    // has to be in use, see ironmx/test_network.h.
    static bool publicAllowed();
    // The public network is in use: 10 links, no secondary users, 16 KB/s besides answers to our own user, no channel of our own.
    static bool publicLimits();

    // Uses the TCP port for as long as it lives. Throws std::runtime_error.
    WpnPrimary(PrimaryConfig config, std::shared_ptr<DataPort> port);
    ~WpnPrimary(); // Says good-bye by closing every connection.

    // A connection for our own user, who does not count as a guest.
    NativeSocket attach();
    void setLimits(PrimaryLimits limits);
    // The files of our own user. Null for none. Searches and file lists are answered from here,
    // so nothing has to be announced to ourselves and their number has no limit.
    void setLibrary(std::shared_ptr<const ShareIndex> library);
    void setGuests(PrimaryGuests guests); // Ends the connections of those who are not on it.
    void setRules(std::shared_ptr<const WpnBlocklist> rules);
    void setOutside(std::string address, std::uint16_t udp);
    // Announced to those who ask for the channel list. Whoever wants to join connects to our
    // TCP port and is handed to "calls". Without it nobody can join here.
    void setRoom(std::optional<PrimaryRoom> room, DataPort::Sessions calls = {});
    PrimaryStatus status() const;
    // What happened since the last call, for the log. It names no addresses.
    std::vector<std::string> news();

private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};

} // namespace ironmx
