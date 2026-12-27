#pragma once

#include "ironmx/data_port.h"

#include <asio/io_context.hpp>
#include <asio/ip/tcp.hpp>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>

namespace ironmx::net {

// An address where another user can be: on the Internet, or in the test network in use.
bool publicV4(std::string_view host);

using Completion = std::function<void(std::error_code, std::size_t)>;

// Serial async byte stream. Caller keeps read buffers alive through completion.
class TcpStream {
public:
    virtual ~TcpStream() = default;
    virtual void dial(std::string host, unsigned port, bool loopbackOnly,
                      std::function<void(std::error_code)> completion) = 0;
    virtual void dialNumeric(const asio::ip::address &address, std::uint16_t port,
                             std::function<void(std::error_code)> completion) = 0;
    virtual void read(char *data, std::size_t length, bool exact, Completion completion) = 0;
    virtual void write(std::string bytes, Completion completion) = 0;
    virtual void cancelIO() = 0;
    virtual void close() = 0;
    virtual bool loopback() const = 0;
    virtual bool readable() const = 0; // Something has arrived. Does not wait.
};

std::shared_ptr<TcpStream> makeTcpStream(asio::io_context &context);
// Take over a connected descriptor from the data port. Null on failure, which closes it.
std::shared_ptr<TcpStream> adoptNativeSocket(asio::io_context &context, NativeSocket socket);
std::shared_ptr<TcpStream> adoptTcpStream(asio::io_context &context, asio::ip::tcp::socket socket);

} // namespace ironmx::net
