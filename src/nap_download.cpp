#include "nap_download.h"
#include "ironmx/traffic.h"

#include <asio/error.hpp>
#include <algorithm>
#include <stdexcept>

namespace ironmx {

NapDownload::NapDownload(asio::io_context &context, TransferEntry value,
                         std::chrono::milliseconds wait, Update report)
    : item(std::move(value)), tcp(net::makeTcpStream(context)), timer(context), pace(context),
      timeout(wait), update(std::move(report)), expectedSize(std::to_string(item.group.size))
{
}

NapDownload::~NapDownload()
{
    if (ownsLock) {
        std::error_code ignored;
        std::filesystem::remove(lock, ignored);
    }
}

void NapDownload::prepare(const std::function<bool()> &checkpointUnchanged)
{
    namespace fs = std::filesystem;
    destination = fs::u8path(item.group.destination);
    const auto &source = item.sources.front();
    initialPrefix = prefix = checkpoint = source.offset;
    if (!destination.is_absolute() || fs::exists(fs::symlink_status(destination)))
        throw std::runtime_error("Destination must be an unused absolute path");
    // The staging directory is on the destination filesystem so a completed
    // file can be published atomically without replacing an existing file.
    workDir = destination;
    workDir += fs::u8path(".ironmx-" + std::to_string(item.group.id));
    if (fs::is_symlink(fs::symlink_status(workDir)))
        throw std::runtime_error("Staging directory is a symbolic link");
    if (fs::create_directory(workDir)) {
#ifndef _WIN32
        fs::permissions(workDir, fs::perms::owner_all);
#endif
    }
    lock = workDir / "in-use";
    ownsLock = fs::create_directory(lock);
    if (!ownsLock)
        throw std::runtime_error("Staging directory is already in use");
    if (!checkpointUnchanged())
        throw std::runtime_error("Transfer changed in another process; reload and try again");
    part = workDir / "payload.partial";
    const auto partType = fs::symlink_status(part);
    if (fs::exists(partType)) {
        if (!fs::is_regular_file(partType) || fs::hard_link_count(part) != 1 || fs::file_size(part) < prefix)
            throw std::runtime_error("Partial file does not match its recorded checkpoint");
        fs::resize_file(part, prefix);
    } else if (prefix) {
        throw std::runtime_error("Recorded partial file is missing");
    }

    const auto overlapSize = std::min<std::uint64_t>(4096, prefix);
    cursor = prefix - overlapSize;
    if (overlapSize) {
        std::ifstream input(part, std::ios::binary);
        input.seekg(static_cast<std::streamoff>(cursor));
        overlap.resize(static_cast<std::size_t>(overlapSize));
        if (!input.read(overlap.data(), static_cast<std::streamsize>(overlap.size())))
            throw std::runtime_error("Could not read the resume overlap");
    }

    output.open(part, std::ios::binary | std::ios::app);
    if (!output)
        throw std::runtime_error("Could not open partial file");
}

void NapDownload::arm()
{
    timer.expires_after(timeout);
    timer.async_wait([self = shared_from_this()](std::error_code error) {
        if (!error)
            self->pause("Connection timed out");
    });
}

void NapDownload::waitForEndpoint()
{
    // The uploader may hold us in its own queue before it answers.
    timer.expires_after(std::max<std::chrono::milliseconds>(timeout, std::chrono::minutes(5)));
    timer.async_wait([self = shared_from_this()](std::error_code error) {
        if (!error)
            self->pause("Timed out (waiting for network reply)");
    });
}

void NapDownload::connect(const std::string &ip, unsigned port, const std::string &username)
{
    if (ended || !awaitingConnect)
        return;
    awaitingConnect = false;
    arm();
    tcp->dial(ip, port, ip.rfind("127.", 0) == 0, [self = shared_from_this(), username](std::error_code error) {
        if (self->ended)
            return;
        if (error) {
            self->pause(error == asio::error::connection_refused ? "Connection refused" :
                        "Could not connect to the remote user");
            return;
        }
        self->arm();
        self->tcp->read(self->buffer.data(), 1, true, [self, username](std::error_code result, std::size_t) {
            if (self->ended)
                return;
            if (result || self->buffer[0] != '1') {
                self->pause("Peer did not send the OpenNap data greeting");
                return;
            }
            self->arm();
            self->tcp->write("GET", [self, username](std::error_code sent, std::size_t) {
                if (self->ended)
                    return;
                if (sent) {
                    self->pause("Peer disconnected before file request");
                    return;
                }
                const auto &identity = self->item.sources.front().identity;
                self->tcp->write(username + " \"" + identity.remotePath + "\" " + std::to_string(self->cursor),
                    [self](std::error_code request, std::size_t) {
                        if (self->ended)
                            return;
                        if (request) {
                            self->pause("Could not send file request");
                            return;
                        }
                        self->tcp->read(self->buffer.data(), self->expectedSize.size(), true,
                            [self](std::error_code header, std::size_t) {
                                if (self->ended)
                                    return;
                                if (header || std::string_view(self->buffer.data(), self->expectedSize.size()) !=
                                                  self->expectedSize) {
                                    self->finish(TransferState::Mismatch, "Peer size differs from the selected result");
                                    return;
                                }
                                self->begin();
                            });
                    });
            });
        });
    });
}

bool NapDownload::acceptPush(std::shared_ptr<net::TcpStream> stream, std::uint64_t advertisedSize)
{
    if (ended || !awaitingConnect)
        return false;
    if (advertisedSize != item.group.size) {
        mismatch("Push peer size differs from the selected result");
        return false;
    }
    awaitingConnect = false;
    tcp = std::move(stream);
    arm();
    tcp->write(std::to_string(cursor), [self = shared_from_this()](std::error_code error, std::size_t) {
        if (self->ended)
            return;
        if (error)
            self->pause("Could not send the push offset");
        else
            self->begin();
    });
    return true;
}

void NapDownload::begin()
{
    started = lastUpdate = std::chrono::steady_clock::now();
    update(TransferState::Receiving, prefix, 0, "Receiving file");
    receive();
}

std::uint64_t NapDownload::speed() const
{
    if (started == std::chrono::steady_clock::time_point{})
        return 0;
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - started).count();
    return elapsed > 0 ? networkBytes * 1000 / static_cast<std::uint64_t>(elapsed) : 0;
}

