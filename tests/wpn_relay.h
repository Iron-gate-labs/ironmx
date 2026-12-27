#pragma once

// A loopback stand-in for one WinMX primary. It admits secondaries with the
// published login and relays the published search, browse, message and transfer
// frames between them. Test use only: it speaks to 127.0.0.1 and has no UDP.

#include "winmx_cipher.h"

#include <array>
#include <atomic>
#include <list>
#include <map>
#include <sstream>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

class Relay {
public:
    explicit Relay(std::uint16_t port = 0)
    {
        listener = ::socket(AF_INET, SOCK_STREAM, 0);
        int yes = 1;
        ::setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes);
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_port = htons(port);
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t size = sizeof address;
        if (::bind(listener, reinterpret_cast<sockaddr *>(&address), sizeof address) || ::listen(listener, 8) ||
            ::getsockname(listener, reinterpret_cast<sockaddr *>(&address), &size))
            throw std::runtime_error("Relay could not listen");
        number = ntohs(address.sin_port);
        acceptor = std::thread([this] {
            for (;;) {
                const int socket = ::accept(listener, nullptr, nullptr);
                if (socket < 0)
                    return;
                std::lock_guard lock(mutex);
                clients.emplace_back();
                auto &client = clients.back();
                client.socket = socket;
                client.id = static_cast<unsigned>(clients.size());
                client.worker = std::thread([this, &client] {
                    try { serve(client); } catch (const std::exception &) {}
                    std::lock_guard guard(mutex);
                    client.online = false;
                });
            }
        });
    }

    ~Relay()
    {
        ::shutdown(listener, SHUT_RDWR);
        acceptor.join();
        ::close(listener);
        for (auto &client : clients)
            ::shutdown(client.socket, SHUT_RDWR);
        for (auto &client : clients) {
            client.worker.join();
            ::close(client.socket);
        }
    }

    struct Room { std::string token; unsigned users, capacity; std::string topic; };
    std::vector<Room> rooms; // Set before anybody connects.

    std::uint16_t port() const { return number; }
    std::string address() const
    {
        const unsigned port = number;
        char text[16];
        std::snprintf(text, sizeof text, "0100007F%04X", port);
        return text;
    }

    std::string status(const std::string &prefix)
    {
        std::lock_guard lock(mutex);
        std::string found;
        for (const auto &client : clients)
            if (client.name.rfind(prefix, 0) == 0)
                found = client.status;
        return found;
    }

    unsigned shares(const std::string &prefix)
    {
        std::lock_guard lock(mutex);
        unsigned count = 0;
        for (const auto &client : clients)
            if (client.online && client.name.rfind(prefix, 0) == 0)
                count += static_cast<unsigned>(client.files.size());
        return count;
    }

    // The network sends "start upload" (0x1fd6) only after a downloader asked for a push.
    // WinPy 0.1 serves nobody without it, so tests with that program get it every time.
    bool startsUploads = false;

    // Close every connection, as when a primary goes away.
    void drop()
    {
        std::lock_guard lock(mutex);
        for (auto &client : clients)
            ::shutdown(client.socket, SHUT_RDWR);
    }

