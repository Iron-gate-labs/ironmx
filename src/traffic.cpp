#include "ironmx/traffic.h"

#include <algorithm>
#include <atomic>
#include <mutex>

namespace ironmx {
namespace {

using Clock = std::chrono::steady_clock;
std::array<std::atomic<std::uint64_t>, 6> totals{};
std::mutex mutex;
unsigned limits[2] = {};
Clock::time_point reserved[2];

} // namespace

void countTraffic(Traffic kind, std::uint64_t bytes)
{
    totals[static_cast<std::size_t>(kind)].fetch_add(bytes, std::memory_order_relaxed);
}

TrafficTotals trafficTotals()
{
    TrafficTotals result{};
    for (std::size_t i = 0; i < result.size(); ++i)
        result[i] = totals[i].load(std::memory_order_relaxed);
    return result;
}

void setTrafficLimits(unsigned downKiB, unsigned upKiB)
{
    std::lock_guard lock(mutex);
    limits[0] = std::min(downKiB, 1024u * 1024);
    limits[1] = std::min(upKiB, 1024u * 1024);
    reserved[0] = reserved[1] = {};
}

std::size_t trafficChunk(bool upload, std::size_t available)
{
    std::lock_guard lock(mutex);
    const auto limit = limits[upload];
    return std::min(available, limit ? std::min<std::size_t>(16384, limit * 256ull) : 16384);
}

Clock::duration trafficDelay(bool upload, std::size_t bytes)
{
    std::lock_guard lock(mutex);
    if (!limits[upload])
        return {};
    const auto now = Clock::now();
    const auto duration = std::chrono::duration<double>(static_cast<double>(bytes) / (limits[upload] * 1024.0));
    auto &next = reserved[upload];
    next = std::max(next, now) + std::chrono::duration_cast<Clock::duration>(duration);
    return next - now;
}

} // namespace ironmx
