#include "ironmx/chat_colours.h"

namespace ironmx {
namespace {

const char16_t cp1252[32] = {
    0x20AC, 0x0081, 0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021,
    0x02C6, 0x2030, 0x0160, 0x2039, 0x0152, 0x008D, 0x017D, 0x008F,
    0x0090, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014,
    0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0x009D, 0x017E, 0x0178
};

bool utf8WellFormed(std::string_view value)
{
    for (std::size_t i = 0; i < value.size();) {
        const auto lead = static_cast<unsigned char>(value[i]);
        std::size_t need = 1;
        char32_t code = lead;
        if (lead < 0x80) {
            ++i;
            continue;
        }
        if ((lead & 0xE0) == 0xC0) {
            need = 2;
            code = lead & 0x1F;
        } else if ((lead & 0xF0) == 0xE0) {
            need = 3;
            code = lead & 0x0F;
        } else if ((lead & 0xF8) == 0xF0) {
            need = 4;
            code = lead & 0x07;
        } else {
            return false;
        }
        if (i + need > value.size())
            return false;
        for (std::size_t extra = 1; extra < need; ++extra) {
            const auto next = static_cast<unsigned char>(value[i + extra]);
            if ((next & 0xC0) != 0x80)
                return false;
            code = (code << 6) | (next & 0x3F);
        }
        const auto minimum = need == 2 ? 0x80u : need == 3 ? 0x800u : 0x10000u;
        if (code < minimum || code > 0x10FFFF || (code >= 0xD800 && code <= 0xDFFF))
            return false;
        i += need;
    }
    return true;
}

// Ordinary WinMX rooms carry participant text in the legacy ANSI code page.
// ASCII is unchanged. Code points that do not fit are left as UTF-8.
} // namespace

std::string legacyWire(std::string_view text)
{
    if (!utf8WellFormed(text))
        return std::string(text);
    std::string out;
    out.reserve(text.size());
    for (std::size_t i = 0; i < text.size();) {
        const auto lead = static_cast<unsigned char>(text[i]);
        char32_t code = lead;
        std::size_t need = 1;
        if (lead >= 0x80) {
            if ((lead & 0xE0) == 0xC0) {
                need = 2;
                code = lead & 0x1F;
            } else if ((lead & 0xF0) == 0xE0) {
                need = 3;
                code = lead & 0x0F;
            } else {
                need = 4;
                code = lead & 0x07;
            }
            for (std::size_t extra = 1; extra < need; ++extra)
                code = (code << 6) | (static_cast<unsigned char>(text[i + extra]) & 0x3F);
        }
        int byte = -1;
        if (code <= 0x7F || (code >= 0xA0 && code <= 0xFF))
            byte = static_cast<int>(code);
        else {
            for (int index = 0; index < 32; ++index) {
                if (cp1252[index] == code) {
                    byte = 0x80 + index;
                    break;
                }
            }
        }
        if (byte < 0)
            return std::string(text);
        out.push_back(static_cast<char>(byte));
        i += need;
    }
    return out;
}

} // namespace ironmx
