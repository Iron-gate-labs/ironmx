#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>

namespace ironmx {

// Process-wide measured traffic and payload pacing for both networks.
enum class Traffic { WinMxDownload, OpenNapDownload, WinMxUpload, OpenNapUpload, WinMxNetworkIn, WinMxNetworkOut };
using TrafficTotals = std::array<std::uint64_t, 6>;

void countTraffic(Traffic kind, std::uint64_t bytes);
TrafficTotals trafficTotals();

// Zero means unlimited. Only file payload is paced, never protocol traffic.
void setTrafficLimits(unsigned downKiB, unsigned upKiB);
std::size_t trafficChunk(bool upload, std::size_t available);
// Reserve time for this payload and return how long to wait before moving it.
std::chrono::steady_clock::duration trafficDelay(bool upload, std::size_t bytes);

} // namespace ironmx
