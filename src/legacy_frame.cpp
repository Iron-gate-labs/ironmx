#include "ironmx/legacy_frame.h"

namespace ironmx {
namespace {

std::uint16_t word(const char *bytes)
{
    return static_cast<unsigned char>(bytes[0]) |
           (static_cast<unsigned char>(bytes[1]) << 8);
}

} // namespace

std::optional<FrameHeader> decodeHeader(LegacyWire wire, const std::array<char, 4> &bytes)
{
    const auto first = word(bytes.data());
    const auto second = word(bytes.data() + 2);
    if (wire == LegacyWire::OpenNap) {
        if (first > openNapFrameLimit)
            return std::nullopt;
        return FrameHeader{second, first};
    }
    return FrameHeader{first, second};
}

std::optional<std::string> encodeFrame(LegacyWire wire, std::uint16_t type, std::string_view payload)
{
    if (payload.size() > (wire == LegacyWire::OpenNap ? openNapFrameLimit : wpnFrameLimit))
        return std::nullopt;
    const auto length = static_cast<std::uint16_t>(payload.size());
    const auto first = wire == LegacyWire::OpenNap ? length : type;
    const auto second = wire == LegacyWire::OpenNap ? type : length;
    std::string output{static_cast<char>(first & 255), static_cast<char>(first >> 8),
                       static_cast<char>(second & 255), static_cast<char>(second >> 8)};
    output.append(payload);
    return output;
}

} // namespace ironmx
