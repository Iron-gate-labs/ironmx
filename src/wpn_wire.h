#pragma once

#include <chrono>
#include <deque>
#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// What primary users say to each other, as bytes. The layouts come from the WPNP
// specification of github.com/M0Rf30/wpnp (MIT or Apache-2.0), see docs/primary-provenance.md.
namespace ironmx::wpn {

using Token = std::array<unsigned char, 6>;

Token makeToken();
bool validToken(std::string_view token);
std::string text(const Token &token);

// UDP packets. Sealing hides them from nobody, but every client expects it.
std::string seal(std::string_view payload);
std::optional<std::string> unseal(std::string_view datagram);

// Addresses are numbers with the first octet on top. On the wire that octet comes first.
struct Node {
    std::uint32_t ip = 0;
    std::uint16_t udp = 0, tcp = 0;
    unsigned char links = 0, seats = 0; // Free places for primary and secondary users.
    std::uint16_t age = 0;
};
inline constexpr std::size_t nodeSize = 12;
std::string pack(const Node &node);
std::vector<Node> unpackNodes(std::string_view bytes); // Leaves an incomplete last one out.

// The header of everything on a connection between two primary users.
struct Frame {
    std::uint32_t ip = 0;
    std::uint16_t udp = 0, tcp = 0;
    std::uint32_t sequence = 0;
    unsigned char hop = 0, links = 0, seats = 0;
    std::uint16_t length = 0;
};
inline constexpr std::size_t frameSize = 17;
std::string pack(const Frame &frame, std::string_view payload); // Sets the length.
Frame unpackFrame(std::string_view header);
std::uint32_t checksum(std::string_view payload);
unsigned hopLimit(char type);

std::string number(std::uint32_t value, unsigned bytes);
std::string address(std::uint32_t ip);
std::string dotted(std::uint32_t ip);
std::uint32_t parseAddress(std::string_view host); // 0 when it is none.

// "WinMX " and twelve digits: the address of a primary user.
std::string peerId(std::uint32_t ip, std::uint16_t udp);
std::optional<std::pair<std::uint32_t, std::uint16_t>> parsePeerId(std::string_view id);

// A list as a peer cache, or a primary user without a free place, sends it.
std::string sealNodes(const std::vector<Node> &nodes);
std::vector<Node> unsealNodes(std::string_view bytes);

// Reads fields. After a field that was not there, good is false and all others are empty.
struct Reader {
    std::string_view rest;
    bool good = true;

    std::string_view bytes(std::size_t count)
    {
        if (!good || count > rest.size()) {
            good = false;
            return {};
        }
        const auto part = rest.substr(0, count);
        rest.remove_prefix(count);
        return part;
    }
    std::uint32_t number(unsigned count)
    {
        std::uint32_t value = 0;
        unsigned shift = 0;
        for (const unsigned char byte : bytes(count)) {
            value |= static_cast<std::uint32_t>(byte) << shift;
            shift += 8;
        }
        return value;
    }
    std::uint32_t address()
    {
        std::uint32_t value = 0;
        for (const unsigned char byte : bytes(4))
            value = value << 8 | byte;
        return value;
    }
    std::string text(std::size_t limit)
    {
        const auto end = rest.find('\0');
        if (!good || end == rest.npos || end > limit) {
            good = false;
            return {};
        }
        std::string value(rest.substr(0, end));
        rest.remove_prefix(end + 1);
        return value;
    }
};

// Others ignore whoever sends 31 new frames in a minute, 51 in two, 111 in five or 181 in ten.
// True if one more stays below all of that. The times are in order, the last one is the newest.
bool roomToFlood(const std::deque<std::chrono::steady_clock::time_point> &sent, std::chrono::steady_clock::time_point now);

} // namespace ironmx::wpn
