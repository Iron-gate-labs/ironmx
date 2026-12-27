#include "wpn_index.h"
#include "wpn_wire.h"

#include <algorithm>
#include <array>
#include <initializer_list>

namespace ironmx::wpn {
namespace {

bool wordly(unsigned char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }

bool inWord(unsigned char c) { return wordly(c) || c >= 0x80; }

constexpr std::string_view common[] = {
    "albu", "album", "an", "as", "asf", "at", "av", "avi", "bm", "bmp", "cl", "clr", "do", "doc", "documen", "document",
    "documents", "dr", "ex", "exe", "ft", "ftp", "gi", "gif", "he", "ht", "htm", "html", "htt", "http", "in", "is", "iso",
    "it", "its", "jp", "jpe", "jpeg", "jpg", "liv", "live", "mo", "mov", "mp", "mp1", "mp2", "mp3", "mp3s", "mpe", "mpeg",
    "mpg", "mr", "musi", "music", "my", "of", "og", "ogg", "on", "ra", "rar", "rt", "rtf", "th", "the", "ti", "tif", "tiff",
    "to", "tx", "txt", "winm", "winmx", "wm", "wma", "wmv", "ws", "wsx", "xl", "xls", "zi", "zip"};

bool word(std::string_view path, std::string_view term)
{
    for (auto at = path.find(term); at != path.npos; at = path.find(term, at + 1)) {
        if (at && wordly(static_cast<unsigned char>(path[at - 1])))
            continue;
        const auto rest = path.substr(at + term.size());
        if (rest.empty() || !wordly(static_cast<unsigned char>(rest[0])) ||
            rest.size() == 1 || !wordly(static_cast<unsigned char>(rest[1])))
            return true;
    }
    return false;
}

bool ofKind(const IndexedFile &file, unsigned code)
{
    if (!code)
        return true;
    const auto dot = file.lower.rfind('.');
    const auto ending = dot == file.lower.npos ? std::string_view{} : std::string_view(file.lower).substr(dot + 1);
    const auto any = [&](std::initializer_list<std::string_view> list) { return std::find(list.begin(), list.end(), ending) != list.end(); };
    const bool mp3 = ending == "mp3", ogg = ending == "ogg";
    switch (code) {
    case 1: return !mp3;
    case 2: return mp3;
    case 3: return any({"avi", "asf", "mpg", "mpeg"});
    case 4: return any({"jpg", "jpeg", "gif", "png"});
    case 5: return any({"htm", "html"});
    case 6: return any({"txt", "rtf"});
    case 12: return any({"wav", "au", "aif", "aiff", "mpc", "mid", "midi"});
    case 55: return ending == "wsx";
    case 56: return ending == "clr";
    case 57: return mp3 || ogg;
    case 58: return any({"iso", "exe", "zip", "rar"}) ||
                    (ending.size() == 3 && ending[0] == 'r' && ending[1] >= '0' && ending[1] <= '9' && ending[2] >= '0' && ending[2] <= '9');
    case 59: return ogg;
    default: break;
    }
    // At least, exactly or at most one of these rates.
    constexpr std::array<unsigned, 14> rates{32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320};
    const unsigned first = code >= 13 && code <= 54 ? 13 : code >= 60 && code <= 101 ? 60 : code >= 102 && code <= 143 ? 102 : 0;
    if (!first || !(first == 13 ? mp3 : first == 60 ? mp3 || ogg : ogg))
        return false;
    const auto rate = rates[(code - first) % rates.size()];
    const auto how = (code - first) / rates.size();
    return how == 0 ? file.bitrate >= rate : how == 1 ? file.bitrate == rate : file.bitrate <= rate;
}

} // namespace

std::string lowered(std::string text)
{
    for (auto &c : text)
        if (c >= 'A' && c <= 'Z')
            c += 'a' - 'A';
    return text;
}

std::string IndexedFile::tail() const
{
    auto out = hash + number(available, 4);
    if (!media())
        return out += '\0';
    return out + "\x0bM" + number(bitrate, 2) + number(frequency, 4) + number(seconds, 4);
}

Query Query::words(std::string_view text, unsigned media)
{
    Query query;
    query.media = media;
    const auto source = lowered(std::string(text));
    for (std::size_t at = 0; at < source.size() && query.terms.size() < 64;) {
        if (source[at] == ' ') {
            ++at;
            continue;
        }
        Term term;
        if (at + 1 < source.size() && source[at + 1] != ' ' && (source[at] == '-' || source[at] == '~'))
            (source[at++] == '-' ? term.without : term.anywhere) = true;
        const bool quoted = source[at] == '"';
        const auto end = std::min(source.find(quoted ? '"' : ' ', at + quoted), source.size());
        term.text = source.substr(at + quoted, end - at - quoted);
        at = end + (quoted && end < source.size());
        if (term.text.empty())
            continue;
        if (static_cast<unsigned char>(term.text[0]) >= 0x80)
            term.anywhere = true;
        if (!term.without && term.text.size() > 1 && std::find(std::begin(common), std::end(common), term.text) == std::end(common))
            query.worth = true;
        query.terms.push_back(std::move(term));
    }
    return query;
}

Query Query::digest(std::string_view hash)
{
    Query query;
    query.hash = hash;
    return query;
}

bool Query::matches(const IndexedFile &file) const
{
    if (!hash.empty())
        return std::string_view(file.hash).substr(0, 16) == hash;
    return worth && ofKind(file, media) && std::all_of(terms.begin(), terms.end(), [&](const Term &term) {
        return term.without != (term.anywhere ? file.lower.find(term.text) != std::string::npos : word(file.lower, term.text));
    });
}

std::vector<Query::Need> Query::needs() const
{
    std::vector<Need> result;
    for (const auto &term : terms) {
        if (term.without)
            continue;
        const std::string_view text = term.text;
        if (!term.anywhere && wordly(static_cast<unsigned char>(text[0]))) {
            std::size_t end = 1;
            while (end < text.size() && wordly(static_cast<unsigned char>(text[end])))
                ++end;
            result.push_back({std::string(text.substr(0, end)), false, end == text.size() ? 1u : 0u});
            continue;
        }
        // The longest piece without a space or sign in it.
        std::string_view best;
        for (std::size_t at = 0; at < text.size();) {
            auto end = at;
            while (end < text.size() && inWord(static_cast<unsigned char>(text[end])))
                ++end;
            if (end - at > best.size())
                best = text.substr(at, end - at);
            at = end + 1;
        }
        if (!best.empty())
            result.push_back({std::string(best), true, 0});
    }
    return result;
}

void splitWords(std::string_view path, const std::function<void(std::string_view)> &word)
{
    for (std::size_t at = 0; at < path.size();) {
        auto end = at;
        bool other = false;
        while (end < path.size() && inWord(static_cast<unsigned char>(path[end])))
            other = static_cast<unsigned char>(path[end++]) >= 0x80 || other;
        if (end > at)
            word(path.substr(at, end - at));
        for (auto from = at; other && from < end;) {
            auto to = from;
            while (to < end && wordly(static_cast<unsigned char>(path[to])))
                ++to;
            if (to > from)
                word(path.substr(from, to - from));
            from = to + 1;
        }
        at = end + 1;
    }
}

} // namespace ironmx::wpn
