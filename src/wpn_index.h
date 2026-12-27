#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

// How a primary user compares a search with the files of its secondary users. From the WPNP
// specification of github.com/M0Rf30/wpnp, 03-secondary.md sections 8.3 and 8.4.
namespace ironmx::wpn {

struct IndexedFile {
    std::string path, lower; // As sent, and for comparing.
    std::string hash;        // 16 bytes and the size.
    std::uint32_t available = 0;
    std::uint16_t bitrate = 0;
    std::uint32_t frequency = 0, seconds = 0;

    bool media() const { return !(bitrate == 24 && frequency == 16000 && seconds == 600); } // What files without get.
    std::string tail() const; // Hash, size and media fields as they appear in results and listings.
    std::size_t memory() const { return path.capacity() + lower.capacity() + hash.capacity() + 160; }
};

class Query {
public:
    static Query words(std::string_view text, unsigned media);
    static Query digest(std::string_view hash); // 16 bytes.
    bool useful() const { return !hash.empty() || worth; } // Others find nothing, as on the network.
    bool matches(const IndexedFile &file) const;

    // For a word list. Every file that matches has, for each of these, one of the words that
    // splitWords() finds in its path: this one, one that begins with it and is at most "longer"
    // characters longer, or, when "inside" is set, one that contains it.
    struct Need { std::string text; bool inside = false; unsigned longer = 0; };
    std::vector<Need> needs() const;
    const std::string &digest() const { return hash; }

private:
    struct Term { std::string text; bool without = false, anywhere = false; };
    std::vector<Term> terms;
    std::string hash;
    unsigned media = 0;
    bool worth = false;
};

std::string lowered(std::string text);
// Of a path in lower case. Letters outside ASCII are word limits for a search, but part of a word
// for somebody who types one, so a word with such letters comes in pieces and also as a whole.
void splitWords(std::string_view path, const std::function<void(std::string_view)> &word);

} // namespace ironmx::wpn
