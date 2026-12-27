#include "ironmx/room_return.h"
#include "ironmx/chat_colours.h"

#include <algorithm>

namespace ironmx {
namespace {

using namespace std::chrono_literals;

std::string lower(std::string text)
{
    for (auto &c : text)
        if (c >= 'A' && c <= 'Z')
            c += 'a' - 'A';
    return text;
}

} // namespace

void RoomReturn::begin(const std::string &room)
{
    *this = {};
    visited.insert(lower(room));
}

RoomReturn::Hop RoomReturn::redirect(const std::string &room, Time now)
{
    // A channel may move again later. Only a quick chain is a loop.
    if (here && now - since >= 60s) {
        hops = 0;
        visited.erase(lower(room));
    }
    if (hops >= mostHops)
        return Hop::TooMany;
    if (!visited.insert(lower(room)).second)
        return Hop::Loop;
    ++hops;
    attempts = 0;
    here = ever = false;
    cause = RoomEnd::None;
    return Hop::Go;
}

void RoomReturn::entered(Time now)
{
    here = ever = true;
    since = now;
}

std::optional<RoomReturn::Seconds> RoomReturn::ended(RoomEnd end, bool removed, bool spoke, Time now)
{
    constexpr Seconds waits[most] = {5s, 15s, 30s, 60s, 120s, 240s};
    const bool was = std::exchange(here, false);
    if (was && now - since >= 120s)
        attempts = 0;
    if (!ever || removed || end == RoomEnd::Left)
        return {};
    if (was) {
        // Hosts end a connection in the same way when they stop and when they remove somebody.
        // Right after a line of ours, or soon after we came back, the second is likely.
        if (end == RoomEnd::Closed && (spoke || (attempts && now - since < 30s)))
            return {};
        cause = end;
    } else if (end == RoomEnd::Refused && cause == RoomEnd::Closed) {
        return {}; // It put us out and does not let us in. After a broken line it may only be our old connection that still holds the name.
    }
    if (attempts >= most)
        return {};
    return waits[attempts++];
}

bool tellsRemoval(const std::string &line, const std::string &user)
{
    const auto text = lower(plainChat(line));
    auto who = lower(plainChat(user));
    if (who.size() > 6 && who[who.size() - 6] == '_') // Hosts often show the name without its number.
        who.resize(who.size() - 6);
    if (who.empty())
        return false;
    const bool about = text.find(who) != text.npos || text.rfind("you ", 0) == 0 || text.find(" you ") != text.npos;
    return about && (text.find("kick") != text.npos || text.find("banned") != text.npos);
}

} // namespace ironmx
