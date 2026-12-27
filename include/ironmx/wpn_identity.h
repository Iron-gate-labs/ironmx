#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>

namespace ironmx {

// WinMX's sampled 16-byte checksum followed by a little-endian 32-bit size.
// This is candidate identity evidence rather than a cryptographic digest.
std::string wpnLegacyHash(const std::filesystem::path &file, std::uint64_t size,
                          const std::function<bool()> &cancelled = {});
bool validWpnLegacyIdentity(std::string_view hash, std::uint64_t size, bool allowEmptyChecksum = false);
// Returns hexadecimal wire bytes from WinMX search-box notation.
std::string wpnSearchHashToNetwork(std::string_view displayHash);

} // namespace ironmx
