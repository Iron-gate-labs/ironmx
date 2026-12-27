#pragma once

#include <cstdint>
#include <iosfwd>
#include <string_view>
#include <utility>
#include <vector>

namespace ironmx {

class WpnBlocklist {
public:
    static WpnBlocklist read(std::istream &input);
    void write(std::ostream &output) const;
    bool contains(std::string_view address) const;
    bool contains(std::uint32_t address) const;
    std::size_t size() const { return ranges.size(); }

private:
    std::vector<std::pair<std::uint32_t, std::uint32_t>> ranges;
};

}
