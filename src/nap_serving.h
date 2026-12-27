#pragma once

#include "ironmx/data_port.h"
#include "ironmx/opennap.h"
#include "ironmx/share_library.h"
#include "tcp_stream.h"

#include <chrono>
#include <functional>
#include <memory>

namespace ironmx {

struct NapDataRequest {
    std::string nickname;
    std::string file;
    std::uint64_t number = 0;
};

void readNapDataRequest(asio::io_context &io, std::shared_ptr<net::TcpStream> socket,
                        bool numberOnly, std::chrono::milliseconds timeout,
                        std::function<void(std::optional<NapDataRequest>)> done);

class NapServing final {
public:
    using WireSend = std::function<void(std::uint16_t, std::string)>;

    NapServing(asio::io_context &io, WireSend wire, std::function<void(NapEvent)> events);
    ~NapServing();
    // Null when nobody can connect to us. Uploads then dial out on request.
    void setPort(std::shared_ptr<DataPort> port);
    // Announces the first of these files, and withdraws the ones that are not among them.
    bool publish(std::vector<SharedFile> files, std::uint64_t largest = openNapSizeLimit);
    // The server said how many files one user may share.
    void setMost(std::size_t files);
    std::size_t announced() const;
    void unpublish();
    void setLimits(const TransferPreferences &limits);
    void offer(std::string peer, std::string path, std::string ip = {}, unsigned port = 0);
    void startUpload(std::uint64_t transferId);
    void cancelUpload(std::uint64_t transferId = 0);
    void setIdentity(std::string username, std::chrono::milliseconds timeout);

private:
    struct Impl;
    std::shared_ptr<Impl> impl;
};

} // namespace ironmx
