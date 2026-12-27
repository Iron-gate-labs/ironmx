#include "ironmx/test_network.h"

#include <asio/ip/address_v4.hpp>

#include <algorithm>
#include <array>
#include <istream>
#include <memory>
#include <sstream>
#include <stdexcept>

namespace ironmx {
namespace {

using Range = std::pair<std::uint32_t, std::uint32_t>;

// This computer, RFC 1918, RFC 6598, RFC 2544 and RFC 5737. Never part of the Internet.
constexpr std::array<Range, 9> reserved{{
    {0x7f000000, 0x7fffffff},
    {0x0a000000, 0x0affffff}, {0xac100000, 0xac1fffff}, {0xc0a80000, 0xc0a8ffff}, {0x64400000, 0x647fffff},
    {0xc6120000, 0xc613ffff}, {0xc0000200, 0xc00002ff}, {0xc6336400, 0xc63364ff}, {0xcb007100, 0xcb0071ff},
}};

std::unique_ptr<const TestNetwork> active;

std::uint32_t address(const std::string &text)
{
    std::error_code error;
    const auto value = asio::ip::make_address_v4(text, error);
    if (error)
        throw std::runtime_error("Not an IPv4 address: " + text);
    return value.to_uint();
}

} // namespace

bool TestNetwork::contains(std::uint32_t value) const
{
    return std::any_of(ranges.begin(), ranges.end(), [&](const auto &range) { return range.first <= value && value <= range.second; });
}

TestNetwork TestNetwork::read(std::istream &input)
{
    TestNetwork network;
    std::string line;
    while (std::getline(input, line)) {
        std::istringstream words(line);
        std::string kind, value;
        if (!(words >> kind) || kind.front() == '#')
            continue;
        if (!(words >> value))
            throw std::runtime_error("Incomplete line in the test network: " + line);
        if (kind == "network") {
            const auto slash = value.find('/');
            unsigned bits = 32;
            if (slash != value.npos && !(std::istringstream(value.substr(slash + 1)) >> bits))
                bits = 0;
            if (bits < 8 || bits > 32)
                throw std::runtime_error("Not a network: " + value);
            const std::uint32_t mask = ~std::uint32_t{0} << (32 - bits);
            const Range range{address(value.substr(0, slash)) & mask, address(value.substr(0, slash)) | ~mask};
            if (std::none_of(reserved.begin(), reserved.end(), [&](const auto &area) { return area.first <= range.first && range.second <= area.second; }))
                throw std::runtime_error("A test network may only use reserved addresses, and this one does not: " + value);
            network.ranges.push_back(range);
        } else if (kind == "cache") {
            address(value);
            network.caches.push_back(value);
        } else if (kind == "node") {
            unsigned tcp = 6699, udp = 6257;
            words >> tcp >> udp;
            address(value);
            if (!tcp || tcp > 65535 || !udp || udp > 65535)
                throw std::runtime_error("Not a port: " + line);
            network.nodes.push_back({value, static_cast<std::uint16_t>(tcp), EncryptionPolicy::AllowUnencrypted, static_cast<std::uint16_t>(udp)});
        } else {
            throw std::runtime_error("Unknown line in the test network: " + line);
        }
    }
    if (network.ranges.empty())
        throw std::runtime_error("The test network does not say which addresses belong to it.");
    for (const auto &host : network.caches)
        if (!network.contains(address(host)))
            throw std::runtime_error("This cache is outside the test network: " + host);
    for (const auto &node : network.nodes)
        if (!network.contains(address(node.host)))
            throw std::runtime_error("This node is outside the test network: " + node.host);
    return network;
}

void TestNetwork::use(TestNetwork network) { active = std::make_unique<const TestNetwork>(std::move(network)); }
const TestNetwork *TestNetwork::current() { return active.get(); }

} // namespace ironmx
