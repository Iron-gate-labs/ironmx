#include "ironmx/nap_probe.h"
#include "tcp_stream.h"

#include <asio/steady_timer.hpp>
#include <chrono>

namespace ironmx {

NapProbeResult probeOpenNapTcp(const Endpoint &endpoint, bool loopbackOnly)
{
    using namespace std::chrono_literals;
    if (endpoint.host.empty() || !endpoint.port)
        return {false, "Server has no dialable endpoint"};
    asio::io_context io;
    auto stream = net::makeTcpStream(io);
    asio::steady_timer deadline(io, 4s);
    NapProbeResult result;
    deadline.async_wait([&](std::error_code error) {
        if (!error) {
            result.detail = "TCP availability check timed out";
            stream->close();
            io.stop();
        }
    });
    stream->dial(endpoint.host, endpoint.port, loopbackOnly, [&](std::error_code error) {
        result = {!error, !error ? "TCP reachable; OpenNap login not verified" : "TCP check: " + error.message()};
        stream->close();
        io.stop();
    });
    io.run();
    return result;
}

}
