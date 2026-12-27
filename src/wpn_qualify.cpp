#include "ironmx/wpn_secondary.h"

#include <chrono>
#include <csignal>
#include <iostream>
#include <fstream>
#include <thread>

namespace {
volatile std::sig_atomic_t interrupted = 0;
void interrupt(int) { interrupted = 1; }
}

int main(int argc, char **argv)
{
    using ironmx::SecondaryStats;
    using namespace std::chrono_literals;
    const bool inspect = argc >= 4 && std::string_view(argv[3]) == "--cache-only";
    const auto mode = argc >= 5 && !inspect ? std::string_view(argv[4]) : std::string_view{};
    const unsigned offerLimit = mode == "--three-offers" ? 3 : mode == "--one-offer" ? 1 : 0;
    const int required = inspect ? 5 : 6;
    if ((offerLimit && argc != required + 2) || (argc != required && argc != required + 2) || std::string_view(argv[1]) != "--public-network" ||
        std::string_view(argv[2]) != "--allow-legacy-cipher" ||
        (argc == required + 2 && std::string_view(argv[required]) != "--blocklist")) {
        std::cerr << "Usage: ironmx-wpn-qualify --public-network --allow-legacy-cipher "
                     "CACHE_IP:PORT PEER_IP:PORT NICK [--blocklist FILE]\n"
                     "   or: ironmx-wpn-qualify --public-network --allow-legacy-cipher "
                     "CACHE_IP:PORT (--one-offer|--three-offers) NICK --blocklist FILE\n"
                     "   or: ironmx-wpn-qualify --public-network --allow-legacy-cipher "
                     "--cache-only CACHE_IP:PORT[,CACHE_IP:PORT...] [--blocklist FILE]\n";
        return 2;
    }
    const auto cache = ironmx::parseWpnCaches(argv[inspect ? 4 : 3]);
    const auto peer = inspect || offerLimit ? std::nullopt : ironmx::parseWpnCaches(argv[4]);
    if (!cache || cache->size() > (inspect ? 3u : 1u) || (!inspect && !offerLimit && (!peer || peer->size() != 1))) {
        std::cerr << "Supply up to three approved IPv4 caches for inspection or one cache and one peer for login.\n";
        return 2;
    }
    std::signal(SIGINT, interrupt);
    std::signal(SIGTERM, interrupt);
    ironmx::WpnSecondary session;
    if (argc == required + 2) {
        try {
            std::ifstream input(argv[required + 1], std::ios::binary);
            auto list = ironmx::WpnBlocklist::read(input);
            if (!list.size())
                throw std::runtime_error("Empty blocklist");
            std::cout << "Loaded " << list.size() << " IPv4 intervals.\n";
            session.setBlocklist(std::move(list));
        } catch (const std::exception &error) {
            std::cerr << "WPN blocklist: " << error.what() << '\n';
            return 2;
        }
    }
    if (!session.qualifyCaches(*cache, peer ? std::optional<ironmx::Endpoint>(peer->front()) : std::nullopt,
                         inspect ? "" : argv[5], offerLimit)) {
        std::cerr << "Supply approved public IPv4 endpoints and, for login, a valid nickname.\n";
        return 2;
    }
    std::string previous, previousCache;
    const auto deadline = std::chrono::steady_clock::now() + (offerLimit == 3 ? 45s : inspect && cache->size() > 1 ? 20s : 15s);
    std::optional<std::chrono::steady_clock::time_point> initialized;
    while (!interrupted && std::chrono::steady_clock::now() < deadline) {
        const auto status = session.stats();
        if (!status.diagnostic.empty() && status.diagnostic != previous) {
            previous = status.diagnostic;
            std::cout << previous << std::endl;
        }
        if (!status.cacheSummary.empty() && status.cacheSummary != previousCache) {
            previousCache = status.cacheSummary;
            std::cout << previousCache << std::endl;
        }
        if (status.cacheInspection) {
            for (const auto &endpoint : *status.cacheInspection)
                std::cout << "Offered endpoint " << endpoint.host << ':' << endpoint.port << '\n';
            return 0;
        }
        if (status.state == SecondaryStats::State::Online && status.sentFrames >= 3) {
            if (!initialized)
                initialized = std::chrono::steady_clock::now();
            if (offerLimit && std::chrono::steady_clock::now() - *initialized < 1s) {
                std::this_thread::sleep_for(25ms);
                continue;
            }
            std::cout << "Primary frames sent " << status.sentFrames << ", received " << status.receivedFrames
                      << ", observed types:";
            for (auto type : status.frameTypes)
                std::cout << " 0x" << std::hex << type << std::dec;
            std::cout << std::endl;
            std::cout << "Secondary login accepted as " << status.assignedName << " at " << status.peer
                      << ". Closing the qualification session." << std::endl;
            session.disconnect();
            for (int i = 0; i < 100; ++i) {
                if (session.stats().state == SecondaryStats::State::Offline) {
                    std::cout << "Disconnected.\n";
                    return 0;
                }
                std::this_thread::sleep_for(5ms);
            }
            return 1;
        }
        if (status.state == SecondaryStats::State::Offline && !status.retryScheduled && !status.diagnostic.empty()) {
            std::cout << "Primary bytes sent " << status.sentBytes << ", received " << status.receivedBytes
                      << ", frames sent " << status.sentFrames << ", received " << status.receivedFrames << '\n';
            return 1;
        }
        std::this_thread::sleep_for(25ms);
    }
    session.disconnect();
    std::cerr << (interrupted ? "Qualification cancelled.\n" : "Qualification deadline elapsed.\n");
    return interrupted ? 130 : 1;
}
