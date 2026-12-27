#include "tcp_stream.h"
#include "ironmx/test_network.h"

#include <asio/connect.hpp>
#include <asio/post.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/read.hpp>
#include <asio/write.hpp>
#include <vector>

namespace ironmx::net {
bool publicV4(std::string_view host)
{
    std::error_code error;
    const auto address = asio::ip::make_address_v4(host, error);
    if (error || address.to_string() != host)
        return false;
    if (const auto *network = TestNetwork::current()) // Then nothing else exists.
        return network->contains(address.to_uint());
    const auto bytes = address.to_bytes();
    const auto a = bytes[0], b = bytes[1], c = bytes[2];
    return a > 0 && a < 224 && a != 10 && a != 127 &&
           !(a == 100 && b >= 64 && b <= 127) && !(a == 169 && b == 254) &&
           !(a == 172 && b >= 16 && b <= 31) && !(a == 192 && (b == 168 || (b == 0 && c <= 2) || (b == 88 && c == 99))) &&
           !(a == 198 && (b == 18 || b == 19 || (b == 51 && c == 100))) &&
           !(a == 203 && b == 0 && c == 113);
}

namespace {

using asio::ip::tcp;
class AsioStream final : public TcpStream, public std::enable_shared_from_this<AsioStream> {
public:
    explicit AsioStream(asio::io_context &ctx) : resolver(ctx), socket(ctx) {}
    AsioStream(asio::io_context &ctx, tcp::socket accepted) : resolver(ctx), socket(std::move(accepted)) { hurry(); }

    void dial(std::string host, unsigned port, bool restricted,
              std::function<void(std::error_code)> done) override
    {
        // Loopback-only operations neither resolve external names nor dial
        // addresses that could route to outside peers.
        if (restricted) {
            if (host == "localhost")
                host = "127.0.0.1";
            std::error_code error;
            const auto address = asio::ip::make_address(host, error);
            if (error || !address.is_loopback()) {
                asio::post(socket.get_executor(), [done = std::move(done)] {
                    done(std::make_error_code(std::errc::permission_denied));
                });
                return;
            }
            dialNumeric(address, static_cast<std::uint16_t>(port), std::move(done));
            return;
        }
        resolver.async_resolve(host, std::to_string(port),
            [self = shared_from_this(), done = std::move(done)]
            (std::error_code error, const tcp::resolver::results_type &addresses) {
                if (error || self->closed) {
                    done(error ? error : asio::error::operation_aborted);
                    return;
                }
                asio::async_connect(self->socket, addresses,
                    [self](const std::error_code &, const tcp::endpoint &) { return !self->closed; },
                    [self, done](std::error_code result, const tcp::endpoint &) {
                        self->hurry();
                        done(result);
                    });
            });
    }

    void dialNumeric(const asio::ip::address &address, std::uint16_t port,
                     std::function<void(std::error_code)> done) override
    {
        socket.async_connect(tcp::endpoint(address, port),
            [self = shared_from_this(), done = std::move(done)](std::error_code error) {
                self->hurry();
                done(error);
            });
    }

    void read(char *data, std::size_t length, bool exact, Completion done) override
    {
        auto handler = [self = shared_from_this(), done = std::move(done)]
                       (std::error_code error, std::size_t count) { done(error, count); };
        if (exact)
            asio::async_read(socket, asio::buffer(data, length), std::move(handler));
        else
            socket.async_read_some(asio::buffer(data, length), std::move(handler));
    }

    void write(std::string bytes, Completion done) override
    {
        auto data = std::make_shared<std::string>(std::move(bytes));
        asio::async_write(socket, asio::buffer(*data),
            [self = shared_from_this(), data, done = std::move(done)]
            (std::error_code error, std::size_t count) { done(error, count); });
    }

    void cancelIO() override
    {
        std::error_code ignored;
        socket.cancel(ignored);
    }

    void close() override
    {
        closed = true;
        resolver.cancel();
        std::error_code ignored;
        socket.close(ignored);
    }

    bool readable() const override
    {
        std::error_code error;
        return socket.available(error) > 0 || error;
    }

    bool loopback() const override
    {
        std::error_code error;
        const auto endpoint = socket.remote_endpoint(error);
        return !error && endpoint.address().is_loopback();
    }

private:
    // Small requests must not wait for the answer to an earlier packet.
    void hurry()
    {
        std::error_code ignored;
        socket.set_option(tcp::no_delay(true), ignored);
    }

    tcp::resolver resolver;
    tcp::socket socket;
    bool closed = false;
};

} // namespace

std::shared_ptr<TcpStream> makeTcpStream(asio::io_context &context)
{
    return std::make_shared<AsioStream>(context);
}

std::shared_ptr<TcpStream> adoptNativeSocket(asio::io_context &context, NativeSocket native)
{
    tcp::socket socket(context);
    std::error_code error;
    socket.assign(tcp::v4(), static_cast<tcp::socket::native_handle_type>(native), error);
    if (error) {
        closeNativeSocket(native);
        return {};
    }
    return adoptTcpStream(context, std::move(socket));
}

std::shared_ptr<TcpStream> adoptTcpStream(asio::io_context &context, tcp::socket socket)
{
    return std::make_shared<AsioStream>(context, std::move(socket));
}

} // namespace ironmx::net