private:
    struct File { std::string hash; std::uint32_t size; std::string media; };
    struct Client {
        int socket = -1;
        unsigned id = 0;
        bool online = false;
        std::string name, status;
        std::uint16_t line = 0, port = 0;
        std::map<std::string, File> files;
        ironmx::winmx_cipher::Keys keys{};
        std::thread worker;
    };

    int listener = -1;
    std::uint16_t number = 0;
    std::thread acceptor;
    std::mutex mutex;
    std::list<Client> clients;

    static std::string le(std::uint32_t value, unsigned size)
    {
        std::string out;
        for (unsigned i = 0; i < size; ++i)
            out.push_back(static_cast<char>(value >> (8 * i)));
        return out;
    }
    static std::uint32_t number_(std::string &data, unsigned size)
    {
        std::uint32_t value = 0;
        for (unsigned i = 0; i < size; ++i)
            value |= static_cast<std::uint32_t>(static_cast<unsigned char>(data.at(i))) << (8 * i);
        data.erase(0, size);
        return value;
    }
    static std::string text(std::string &data)
    {
        const auto end = data.find('\0');
        const auto value = data.substr(0, end);
        data.erase(0, end == data.npos ? data.size() : end + 1);
        return value;
    }
    static void exact(int socket, char *data, std::size_t size)
    {
        while (size) {
            const auto got = ::recv(socket, data, size, 0);
            if (got <= 0)
                throw std::runtime_error("closed");
            data += got;
            size -= static_cast<std::size_t>(got);
        }
    }
    static void raw(int socket, const std::string &data)
    {
        if (::send(socket, data.data(), data.size(), MSG_NOSIGNAL) != static_cast<ssize_t>(data.size()))
            throw std::runtime_error("closed");
    }
    void send(Client &client, std::uint16_t type, const std::string &body)
    {
        auto frame = le(type, 2) + le(static_cast<std::uint32_t>(body.size()), 2) + body;
        ironmx::winmx_cipher::encrypt(frame.data(), frame.size(), client.keys.transmit);
        try { raw(client.socket, frame); } catch (const std::exception &) {}
    }
    std::string who(const Client &client) const { return "WinMX " + address() + '\0' + client.name + '\0'; }
    static std::string loop() { return std::string("\x7f\0\0\x01", 4); }

    void serve(Client &client)
    {
        namespace cipher = ironmx::winmx_cipher;
        raw(client.socket, "1");
        cipher::Block block{};
        exact(client.socket, reinterpret_cast<char *>(block.data()), block.size());
        if (!cipher::isBlock(block, cipher::Role::SecondaryClient))
            throw std::runtime_error("Not a secondary");
        cipher::makeBlock(block, cipher::Role::SecondaryServer);
        client.keys = cipher::secondaryServerKeys(block);
        raw(client.socket, std::string(reinterpret_cast<char *>(block.data()), block.size()));
        for (;;) {
            std::string header(4, '\0');
            exact(client.socket, header.data(), header.size());
            cipher::decrypt(header.data(), header.size(), client.keys.receive);
            const auto type = static_cast<std::uint16_t>(number_(header, 2));
            std::string body(number_(header, 2), '\0');
            exact(client.socket, body.data(), body.size());
            cipher::decrypt(body.data(), body.size(), client.keys.receive);
            std::lock_guard lock(mutex);
            packet(client, type, std::move(body));
        }
    }

    // As on the network: every word, in any letter case.
    static bool matches(const std::string &path, const std::string &words)
    {
        const auto fold = [](std::string value) {
            for (auto &c : value)
                if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
            return value;
        };
        const auto name = fold(path);
        std::istringstream input(fold(words));
        for (std::string word; input >> word;)
            if (name.find(word) == name.npos)
                return false;
        return true;
    }

    Client *named(const std::string &name)
    {
        for (auto &client : clients)
            if (client.online && client.name == name)
                return &client;
        return nullptr;
    }

    void hit(Client &to, std::uint32_t search, const Client &owner, const std::string &path, const File &file)
    {
        send(to, 0x177a, le(search, 4) + loop() + le(number, 2) + std::string(5, '\0') + path + '\0' + file.hash +
             le(file.size, 4) + file.media + static_cast<char>(owner.line) + loop() + owner.name + '\0' + owner.status + '\0');
    }

    void packet(Client &from, std::uint16_t type, std::string body)
    {
        switch (type) {
        case 0x03e9:
            from.name = text(body);
            from.line = static_cast<std::uint16_t>(number_(body, 2));
            from.port = static_cast<std::uint16_t>(number_(body, 2));
            send(from, 0x0460, le(from.id, 2));
            break;
        case 0x0384: from.status = body; break;
        case 0x038d:
            from.name = text(body);
            from.online = true;
            break;
        case 0x0fa1: {
            const auto name = text(body);
            const auto hash = body.substr(0, 20);
            body.erase(0, 20);
            const auto size = number_(body, 4);
            from.files[name] = {hash, size, body.size() == 10 && body != le(24, 2) + le(16000, 4) + le(600, 4) ? "\x0b\x4d" + body : std::string(1, '\0')};
            break;
        }
        case 0x238d:
            for (const auto &room : rooms)
                send(from, 0x238e, le(room.users, 4) + le(room.capacity, 4) + room.token + '\0' + room.topic + '\0');
            break;
        case 0x0fa2: from.files.erase(text(body)); break;
        case 0x1771: case 0x1772: {
            const auto id = number_(body, 4);
            const auto wanted = type == 0x1771 ? body.substr(4, body.find('\0', 4) - 4) : body.substr(4, 16);
            for (const auto &client : clients)
                if (client.online && &client != &from)
                    for (const auto &[path, file] : client.files)
                        if (type == 0x1771 ? matches(path, wanted) : file.hash.compare(0, 16, wanted) == 0)
                            hit(from, id, client, path, file);
            break;
        }
        case 0x1b59: {
            text(body);
            if (auto *target = named(text(body))) {
                for (const auto &[path, file] : target->files)
                    send(from, 0x1bbc, who(*target) + path + '\0' + file.hash + le(file.size, 4) + file.media);
                send(from, 0x1bc6, {});
            } else {
                send(from, 0x1bd0, {});
            }
            break;
        }
        case 0x1389: {
            text(body);
            if (auto *target = named(text(body)))
                send(from, 0x138a, who(*target) + le(target->line, 2) + le(90, 4) +
                     le(static_cast<std::uint32_t>(target->files.size()), 2) + target->status + '\0');
            break;
        }
        case 0x13ec: {
            text(body);
            if (auto *target = named(text(body)))
                send(*target, 0x13f6, std::string("message-id-1") + who(from) + body);
            break;
        }
        case 0x1f41: case 0x1f4a: case 0x1f5e: case 0x1f54: case 0x1f68: {
            text(body);
            const auto user = text(body);
            const auto file = text(body);
            auto *to = named(user);
            if (!to) {
                if (type == 0x1f41)
                    send(from, 0x1fa4, "WinMX " + address() + '\0' + user + '\0' + file + '\0' + "File/User unavailable" + '\0');
                break;
            }
            if (type == 0x1f41)
                send(*to, 0x1fb8, who(from) + file + '\0' + le(from.line, 2) + body.substr(0, 1));
            else if (type == 0x1f4a)
                send(*to, 0x1fd6, to->name + '\0' + who(from) + file + '\0' + loop() + le(from.port, 2));
            else if (type == 0x1f5e)
                send(*to, 0x1fcc, who(from) + file + '\0' + body.substr(0, 4));
            else if (type == 0x1f54)
                send(*to, 0x1fa4, who(from) + file + '\0' + (body.at(2) == 2 ?
                     "Busy (" + std::to_string(static_cast<unsigned char>(body.at(0))) + " Users in Queue)" :
                     std::string("File unavailable")) + '\0');
            else {
                send(*to, 0x1fc2, to->name + '\0' + who(from) + file + '\0' + loop() + le(from.port, 2));
                if (startsUploads && from.port)
                    send(from, 0x1fd6, from.name + '\0' + who(*to) + file + '\0' + loop() + le(to->port, 2));
            }
            break;
        }
        default: break;
        }
    }
};