void NapDownload::receive()
{
    const auto count = trafficChunk(false, static_cast<std::size_t>(item.group.size - cursor + 1));
    timer.cancel();
    pace.expires_after(trafficDelay(false, count));
    pace.async_wait([pending = shared_from_this(), count](std::error_code pacingError) {
        if (pacingError || pending->ended)
            return;
        pending->arm();
        pending->tcp->read(pending->buffer.data(), count, false,
        [self = pending](std::error_code error, std::size_t count) {
            if (self->ended)
                return;
            if (count > self->item.group.size - self->cursor) {
                self->prefix = self->initialPrefix;
                self->finish(TransferState::Mismatch, "Peer sent more bytes than advertised");
                return;
            }

            std::size_t index = 0;
            while (index < count && self->overlapRead < self->overlap.size()) {
                if (self->buffer[index++] != self->overlap[self->overlapRead++]) {
                    self->finish(TransferState::Mismatch, "Remote bytes differ from the saved partial file");
                    return;
                }
            }
            self->cursor += count;
            self->networkBytes += count;
            countTraffic(Traffic::OpenNapDownload, count);
            if (count != index) {
                self->output.write(self->buffer.data() + index, static_cast<std::streamsize>(count - index));
                if (!self->output) {
                    self->finish(TransferState::Failed, "Could not write partial file");
                    return;
                }
                self->prefix = self->cursor;
            }

            if (self->prefix - self->checkpoint >= 256 * 1024 ||
                std::chrono::steady_clock::now() - self->lastUpdate >= std::chrono::milliseconds(500)) {
                self->output.flush();
                if (!self->output) {
                    self->finish(TransferState::Failed, "Could not flush partial file");
                    return;
                }
                self->checkpoint = self->prefix;
                self->lastUpdate = std::chrono::steady_clock::now();
                self->update(TransferState::Receiving, self->prefix, self->speed(), "Receiving file");
            }
            if (error == asio::error::eof && self->cursor == self->item.group.size)
                self->publish();
            else if (!error && self->cursor == self->item.group.size)
                self->settle();
            else if (error)
                self->pause("Disconnected");
            else
                self->receive();
        });
    });
}

// Every byte is here. Give the peer a moment to close, or to send too much,
// but do not depend on it: some clients leave the connection open.
void NapDownload::settle()
{
    timer.expires_after(std::chrono::seconds(1));
    timer.async_wait([self = shared_from_this()](std::error_code error) {
        if (!error && !self->ended)
            self->publish();
    });
    tcp->read(buffer.data(), 1, false, [self = shared_from_this()](std::error_code error, std::size_t count) {
        if (self->ended)
            return;
        if (count) {
            self->prefix = self->initialPrefix;
            self->finish(TransferState::Mismatch, "Peer sent more bytes than advertised");
        } else if (error == asio::error::eof) {
            self->publish();
        }
    });
}

void NapDownload::publish()
{
    output.close();
    if (!output) {
        finish(TransferState::Failed, "Could not close the completed partial file");
        return;
    }
    std::error_code error;
    std::filesystem::create_hard_link(part, destination, error);
    if (error) {
        finish(TransferState::Failed, "Could not publish completed file without replacing an existing file");
        return;
    }
    finish(TransferState::Complete, "Completed");
    std::filesystem::remove(part, error);
    std::filesystem::remove(workDir, error);
}

void NapDownload::pause(std::string reason)
{
    finish(TransferState::Paused, std::move(reason));
}

void NapDownload::finish(TransferState state, std::string detail)
{
    if (ended)
        return;
    ended = true;
    tcp->close();
    timer.cancel();
    pace.cancel();
    if (output.is_open()) {
        output.close();
        if (!output) {
            state = TransferState::Failed;
            detail = "Partial file could not be closed";
            prefix = checkpoint;
        }
    }
    auto keepAlive = shared_from_this();
    auto report = std::move(update);
    report(state, prefix, speed(), std::move(detail));
    if (ownsLock) {
        std::error_code ignored;
        std::filesystem::remove(lock, ignored);
        ownsLock = false;
    }
}

} // namespace ironmx
