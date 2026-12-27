#pragma once

#include "ironmx/wpn_blocklist.h"

#include <atomic>

// Desktop only. Fetch the published snapshot after explicit user consent.
ironmx::WpnBlocklist communityRules(const std::atomic_bool &cancel);
