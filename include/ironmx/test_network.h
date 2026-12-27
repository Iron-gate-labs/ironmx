#pragma once

#include "ironmx/protocol_adapter.h"

#include <cstdint>
#include <iosfwd>
#include <string>
#include <utility>
#include <vector>

namespace ironmx {

// A private WinMX network for tests. While one is in use, only its addresses count as
// places where WinMX users can be, so nothing reaches the public network. It may
// only name addresses that are reserved and never routed on the Internet.
struct TestNetwork {
    std::vector<std::pair<std::uint32_t, std::uint32_t>> ranges; // First and last.
    std::vector<std::string> caches;                             // Addresses of peer caches.
    std::vector<Endpoint> nodes;                                 // Primary users known from the start.

    // Lines "network 198.18.0.0/24", "cache 198.18.0.2" and "node 198.18.0.3 [TCP [UDP]]".
    // Throws std::runtime_error with a reason.
    static TestNetwork read(std::istream &input);
    // For the whole process. Call it before anything connects.
    static void use(TestNetwork network);
    static const TestNetwork *current();
    bool contains(std::uint32_t address) const;
};

} // namespace ironmx
