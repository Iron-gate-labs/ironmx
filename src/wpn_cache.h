#pragma once

#include "ironmx/wpn_secondary.h"

#include <array>

namespace ironmx {
using CacheState = std::array<unsigned char, 12>;
void cacheCipher(std::string &records, CacheState &state, bool encode);

// The start value and up to 20 records. Best places first, without duplicates.
std::vector<Endpoint> decodeWpnCache(std::string_view payload);
}
