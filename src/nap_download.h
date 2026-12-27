#pragma once

#include "ironmx/opennap.h"
#include "tcp_stream.h"

#include <asio/steady_timer.hpp>
#include <array>
#include <fstream>

namespace ironmx {

class NapDownload : public std::enable_shared_from_this<NapDownload> {
public:
    using Update = std::function<void(TransferState, std::uint64_t, std::uint64_t, std::string)>;
    NapDownload(asio::io_context &context, TransferEntry item, std::chrono::milliseconds timeout,
                Update update);
    ~NapDownload();
    const TransferEntry &entry() const { return item; }
    void prepare(const std::function<bool()> &checkpointUnchanged);
    void waitForEndpoint();
    bool waiting() const { return awaitingConnect; }
    void connect(const std::string &ip, unsigned port, const std::string &username);
    void pause(std::string reason);
    void cancel() { finish(TransferState::Cancelled, "Download cancelled; partial retained"); }
    bool acceptPush(std::shared_ptr<net::TcpStream> stream, std::uint64_t advertisedSize);
    void mismatch(std::string reason) { finish(TransferState::Mismatch, std::move(reason)); }

private:
    void arm();
    void receive();
    void begin();
    std::uint64_t speed() const;
    void finish(TransferState state, std::string detail);
    void settle();
    void publish();

    TransferEntry item;
    std::shared_ptr<net::TcpStream> tcp;
    asio::steady_timer timer, pace;
    std::chrono::milliseconds timeout;
    Update update;
    std::filesystem::path destination, workDir, part, lock;
    std::string overlap, expectedSize;
    std::ofstream output;
    std::array<char, 16384> buffer{};
    std::uint64_t prefix = 0, cursor = 0, checkpoint = 0, initialPrefix = 0;
    std::size_t overlapRead = 0;
    std::uint64_t networkBytes = 0;
    std::chrono::steady_clock::time_point started, lastUpdate;
    bool ownsLock = false, ended = false, awaitingConnect = true;
};

} // namespace ironmx
