// Adapted from WinPy 0.1 PreAlpha Mxhash.py by Iron Gate Labs, 2026.
// Copyright (c) 2008, by String
//
// This program is free software; you can redistribute it and/or
// modify it under the terms of the GNU General Public License as
// published by the Free Software Foundation; either version 2 of the
// License, or (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License
// along with this program; if not, write to the Free Software
// Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA 02111-1307
// USA

#include "ironmx/wpn_identity.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <fstream>
#include <stdexcept>

namespace ironmx {

std::string wpnLegacyHash(const std::filesystem::path &file, std::uint64_t size,
                          const std::function<bool()> &cancelled)
{
    if (size > UINT32_MAX)
        throw std::invalid_argument("WPN hash size exceeds the wire limit");

    std::ifstream input(file, std::ios::binary);
    if (!input)
        throw std::runtime_error("Could not open file for WinMX hashing");

    std::array<unsigned char, 20> hash{};
    std::array<char, 0x20000> buffer{};
    const auto step = buffer.size() * std::max<std::uint64_t>(5, size / 0x140000);
    for (std::uint64_t offset = 0; offset < size; offset += step) {
        if (cancelled && cancelled())
            return {};
        const auto count = static_cast<std::size_t>(std::min<std::uint64_t>(buffer.size(), size - offset));
        input.seekg(static_cast<std::streamoff>(offset));
        if (!input.read(buffer.data(), static_cast<std::streamsize>(count)))
            throw std::runtime_error("File changed while computing its WinMX hash");

        unsigned char previous = 0xc9;
        unsigned char sequence = 0;
        for (std::size_t start = 0; start + 16 < count; start += 16) {
            hash[0] = static_cast<unsigned char>((hash[0] + static_cast<unsigned char>(buffer[start])) ^ previous);
            for (std::size_t i = 1; i != 16; ++i)
                hash[i] = static_cast<unsigned char>((hash[i] + static_cast<unsigned char>(buffer[start + i])) ^ hash[i - 1]);
            const auto value = static_cast<unsigned char>(sequence + hash[15]);
            previous = static_cast<unsigned char>((value << 1) | (value >> 7));
            ++sequence;
        }
    }

    for (unsigned i = 0; i != 4; ++i)
        hash[16 + i] = static_cast<unsigned char>(size >> (8 * i));
    constexpr std::string_view alphabet = "0123456789ABCDEF";
    std::string result;
    for (const auto byte : hash) {
        result += alphabet[byte >> 4];
        result += alphabet[byte & 15];
    }
    return result;
}

bool validWpnLegacyIdentity(std::string_view hash, std::uint64_t size, bool allowEmptyChecksum)
{
    if (hash.size() != 40 || size > UINT32_MAX ||
        hash.find_first_not_of("0123456789abcdefABCDEF") != hash.npos ||
        (!allowEmptyChecksum && hash.substr(0, 32).find_first_not_of('0') == hash.npos))
        return false;

    std::uint32_t declared = 0;
    for (unsigned i = 0; i != 4; ++i) {
        const auto *start = hash.data() + 32 + 2 * i;
        unsigned byte = 0;
        const auto parsed = std::from_chars(start, start + 2, byte, 16);
        if (parsed.ec != std::errc{} || parsed.ptr != start + 2)
            return false;
        declared |= byte << (8 * i);
    }
    return declared == size;
}

std::string wpnSearchHashToNetwork(std::string_view displayHash)
{
    if ((displayHash.size() != 32 && displayHash.size() != 40) ||
        displayHash.find_first_not_of("0123456789abcdefABCDEF") != displayHash.npos)
        return {};
    std::string wire;
    for (std::size_t segment = 0; segment != 32; segment += 8)
        for (int byte = 6; byte >= 0; byte -= 2)
            wire += displayHash.substr(segment + static_cast<std::size_t>(byte), 2);
    wire += displayHash.substr(32);
    return wire;
}

} // namespace ironmx
