#pragma once

#include "ironmx/protocol_adapter.h"

namespace ironmx {

struct NapProbeResult {
    bool reached = false;
    std::string detail;
};

// Tests TCP reachability only. Sends no protocol bytes or credentials.
NapProbeResult probeOpenNapTcp(const Endpoint &endpoint, bool loopbackOnly = false);

}
