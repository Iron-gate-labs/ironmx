#include "ironmx/wpn_blocklist.h"

#include <asio/ip/address_v4.hpp>
#include <algorithm>
#include <charconv>
#include <istream>
#include <ostream>
#include <stdexcept>
#include <string>

namespace ironmx {
namespace {
std::string_view trim(std::string_view value)
{
    const auto first = value.find_first_not_of(" \t\r");
    return first == value.npos ? std::string_view{} :
        value.substr(first, value.find_last_not_of(" \t\r") - first + 1);
}

std::uint32_t address(std::string_view text)
{
    std::error_code error;
    const auto ip = asio::ip::make_address_v4(trim(text), error);
    if (error)
        throw std::invalid_argument("Expected a literal IPv4 address in the blocklist");
    return ip.to_uint();
}
}

WpnBlocklist WpnBlocklist::read(std::istream &input)
{
    WpnBlocklist result;
    std::string line;
    std::size_t bytes = 0;
    const auto process = [&] {
        auto value = trim(std::string_view(line).substr(0, line.find('#')));
        if (value.empty())
            return;
        if (result.ranges.size() == 8192)
            throw std::invalid_argument("WPN blocklist exceeds 8192 entries");
        // WinMXWorld block_list.txt uses a padded name before each range.
        const auto colon = value.find(':');
        if (colon != value.npos) {
            const auto label = trim(value.substr(0, colon));
            value = trim(value.substr(colon + 1));
            if (label.empty() || value.find('-') == value.npos ||
                std::any_of(label.begin(), label.end(), [](unsigned char ch) {
                    return ch < 32 || ch > 126;
                }))
                throw std::invalid_argument("Expected label:IPv4-IPv4 in WPN blocklist");
        }
        const auto split = value.find_first_of("-/");
        const auto first = address(value.substr(0, split));
        if (split == value.npos) {
            result.ranges.emplace_back(first, first);
        } else if (value[split] == '-') {
            const auto last = address(value.substr(split + 1));
            if (last < first)
                throw std::invalid_argument("WPN blocklist interval is reversed");
            result.ranges.emplace_back(first, last);
        } else {
            const auto suffix = trim(value.substr(split + 1));
            unsigned bits = 0;
            const auto parsed = std::from_chars(suffix.data(), suffix.data() + suffix.size(), bits);
            if (parsed.ec != std::errc{} || parsed.ptr != suffix.data() + suffix.size() || bits > 32)
                throw std::invalid_argument("Invalid IPv4 prefix length in WPN blocklist");
            const auto mask = bits ? UINT32_MAX << (32 - bits) : 0u;
            result.ranges.emplace_back(first & mask, first | ~mask);
        }
    };
    for (char ch; input.get(ch);) {
        if (++bytes > 512 * 1024 || ch == '\0' || (ch != '\n' && line.size() >= 256))
            throw std::invalid_argument("WPN blocklist exceeds the text limits");
        if (ch == '\n') {
            process();
            line.clear();
        } else {
            line += ch;
        }
    }
    if (!input.eof() || input.bad())
        throw std::runtime_error("Could not read WPN blocklist");
    process();
    std::sort(result.ranges.begin(), result.ranges.end());
    std::vector<std::pair<std::uint32_t, std::uint32_t>> merged;
    for (const auto &range : result.ranges) {
        if (!merged.empty() && static_cast<std::uint64_t>(merged.back().second) + 1 >= range.first)
            merged.back().second = std::max(merged.back().second, range.second);
        else
            merged.push_back(range);
    }
    result.ranges = std::move(merged);
    return result;
}

void WpnBlocklist::write(std::ostream &output) const
{
    for (const auto &[first, last] : ranges)
        output << asio::ip::address_v4(first).to_string() << '-' << asio::ip::address_v4(last).to_string() << '\n';
}

bool WpnBlocklist::contains(std::string_view text) const
{
    std::error_code error;
    const auto ip = asio::ip::make_address_v4(text == "localhost" ? std::string_view("127.0.0.1") : text, error);
    return !error && contains(ip.to_uint());
}

bool WpnBlocklist::contains(std::uint32_t ip) const
{
    const auto next = std::upper_bound(ranges.begin(), ranges.end(), ip,
        [](auto value, const auto &range) { return value < range.first; });
    return next != ranges.begin() && ip <= std::prev(next)->second;
}

}
