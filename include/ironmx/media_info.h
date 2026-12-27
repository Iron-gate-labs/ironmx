#pragma once

#include <cstdint>
#include <filesystem>

namespace ironmx {

// Read from MPEG audio headers. Zero means the file does not say.
struct MediaInfo {
    std::uint32_t bitrate = 0;   // kbit/s
    std::uint32_t frequency = 0; // Hz
    std::uint32_t seconds = 0;
};

MediaInfo readMediaInfo(const std::filesystem::path &file);

} // namespace ironmx
