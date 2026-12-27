#pragma once

#include "ironmx/protocol_adapter.h"

#include <array>
#include <optional>
#include <memory>
#include <string_view>

namespace ironmx {

enum class LegacyWire { OpenNap, Wpn };
inline constexpr std::size_t openNapFrameLimit = 2048;
inline constexpr std::size_t wpnFrameLimit = 65535;

struct FrameHeader {
    std::uint16_t type;
    std::uint16_t length;
};

std::optional<FrameHeader> decodeHeader(LegacyWire wire, const std::array<char, 4> &bytes);
std::optional<std::string> encodeFrame(LegacyWire wire, std::uint16_t type, std::string_view payload);

enum class WinMxChatGeneration { V331, V353 };
class WpnBlocklist;
struct WinMxRoomEndpoint {
    Endpoint endpoint;
    std::string room;
    WinMxChatGeneration generation = WinMxChatGeneration::V331;
    // Transient directory context. Never restored from a saved favourite.
    std::shared_ptr<const WpnBlocklist> communityRules;
    std::string assignedName;
    Endpoint primary;
    std::uint16_t lineType = 0;
    std::uint32_t sharedFiles = 0; // Count reported to the room roster.
    // Set only for a desktop join that is following a 0x0190 redirect.
    // Favourites do not store it, and a normal join leaves it false.
    bool arrivedByRedirect = false;
    std::string redirectedFrom; // The channel that sent us. Hosts get it with 0x13EE.
};

enum class RoomResolve { Found, Offline, Blocked, Missing, Ambiguous };

struct ResolvedRoom {
    RoomResolve status = RoomResolve::Missing;
    std::optional<WinMxRoomEndpoint> room;
};

// Post-handshake contracts only. No listener or key negotiation is supplied.
template <WinMxChatGeneration Generation>
class WinMxChatAdapter : public RoomsCapability, public ChatCapability {
public:
    static constexpr auto generation = Generation;
    virtual bool connectRoom(const WinMxRoomEndpoint &room) = 0;
};
using WinMx331ChatAdapter = WinMxChatAdapter<WinMxChatGeneration::V331>;
using WinMx353ChatAdapter = WinMxChatAdapter<WinMxChatGeneration::V353>;

} // namespace ironmx
