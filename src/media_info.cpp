#include "ironmx/media_info.h"

#include <algorithm>
#include <fstream>
#include <string>

namespace ironmx {
namespace {

std::uint32_t big(const std::string &data, std::size_t at, unsigned count)
{
    std::uint32_t value = 0;
    for (unsigned i = 0; i < count && at + i < data.size(); ++i)
        value = (value << 8) | static_cast<unsigned char>(data[at + i]);
    return value;
}

struct Frame {
    unsigned bitrate = 0, frequency = 0, samples = 0, side = 0;
    std::size_t length = 0;
};

bool parse(std::uint32_t header, Frame &frame)
{
    static constexpr unsigned rates[3][15] = {
        {0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320},  // MPEG 1, layer III
        {0, 32, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 384}, // MPEG 1, layer II
        {0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160}};     // MPEG 2, layers II and III
    static constexpr unsigned hertz[3] = {44100, 48000, 32000};
    const auto version = (header >> 19) & 3, layer = (header >> 17) & 3, rate = (header >> 12) & 15,
               sample = (header >> 10) & 3;
    if ((header >> 21) != 0x7ff || version == 1 || (layer != 1 && layer != 2) || !rate || rate == 15 || sample == 3)
        return false;
    const bool first = version == 3, third = layer == 1;
    frame.bitrate = rates[first ? (third ? 0 : 1) : 2][rate];
    frame.frequency = hertz[sample] >> (first ? 0 : version == 2 ? 1 : 2);
    frame.samples = first || !third ? 1152 : 576;
    frame.length = frame.samples / 8 * frame.bitrate * 1000 / frame.frequency + ((header >> 9) & 1);
    const bool mono = ((header >> 6) & 3) == 3;
    frame.side = first ? (mono ? 17 : 32) : (mono ? 9 : 17);
    return true;
}

} // namespace

MediaInfo readMediaInfo(const std::filesystem::path &file)
{
    auto extension = file.extension().string();
    for (auto &c : extension)
        if (c >= 'A' && c <= 'Z')
            c += 'a' - 'A';
    if (extension != ".mp3" && extension != ".mp2")
        return {};
    std::ifstream input(file, std::ios::binary | std::ios::ate);
    const auto size = static_cast<std::uint64_t>(std::max<std::streamoff>(0, input.tellg()));
    std::string head(10, '\0');
    input.seekg(0);
    if (!input.read(head.data(), 10))
        return {};
    std::uint64_t start = 0;
    if (head.compare(0, 3, "ID3") == 0)
        start = 10 + ((static_cast<unsigned char>(head[6]) & 127u) << 21 | (static_cast<unsigned char>(head[7]) & 127u) << 14 |
                      (static_cast<unsigned char>(head[8]) & 127u) << 7 | (static_cast<unsigned char>(head[9]) & 127u));
    if (start >= size)
        return {};
    std::string data(static_cast<std::size_t>(std::min<std::uint64_t>(size - start, 16384)), '\0');
    input.clear();
    input.seekg(static_cast<std::streamoff>(start));
    input.read(data.data(), static_cast<std::streamsize>(data.size()));
    data.resize(static_cast<std::size_t>(std::max<std::streamsize>(0, input.gcount())));
    for (std::size_t at = 0; at + 4 < data.size(); ++at) {
        Frame frame, following;
        // Two consecutive valid frames keep random bytes from looking like audio.
        if (!parse(big(data, at, 4), frame) || at + frame.length + 4 > data.size() ||
            !parse(big(data, at + frame.length, 4), following) || following.frequency != frame.frequency)
            continue;
        const auto audio = size - start - at;
        std::uint64_t frames = 0;
        const auto tag = at + 4 + frame.side;
        const auto name = data.substr(std::min(tag, data.size()), 4);
        if ((name == "Xing" || name == "Info") && (big(data, tag + 4, 4) & 1))
            frames = big(data, tag + 8, 4);
        else if (data.compare(std::min(at + 36, data.size()), 4, "VBRI") == 0)
            frames = big(data, at + 50, 4);
        MediaInfo info{frame.bitrate, frame.frequency, static_cast<std::uint32_t>(audio / (frame.bitrate * 125ull))};
        if (frames) {
            info.seconds = static_cast<std::uint32_t>(frames * frame.samples / frame.frequency);
            if (info.seconds)
                info.bitrate = static_cast<std::uint32_t>(audio / 125 / info.seconds);
        }
        return info;
    }
    return {};
}

} // namespace ironmx
