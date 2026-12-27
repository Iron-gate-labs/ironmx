#include "ironmx/chat_colours.h"

#include <iterator>

namespace ironmx {
namespace {

// Indices 1 to 9 and 51 to 75 are the published WinMXWorld room-server chart.
// 48 to 50 are the entries an independent client defines immediately before it.
// Sources and the one conflicting table are recorded in docs/chat-colours.md.
constexpr std::uint32_t semantic[] = {0xFFFFFF, 0xFFFF00, 0xFF00FF, 0x80FF00, 0xFF8080,
                                      0x80FFFF, 0x0000FF, 0xFF0000, 0x7F7F7F};
constexpr int paletteStart = 48;
constexpr std::uint32_t palette[] = {
    0x7F7F7F, 0xFFFFFF, 0x0000FF,                     // 48 to 50
    0x0080FF, 0x00FFFF, 0x00FF80, 0x00FF00, 0x80FF00, // 51 to 55
    0xFFFF00, 0xFF8000, 0xFF0000, 0xFF0080, 0xFF00FF, // 56 to 60
    0x8000FF, 0xC0C0C0, 0x404040, 0x000080, 0x004080, // 61 to 65
    0x008080, 0x008040, 0x008000, 0x408000, 0x808000, // 66 to 70
    0x804000, 0x800000, 0x800040, 0x800080, 0x400080  // 71 to 75
};

constexpr char mark = '\x03';

// Length of a typed #cN# sequence at the start of text, or 0. N is 1 to 255.
std::size_t typedCode(std::string_view text, int &index)
{
    if (text.size() < 4 || text[0] != '#' || (text[1] != 'c' && text[1] != 'C'))
        return 0;
    int value = 0;
    std::size_t at = 2;
    while (at < text.size() && at < 5 && text[at] >= '0' && text[at] <= '9')
        value = value * 10 + (text[at++] - '0');
    if (at == 2 || at >= text.size() || text[at] != '#' || value < 1 || value > 255)
        return 0;
    index = value;
    return at + 1;
}

} // namespace

std::optional<std::uint32_t> chatColourValue(int index)
{
    if (index >= 1 && index <= static_cast<int>(std::size(semantic)))
        return semantic[index - 1];
    if (index >= paletteStart && index < paletteStart + static_cast<int>(std::size(palette)))
        return palette[index - paletteStart];
    return std::nullopt;
}

std::vector<ChatRun> chatRuns(std::string_view text, int initial)
{
    std::vector<ChatRun> runs;
    int colour = initial;
    const auto append = [&](char c) {
        if (runs.empty() || runs.back().colour != colour)
            runs.push_back({colour, {}});
        runs.back().text.push_back(c);
    };
    for (std::size_t at = 0; at < text.size();) {
        const auto c = static_cast<unsigned char>(text[at]);
        int index = 0;
        std::size_t used = 0;
        if (text[at] == mark) {
            used = at + 1 < text.size() ? 2 : 1;
            index = used == 2 ? static_cast<unsigned char>(text[at + 1]) : 0;
        } else {
            used = typedCode(text.substr(at), index);
        }
        if (used) {
            if (chatColourValue(index))
                colour = index;
            at += used;
            continue;
        }
        append(c < 32 || c == 127 ? ' ' : text[at]);
        ++at;
    }
    return runs;
}

std::string plainChat(std::string_view text)
{
    std::string result;
    for (const auto &run : chatRuns(text))
        result += run.text;
    return result;
}

std::string cleanChat(std::string_view raw)
{
    std::string result;
    result.reserve(raw.size());
    for (std::size_t at = 0; at < raw.size(); ++at) {
        const auto c = static_cast<unsigned char>(raw[at]);
        if (raw[at] == mark) {
            // An unfinished pair at the end carries no colour.
            if (at + 1 < raw.size() && raw[at + 1] != '\0') {
                result.push_back(mark);
                result.push_back(raw[++at]);
            }
        } else {
            result.push_back(c < 32 || c == 127 ? ' ' : raw[at]);
        }
    }
    return result;
}

} // namespace ironmx
