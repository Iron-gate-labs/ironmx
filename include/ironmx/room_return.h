#pragma once

#include "ironmx/winmx_chat.h"

#include <chrono>
#include <optional>
#include <set>
#include <string>

namespace ironmx {

// When to go back to a channel after the connection ended, and how far to follow redirects.
// It holds no connection and no clock of its own.
class RoomReturn {
public:
    using Time = std::chrono::steady_clock::time_point;
    using Seconds = std::chrono::seconds;
    static constexpr unsigned most = 6;    // Attempts, over some eight minutes.
    static constexpr unsigned mostHops = 3;

    enum class Hop { Go, Loop, TooMany };

    void begin(const std::string &room); // The user joins.
    Hop redirect(const std::string &room, Time now);
    void entered(Time now);
    // "removed": the host said that we were kicked or banned. "spoke": we wrote something just before.
    // Seconds to wait before the next attempt. Nothing if there should be none.
    std::optional<Seconds> ended(RoomEnd end, bool removed, bool spoke, Time now);
    unsigned attempt() const { return attempts; }

private:
    std::set<std::string> visited;
    unsigned hops = 0, attempts = 0;
    bool here = false, ever = false;
    RoomEnd cause = RoomEnd::None; // What ended the last stay in the channel.
    Time since{};
};

// Whether a line of the host says that this user was kicked or banned.
bool tellsRemoval(const std::string &line, const std::string &user);

} // namespace ironmx
