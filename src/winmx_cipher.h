#pragma once

#include <array>
#include <cstddef>

namespace ironmx::winmx_cipher {

enum class Role : unsigned char { LinkClient = 0x50, LinkServer = 0x51, SecondaryClient = 0x52, SecondaryServer = 0x53, Cache = 0x54, Client = 0x57, Server = 0x58 };
using Block = std::array<unsigned char, 16>;
using Key = std::array<unsigned char, 4>;
struct Keys {
    Key transmit, receive;
};

void makeBlock(Block &block, Role role);
bool isBlock(const Block &block, Role role);
Keys serverKeys(const Block &block);
Keys secondaryServerKeys(const Block &block);
Keys linkServerKeys(const Block &block); // Between two primary users.
void encrypt(char *data, std::size_t length, Key &state);
void decrypt(char *data, std::size_t length, Key &state);

} // namespace ironmx::winmx_cipher
