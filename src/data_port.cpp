#include "ironmx/data_port.h"
#include "tcp_stream.h"

#include <asio.hpp>

#include <algorithm>
#include <atomic>
#include <map>
#include <mutex>
#include <set>
#include <stdexcept>
#include <thread>

#ifndef _WIN32
#include <unistd.h>
#endif

namespace ironmx {
namespace {

using asio::ip::tcp;
using namespace std::chrono_literals;

std::string lower(std::string value)
{
    for (auto &c : value)
        if (c >= 'A' && c <= 'Z')
            c += 'a' - 'A';
    return value;
}

struct Ticket {
    DataPort::Network network;
    DataPort::Direction direction;
    std::string user, file;
    DataPort::Claim claim;
};

bool open(tcp::acceptor &acceptor, std::uint16_t port, const asio::ip::address_v4 &address, std::error_code &error)
{
    acceptor.open(tcp::v4(), error);
    if (!error)
        acceptor.set_option(tcp::acceptor::reuse_address(true), error);
    if (!error)
        acceptor.bind({address, port}, error);
    if (!error)
        acceptor.listen(64, error);
    return !error;
}

} // namespace

void closeNativeSocket(NativeSocket socket)
{
#ifdef _WIN32
    ::closesocket(static_cast<SOCKET>(socket));
#else
    ::close(static_cast<int>(socket));
#endif
}

struct DataPort::Impl {
    asio::io_context io;
    asio::executor_work_guard<asio::io_context::executor_type> guard{asio::make_work_guard(io)};
    tcp::acceptor acceptor{io};
    asio::steady_timer pause{io};
    std::mutex mutex;
    std::map<std::uint64_t, Ticket> tickets;
    std::shared_ptr<const WpnBlocklist> rules;
    Sessions sessions;
    std::uint64_t next = 0;
    std::atomic<unsigned> greeting{0};
    bool loopback = false;
    std::uint16_t number = 0;
    std::atomic<std::uint16_t> announced{0};
    std::atomic<bool> reached{false};
    std::string ownAddress;
    std::thread worker;

    // One connection that has not yet named an expected transfer.
    struct Caller : std::enable_shared_from_this<Caller> {
        Caller(Impl &owner, tcp::socket accepted) : owner(owner), socket(std::move(accepted)), deadline(owner.io)
        {
            ++owner.greeting;
        }
        ~Caller() { --owner.greeting; }

        Impl &owner;
        tcp::socket socket;
        asio::steady_timer deadline;
        std::string text;
        char byte = 0;
        std::uint64_t matched = 0;

        void start()
        {
            deadline.expires_after(12s);
            deadline.async_wait([self = shared_from_this()](std::error_code error) {
                if (!error)
                    self->drop();
            });
            asio::async_write(socket, asio::buffer("1", 1),
                [self = shared_from_this()](std::error_code error, std::size_t) {
                    if (error)
                        self->drop();
                    else
                        self->read();
                });
        }

        void drop()
        {
            deadline.cancel();
            std::error_code ignored;
            socket.close(ignored);
        }

        // One byte at a time, so nothing after the request is consumed.
        void read()
        {
            asio::async_read(socket, asio::buffer(&byte, 1),
                [self = shared_from_this()](std::error_code error, std::size_t) {
                    if (error) {
                        self->drop();
                        return;
                    }
                    self->text.push_back(self->byte);
                    if (self->accept())
                        self->read();
                });
        }

        bool accept()
        {
            static constexpr std::string_view get = "GET", send = "SEND";
            const auto head = std::string_view(text).substr(0, 4);
            const bool isGet = head.substr(0, 3) == get.substr(0, std::min<std::size_t>(3, head.size()));
            const bool isSend = head == send.substr(0, head.size());
            if (!isGet && !isSend && text.size() < 16) {
                block();
                return false;
            }
            if ((!isGet && !isSend) || text.size() > 2300) {
                drop();
                return false;
            }
            if (matched)
                return finish();
            const auto open = text.find('"');
            if (open == text.npos || text.size() < open + 2 || text.back() != '"')
                return true;
            const std::size_t prefix = isGet ? 3 : 4;
            if (open <= prefix + 1 || text[open - 1] != ' ') {
                drop();
                return false;
            }
            auto user = text.substr(prefix, open - 1 - prefix);
            if (user.size() > 2 && user.front() == '"' && user.back() == '"')
                user = user.substr(1, user.size() - 2);
            const auto file = text.substr(open + 1, text.size() - open - 2);
            std::lock_guard lock(owner.mutex);
            for (const auto &[id, ticket] : owner.tickets)
                if (ticket.direction == (isGet ? Direction::Get : Direction::Send) &&
                    ticket.file == file && lower(ticket.user) == lower(user)) {
                    matched = id;
                    quoteEnd = text.size();
                    const bool complete = ticket.network == Network::WinMx && !isGet;
                    if (complete)
                        break;
                    return true;
                }
            if (matched) {
                asio::post(owner.io, [self = shared_from_this()] { self->claim(); });
                return false;
            }
            drop();
            return false;
        }

        // Not a request for a file, so it can only be a key block.
        void block()
        {
            {
                std::lock_guard lock(owner.mutex);
                if (!owner.sessions) {
                    drop();
                    return;
                }
            }
            const auto have = text.size();
            text.resize(16);
            asio::async_read(socket, asio::buffer(text.data() + have, 16 - have),
                [self = shared_from_this()](std::error_code error, std::size_t) {
                    self->deadline.cancel();
                    const auto remote = error ? tcp::endpoint{} : self->socket.remote_endpoint(error);
                    std::lock_guard lock(self->owner.mutex);
                    if (error || !self->owner.sessions) {
                        self->drop();
                        return;
                    }
                    Block bytes;
                    std::copy(self->text.begin(), self->text.end(), bytes.begin());
                    const auto native = self->socket.release(error);
                    if (!error)
                        self->owner.sessions(static_cast<NativeSocket>(native), bytes, remote.address().to_string());
                });
        }

