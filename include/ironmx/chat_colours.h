#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ironmx {

// WinMX 3.53 chat formatting. The wire form is byte 0x03 followed by one index
// byte. People and room servers also type the same index in decimal as #cN#.
// Only colour is documented. There is no bold, underline or font code.
enum ChatColour : int {
    ChatInherit = -1,
    ChatText = 1, ChatName = 2, ChatAction = 3, ChatEntered = 4, ChatLeft = 5,
    ChatMotd = 6, ChatTopic = 7, ChatServer = 8, ChatMuted = 9
};

struct ChatRun {
    int colour = ChatInherit; // A documented index, or ChatInherit.
    std::string text;         // Undecoded wire bytes without control characters.
};

// The documented RGB value (0xRRGGBB) for an index, or nothing.
std::optional<std::uint32_t> chatColourValue(int index);

// Split formatted text. An unknown index keeps the current colour. A malformed
// #cN# sequence stays in the text as typed. Never throws on hostile input.
std::vector<ChatRun> chatRuns(std::string_view text, int initial = ChatInherit);
std::string plainChat(std::string_view text);

// Keep colour pairs, turn every other control byte into a space.
std::string cleanChat(std::string_view raw);

// UTF-8 to the Windows-1252 bytes legacy peers use. Text that is not UTF-8 is
// returned as is. A character Windows-1252 lacks becomes a question mark.
std::string legacyWire(std::string_view text);

} // namespace ironmx
