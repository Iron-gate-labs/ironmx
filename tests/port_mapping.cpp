// ironmx-port-mapping-test TAG TCP UDP
// Prints each change of the port mapper and of the listener. Commands on standard
// input: "want TCP UDP" and "quit". The end of the input leaves without cleaning up.
#include "ironmx/data_port.h"
#include "ironmx/port_mapper.h"

#include <chrono>
#include <cstdlib>
#include <iostream>
#include <poll.h>
#include <sstream>
#include <unistd.h>

using namespace ironmx;

int main(int argc, char **argv)
{
    if (argc != 4)
        return 2;
    const auto tcp = static_cast<std::uint16_t>(std::atoi(argv[2]));
    auto mapper = std::make_unique<PortMapper>(argv[1]);
    std::unique_ptr<DataPort> port;
    if (tcp)
        port = std::make_unique<DataPort>(tcp);
    mapper->want(tcp, static_cast<std::uint16_t>(std::atoi(argv[3])));
    std::string last, input;
    while (true) {
        const auto now = mapper->status();
        static const char *states[] = {"disabled", "searching", "active", "unavailable"}, *outsides[] = {"unknown", "public", "second-router", "provider"};
        if (port && now.state != PortMapper::State::Searching)
            port->advertise(now.tcp, now.address);
        std::ostringstream text;
        text << states[static_cast<int>(now.state)] << " method=" << now.method << " tcp=" << now.tcp << " udp=" << now.udp << " address=" << now.address
             << " outside=" << outsides[static_cast<int>(now.outside)] << " direct=" << now.direct << " reached=" << (port && port->reached())
             << " detail=" << now.detail;
        if (text.str() != last)
            std::cout << (last = text.str()) << std::endl;
        pollfd in{0, POLLIN, 0};
        if (::poll(&in, 1, 50) <= 0)
            continue;
        char data[256];
        const auto count = ::read(0, data, sizeof data);
        if (count <= 0)
            std::_Exit(3);
        input.append(data, static_cast<std::size_t>(count));
        for (std::size_t end; (end = input.find('\n')) != input.npos; input.erase(0, end + 1)) {
            std::istringstream words(input.substr(0, end));
            std::string word;
            unsigned first = 0, second = 0;
            words >> word >> first >> second;
            if (word == "want")
                mapper->want(static_cast<std::uint16_t>(first), static_cast<std::uint16_t>(second));
            if (word == "quit") {
                const auto begin = std::chrono::steady_clock::now();
                mapper.reset();
                std::cout << "closed after " << std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - begin).count() << " ms" << std::endl;
                return 0;
            }
        }
    }
}