        std::size_t quoteEnd = 0;

        bool finish()
        {
            const auto rest = std::string_view(text).substr(quoteEnd);
            bool openNap = false;
            {
                std::lock_guard lock(owner.mutex);
                const auto found = owner.tickets.find(matched);
                if (found == owner.tickets.end()) {
                    drop();
                    return false;
                }
                openNap = found->second.network == Network::OpenNap;
            }
            if (rest.front() != ' ' || (!openNap && rest.size() == 2 && rest[1] != 'M')) {
                drop();
                return false;
            }
            if (!openNap && rest.size() < 2)
                return true;
            claim();
            return false;
        }

        void claim()
        {
            deadline.cancel();
            std::lock_guard lock(owner.mutex);
            const auto found = owner.tickets.find(matched);
            std::error_code error;
            if (found == owner.tickets.end()) {
                socket.close(error);
                return;
            }
            const auto claim = std::move(found->second.claim);
            owner.tickets.erase(found);
            const auto native = socket.release(error);
            if (!error)
                claim(static_cast<NativeSocket>(native));
        }
    };

    void accept()
    {
        acceptor.async_accept([this](std::error_code error, tcp::socket socket) {
            if (error == asio::error::operation_aborted || !acceptor.is_open())
                return;
            if (error) {
                // Out of descriptors, for example. Try again shortly.
                pause.expires_after(500ms);
                pause.async_wait([this](std::error_code stopped) {
                    if (!stopped)
                        accept();
                });
                return;
            }
            std::error_code ignored;
            const auto remote = socket.remote_endpoint(ignored).address();
            if (!ignored && !loopback && remote.is_v4() && net::publicV4(remote.to_string())) {
                std::lock_guard lock(mutex); // Our own address would only show that the router loops back.
                if (remote.to_string() != ownAddress && !local(remote))
                    reached = true;
            }
            if (!ignored && greeting < 32 && remote.is_v4() && allowed(remote.to_v4()))
                std::make_shared<Caller>(*this, std::move(socket))->start();
            accept();
        });
    }

    // An address of this computer itself.
    bool local(const asio::ip::address &address)
    {
        tcp::acceptor probe(io);
        std::error_code error;
        probe.open(tcp::v4(), error);
        if (!error)
            probe.bind({address, 0}, error);
        return !error;
    }

    bool allowed(const asio::ip::address_v4 &remote)
    {
        std::lock_guard lock(mutex);
        return loopback ? remote.is_loopback() :
               net::publicV4(remote.to_string()) && !(rules && rules->contains(remote.to_string()));
    }
};

DataPort::DataPort(std::uint16_t port, bool loopbackOnly, const std::string &address) : impl(std::make_unique<Impl>())
{
    std::error_code error;
    if (!open(impl->acceptor, port, loopbackOnly ? asio::ip::address_v4::loopback() :
              address.empty() ? asio::ip::address_v4::any() : asio::ip::make_address_v4(address), error))
        throw std::runtime_error("TCP port " + std::to_string(port) + " could not be opened: " + error.message());
    impl->loopback = loopbackOnly;
    impl->number = impl->acceptor.local_endpoint().port();
    impl->announced = impl->number;
    impl->accept();
    impl->worker = std::thread([p = impl.get()] { p->io.run(); });
}

DataPort::~DataPort()
{
    impl->io.stop();
    impl->worker.join();
}

std::uint16_t DataPort::port() const { return impl->number; }

void DataPort::advertise(std::uint16_t port, const std::string &ownAddress)
{
    std::lock_guard lock(impl->mutex);
    impl->announced = port;
    impl->ownAddress = ownAddress;
}

std::uint16_t DataPort::advertised() const { return impl->announced; }
bool DataPort::reached() const { return impl->reached; }
void DataPort::doubt() { impl->reached = false; }

void DataPort::setSessions(Sessions receiver)
{
    std::lock_guard lock(impl->mutex);
    impl->sessions = std::move(receiver);
}

void DataPort::setRules(std::shared_ptr<const WpnBlocklist> rules)
{
    std::lock_guard lock(impl->mutex);
    impl->rules = std::move(rules);
}

std::uint64_t DataPort::expect(Network network, Direction direction, std::string user, std::string file, Claim claim)
{
    std::lock_guard lock(impl->mutex);
    impl->tickets.emplace(++impl->next, Ticket{network, direction, std::move(user), std::move(file), std::move(claim)});
    return impl->next;
}

void DataPort::forget(std::uint64_t ticket)
{
    std::lock_guard lock(impl->mutex);
    impl->tickets.erase(ticket);
}

bool DataPort::available(std::uint16_t port, std::string &problem, bool udp)
{
    asio::io_context io;
    tcp::acceptor acceptor(io);
    std::error_code error;
    if (udp) {
        asio::ip::udp::socket socket(io);
        socket.open(asio::ip::udp::v4(), error);
        if (!error)
            socket.bind({asio::ip::address_v4::any(), port}, error);
        problem = error ? error.message() : std::string{};
        return !error;
    }
    if (open(acceptor, port, asio::ip::address_v4::any(), error))
        return true;
    problem = error.message();
    return false;
}

} // namespace ironmx
