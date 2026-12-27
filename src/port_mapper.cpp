// PCP is RFC 6887 and NAT-PMP is RFC 6886. UPnP uses miniupnpc.
#include "ironmx/port_mapper.h"
#include "tcp_stream.h"

#include <asio.hpp>

#ifdef IRONMX_UPNP
#include <miniupnpc/miniupnpc.h>
#include <miniupnpc/upnpcommands.h>
#include <miniupnpc/upnperrors.h>
#endif

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <mutex>
#include <optional>
#include <random>
#include <sstream>
#include <thread>
#include <vector>

namespace ironmx {
namespace {

using asio::ip::udp;
using Clock = std::chrono::steady_clock;
using Status = PortMapper::Status;
using State = PortMapper::State;
using Outside = PortMapper::Outside;
constexpr auto judge = &PortMapper::judge;
using namespace std::chrono_literals;

constexpr std::uint32_t lease = 3600; // Seconds. Renewed at half time.

struct Place {
    asio::ip::address_v4 router, self;
    bool operator==(const Place &other) const { return router == other.router && self == other.self; }
};

// The router is the gateway of the default route.
std::optional<Place> findRouter()
{
    std::ifstream routes("/proc/net/route");
    std::string line;
    std::getline(routes, line);
    std::optional<std::uint32_t> best;
    unsigned long bestMetric = 0;
    while (std::getline(routes, line)) {
        std::istringstream row(line);
        std::string interface, target, gateway, flags, ignored, metric, mask;
        if (!(row >> interface >> target >> gateway >> flags >> ignored >> ignored >> metric >> mask) ||
            target != "00000000" || mask != "00000000")
            continue;
        const auto value = std::strtoul(metric.c_str(), nullptr, 10);
        if (!best || value < bestMetric) {
            best = static_cast<std::uint32_t>(std::strtoul(gateway.c_str(), nullptr, 16));
            bestMetric = value;
        }
    }
    if (!best || !*best)
        return {};
    Place place;
    asio::ip::address_v4::bytes_type bytes;
    std::copy_n(reinterpret_cast<const unsigned char *>(&*best), 4, bytes.begin()); // Already in network order.
    place.router = asio::ip::address_v4(bytes);
    asio::io_context io;
    udp::socket socket(io, udp::v4());
    std::error_code error;
    socket.connect({place.router, 5351}, error);
    if (!error)
        place.self = socket.local_endpoint(error).address().to_v4();
    if (error || place.self.is_unspecified())
        return {};
    return place;
}

void put(std::string &out, std::uint32_t value, int bytes)
{
    for (int i = bytes - 1; i >= 0; --i)
        out.push_back(static_cast<char>(value >> (8 * i) & 255));
}

std::uint32_t get(const std::string &in, std::size_t at, int bytes)
{
    std::uint32_t value = 0;
    for (int i = 0; i < bytes; ++i)
        value = value << 8 | static_cast<unsigned char>(in[at + static_cast<std::size_t>(i)]);
    return value;
}

struct Mapping {
    bool tcp = true;
    std::uint16_t inside = 0, outside = 0;
    bool ours = true;      // False for an entry somebody else made that already does the job.
    std::uint32_t seconds = 0; // 0 is until removed.
};

struct Refused : std::runtime_error { using std::runtime_error::runtime_error; };

// One way of asking a router. Every call can block for a few seconds.
class Method {
public:
    virtual ~Method() = default;
    virtual const char *name() const = 0;
    virtual std::string address() = 0;
    virtual void add(Mapping &mapping) = 0;     // Throws Refused.
    virtual bool remove(const Mapping &mapping) = 0; // False if the router did not confirm it.
    virtual bool holds(const Mapping &mapping) = 0; // Still there, as far as can be seen.
};

class Datagrams {
public:
    explicit Datagrams(const Place &place) : socket(io, udp::v4())
    {
        // Only answers from the router itself are received.
        socket.connect({place.router, 5351});
    }

    // Empty when there is no router that speaks this.
    std::string ask(const std::string &request, const std::function<bool(const std::string &)> &fits, int tries = 3)
    {
        std::string answer(1100, '\0');
        auto patience = 250ms;
        for (int i = 0; i < tries; ++i, patience *= 2) {
            std::error_code error;
            socket.send(asio::buffer(request), 0, error);
            const auto until = Clock::now() + patience;
            while (Clock::now() < until) {
                std::size_t size = 0;
                bool done = false;
                io.restart();
                socket.async_receive(asio::buffer(answer), [&](std::error_code result, std::size_t count) {
                    error = result;
                    size = count;
                    done = true;
                });
                io.run_for(std::chrono::duration_cast<std::chrono::milliseconds>(until - Clock::now()) + 1ms);
                if (!done) {
                    socket.cancel();
                    io.restart();
                    io.run();
                }
                if (error == asio::error::connection_refused)
                    return {};
                if (!error && fits(answer.substr(0, size)))
                    return answer.substr(0, size);
            }
        }
        return {};
    }

private:
    asio::io_context io;
    udp::socket socket;
};

class NatPmp final : public Method {
public:
    explicit NatPmp(const Place &place) : link(place) {}
    const char *name() const override { return "NAT-PMP"; }

    std::string address() override
    {
        const auto answer = link.ask(std::string(2, '\0'), [](const auto &data) {
            return data.size() >= 12 && data[0] == 0 && static_cast<unsigned char>(data[1]) == 128;
        });
        if (answer.empty() || get(answer, 2, 2))
            return {};
        clock(get(answer, 4, 4));
        return asio::ip::address_v4(get(answer, 8, 4)).to_string();
    }

    void add(Mapping &mapping) override
    {
        const auto answer = request(mapping, mapping.outside ? mapping.outside : mapping.inside, lease);
        if (answer.empty())
            throw Refused("The router did not answer a NAT-PMP request");
        if (const auto code = get(answer, 2, 2))
            throw Refused(code == 2 ? "Port forwarding is switched off in the router" : "The router refused NAT-PMP, code " + std::to_string(code));
        clock(get(answer, 4, 4));
        mapping.outside = static_cast<std::uint16_t>(get(answer, 10, 2));
        mapping.seconds = get(answer, 12, 4);
        if (!mapping.outside || !mapping.seconds)
            throw Refused("The router gave no port");
    }

    bool remove(const Mapping &mapping) override
    {
        const auto answer = request(mapping, 0, 0);
        return !answer.empty() && !get(answer, 2, 2);
    }

    bool holds(const Mapping &) override
    {
        // A router that restarted has forgotten its entries. Its clock shows that.
        const auto before = epoch;
        const auto then = seen;
        if (address().empty())
            return false;
        const auto passed = std::chrono::duration_cast<std::chrono::seconds>(Clock::now() - then).count();
        return static_cast<std::int64_t>(epoch) + 2 >= before + passed * 7 / 8;
    }

private:
    Datagrams link;
    std::int64_t epoch = 0;
    Clock::time_point seen = Clock::now();

    void clock(std::uint32_t value) { epoch = value; seen = Clock::now(); }

    std::string request(const Mapping &mapping, std::uint16_t outside, std::uint32_t seconds)
    {
        std::string text{0, static_cast<char>(mapping.tcp ? 2 : 1), 0, 0};
        put(text, mapping.inside, 2);
        put(text, outside, 2);
        put(text, seconds, 4);
        return link.ask(text, [&](const auto &data) {
            return data.size() >= 16 && data[0] == 0 && static_cast<unsigned char>(data[1]) == (mapping.tcp ? 130 : 129) &&
                   get(data, 8, 2) == mapping.inside;
        });
    }
};

class Pcp final : public Method {
public:
    Pcp(const Place &place, const std::string &tag) : self(place.self), link(place)
    {
        // The nonce proves that a later change comes from the same program.
        for (std::size_t i = 0; i < 12; ++i)
            nonce.push_back(static_cast<char>(std::stoul(tag.substr(i * 2, 2), nullptr, 16)));
    }
    const char *name() const override { return "PCP"; }
    std::string address() override { return known; }

    void add(Mapping &mapping) override
    {
        const auto answer = request(mapping, mapping.outside ? mapping.outside : mapping.inside, lease);
        if (answer.empty())
            throw Refused("The router does not speak PCP");
        if (const auto code = static_cast<unsigned char>(answer[3]))
            throw Refused(code == 2 ? "Port forwarding is switched off in the router" : "The router refused PCP, code " + std::to_string(code));
        epoch = get(answer, 8, 4);
        seen = Clock::now();
        mapping.seconds = get(answer, 4, 4);
        mapping.outside = static_cast<std::uint16_t>(get(answer, 42, 2));
        known = asio::ip::address_v4(get(answer, 56, 4)).to_string();
        if (!mapping.outside || !mapping.seconds)
            throw Refused("The router gave no port");
    }

    bool remove(const Mapping &mapping) override
    {
        const auto answer = request(mapping, mapping.outside, 0);
        return !answer.empty() && !answer[3];
    }

    bool holds(const Mapping &mapping) override
    {
        // PCP has no separate question. Asking for the same entry again renews it.
        const auto before = epoch;
        const auto then = seen;
        auto again = mapping;
        add(again);
        const auto passed = std::chrono::duration_cast<std::chrono::seconds>(Clock::now() - then).count();
        return again.outside == mapping.outside && static_cast<std::int64_t>(epoch) + 2 >= before + passed * 7 / 8;
    }

private:
    asio::ip::address_v4 self;
    Datagrams link;
    std::string nonce, known;
    std::int64_t epoch = 0;
    Clock::time_point seen = Clock::now();

    std::string request(const Mapping &mapping, std::uint16_t outside, std::uint32_t seconds)
    {
        const std::string mapped = std::string(10, '\0') + "\xff\xff";
        std::string text{2, 1, 0, 0};
        put(text, seconds, 4);
        text += mapped;
        put(text, self.to_uint(), 4);
        text += nonce;
        text += {static_cast<char>(mapping.tcp ? 6 : 17), 0, 0, 0};
        put(text, mapping.inside, 2);
        put(text, outside, 2);
        text += mapped;
        put(text, 0, 4);
        const auto answer = link.ask(text, [&](const auto &data) {
            if (data.size() >= 4 && data[0] != 2)
                return true; // An older router that names its own version.
            return data.size() >= 60 && static_cast<unsigned char>(data[1]) == 129 && data.compare(24, 12, nonce) == 0 &&
                   data[36] == text[36] && get(data, 40, 2) == mapping.inside;
        });
        return !answer.empty() && answer[0] == 2 ? answer : std::string{};
    }
};

#ifdef IRONMX_UPNP
class Upnp final : public Method {
public:
    Upnp(const Place &place, const std::string &tag) : place(place), self(place.self.to_string()), mark("IronMX " + tag.substr(0, 8))
    {
        int error = 0;
        // Ask only on the network that leads to the router.
        auto *devices = upnpDiscover(2000, self.c_str(), nullptr, UPNP_LOCAL_PORT_ANY, 0, 2, &error);
        char lan[64] = {};
#if MINIUPNPC_API_VERSION >= 18
        char wan[64] = {};
        found = UPNP_GetValidIGD(devices, &urls, &data, lan, sizeof lan, wan, sizeof wan);
        const bool router = found >= 1 && found <= 3; // Connected, private outside address, or not connected.
#else
        found = UPNP_GetValidIGD(devices, &urls, &data, lan, sizeof lan);
        const bool router = found == 1 || found == 2;
#endif
        freeUPNPDevlist(devices);
        // Some other device may claim to be a router. Only the real gateway counts.
        const auto prefix = "http://" + place.router.to_string();
        const std::string control = found ? urls.controlURL : "";
        usable = router && control.compare(0, prefix.size(), prefix) == 0 &&
                 control.size() > prefix.size() && (control[prefix.size()] == ':' || control[prefix.size()] == '/');
    }
    ~Upnp() override { if (found) FreeUPNPUrls(&urls); }
    explicit operator bool() const { return usable; }
    const char *name() const override { return "UPnP"; }

    std::string address() override
    {
        char text[64] = {};
        if (UPNP_GetExternalIPAddress(urls.controlURL, data.first.servicetype, text) == UPNPCOMMAND_SUCCESS && judge(text) != Outside::Unknown)
            return text;
        // Some routers keep a private outside address to themselves here. The other protocol may tell.
        return asked ? other : (asked = true, other = NatPmp(place).address());
    }

    void add(Mapping &mapping) override
    {
        int last = 0;
        const std::uint16_t first = mapping.outside ? mapping.outside : mapping.inside;
        for (unsigned step = 0; step < 8; ++step) {
            const unsigned port = first + step;
            if (port > 65535)
                break;
            Entry entry;
            if (read(mapping.tcp, port, entry)) {
                if (entry.client == self && entry.port == mapping.inside && entry.text != label(mapping)) {
                    // Set up by hand or by another program, and already right. Use it, never remove it.
                    mapping.outside = static_cast<std::uint16_t>(port);
                    mapping.ours = false;
                    mapping.seconds = 0;
                    return;
                }
                if (entry.text != label(mapping))
                    continue; // It belongs to somebody else.
                if (entry.client != self || entry.port != mapping.inside)
                    drop(mapping.tcp, port); // Ours, from an earlier address of this computer.
            }
            for (const auto seconds : {lease, std::uint32_t{0}}) {
                last = UPNP_AddPortMapping(urls.controlURL, data.first.servicetype, std::to_string(port).c_str(),
                                           std::to_string(mapping.inside).c_str(), self.c_str(), label(mapping).c_str(),
                                           mapping.tcp ? "TCP" : "UDP", nullptr, std::to_string(seconds).c_str());
                if (last == UPNPCOMMAND_SUCCESS) {
                    mapping.outside = static_cast<std::uint16_t>(port);
                    mapping.ours = true;
                    mapping.seconds = seconds;
                    return;
                }
                if (last != 725) // This router only keeps entries without an end.
                    break;
            }
            if (last != 718) // Not a conflict, so another port would not help.
                break;
        }
        const char *text = last ? strupnperror(last) : nullptr;
        throw Refused(last ? "The router refused UPnP: " + std::string(text ? text : std::to_string(last))
                           : "Other programs already use these ports on the router");
    }

    bool remove(const Mapping &mapping) override
    {
        Entry entry;
        if (!read(mapping.tcp, mapping.outside, entry))
            return entry.none;
        if (!mapping.ours || entry.text != label(mapping) || entry.client != self)
            return true; // Somebody else has the port by now.
        return drop(mapping.tcp, mapping.outside);
    }

    bool holds(const Mapping &mapping) override
    {
        Entry entry;
        return read(mapping.tcp, mapping.outside, entry) && entry.client == self && entry.port == mapping.inside;
    }

private:
    struct Entry {
        std::string client, text;
        unsigned port = 0;
        bool none = false; // The router says that there is no such entry.
    };
    const Place place;
    const std::string self, mark;
    std::string other;
    bool asked = false;
    UPNPUrls urls{};
    IGDdatas data{};
    int found = 0;
    bool usable = false;

    std::string label(const Mapping &mapping) const { return mark + (mapping.tcp ? " TCP" : " UDP"); }

    bool read(bool tcp, unsigned port, Entry &entry)
    {
        char client[64] = {}, inside[16] = {}, text[96] = {}, enabled[8] = {}, left[24] = {};
        const int code = UPNP_GetSpecificPortMappingEntry(urls.controlURL, data.first.servicetype, std::to_string(port).c_str(), tcp ? "TCP" : "UDP",
                                                          nullptr, client, inside, text, enabled, left);
        if (code != UPNPCOMMAND_SUCCESS) {
            entry.none = code == 714; // NoSuchEntryInArray
            return false;
        }
        entry = {client, text, static_cast<unsigned>(std::strtoul(inside, nullptr, 10))};
        return true;
    }

    bool drop(bool tcp, unsigned port)
    {
        return UPNP_DeletePortMapping(urls.controlURL, data.first.servicetype, std::to_string(port).c_str(), tcp ? "TCP" : "UDP", nullptr) == UPNPCOMMAND_SUCCESS;
    }
};
#endif

} // namespace

struct PortMapper::Impl {
    const std::string tag;
    mutable std::mutex mutex;
    std::condition_variable changed;
    Status shown;
    std::uint16_t tcp = 0, udp = 0;
    bool dirty = false, closing = false, finished = false, remaining = false;
    std::thread worker;

    // Used by the worker only.
    std::unique_ptr<Method> method;
    std::vector<Mapping> held;
    std::optional<Place> place;

    explicit Impl(std::string value) : tag(std::move(value)) {}

    bool interrupted() const
    {
        std::lock_guard lock(mutex);
        return dirty || closing;
    }

    void release()
    {
        remaining = false;
        for (const auto &mapping : held)
            if (mapping.ours)
                try {
                    remaining = !method->remove(mapping) || remaining;
                } catch (const std::exception &) {
                    remaining = true; // The entry ends by itself when its lease does.
                }
        held.clear();
        method.reset();
    }

    // Everything or nothing, so a half finished attempt never stays in the router.
    bool attempt(std::unique_ptr<Method> way, const std::vector<Mapping> &wanted, std::string &problem)
    {
        std::vector<Mapping> added;
        try {
            for (auto mapping : wanted) {
                way->add(mapping);
                added.push_back(mapping);
            }
        } catch (const std::exception &error) {
            for (const auto &mapping : added)
                way->remove(mapping);
            problem += (problem.empty() ? "" : ". ") + std::string(error.what());
            return false;
        }
        method = std::move(way);
        held = std::move(added);
        return true;
    }

    Status acquire(const std::vector<Mapping> &wanted)
    {
        Status result;
        result.state = State::Unavailable;
        if (!place) {
            result.detail = "No router was found. This computer may be connected directly, or through a VPN.";
            return result;
        }
        result.router = place->router.to_string();
        if (net::publicV4(place->self.to_string())) {
            result.direct = true;
            result.address = place->self.to_string();
            result.outside = Outside::Public;
            result.detail = "This computer has a public address itself, so no router needs to forward a port.";
            return result;
        }
        std::string problem;
        bool done = false;
#ifdef IRONMX_UPNP
        // First, because only UPnP shows what other programs have already set up.
        {
            auto upnp = std::make_unique<Upnp>(*place, tag);
            if (*upnp)
                done = attempt(std::move(upnp), wanted, problem);
            else
                problem = "The router did not answer UPnP";
        }
#endif
        done = done || interrupted() || attempt(std::make_unique<Pcp>(*place, tag), wanted, problem) ||
               interrupted() || attempt(std::make_unique<NatPmp>(*place), wanted, problem);
        if (!method) {
            result.detail = problem + '.';
            return result;
        }
        describe(result);
        return result;
    }

    void describe(Status &result)
    {
        result.state = State::Active;
        result.method = method->name();
        result.address = method->address();
        result.outside = judge(result.address);
        result.tcp = result.udp = 0;
        for (const auto &mapping : held)
            (mapping.tcp ? result.tcp : result.udp) = mapping.outside;
        result.detail = std::any_of(held.begin(), held.end(), [](const auto &item) { return !item.ours; }) ?
            "The router already had a matching entry, which IronMX uses and will not remove." : "";
    }

    void show(Status next)
    {
        std::lock_guard lock(mutex);
        if (!dirty)
            shown = std::move(next);
    }

    void run()
    {
        auto next = Clock::now(), renew = next;
        unsigned failures = 0;
        while (true) {
            std::vector<Mapping> wanted;
            bool fresh = false;
            {
                std::unique_lock lock(mutex);
                changed.wait_until(lock, next, [this] { return dirty || closing; });
                if (closing)
                    break;
                fresh = std::exchange(dirty, false);
                if (tcp)
                    wanted.push_back({true, tcp});
                if (udp)
                    wanted.push_back({false, udp});
                if (fresh)
                    shown = {wanted.empty() ? State::Disabled : State::Searching};
            }
            try {
                if (fresh)
                    release();
                if (wanted.empty()) {
                    next = Clock::now() + 24h;
                    continue;
                }
                const auto here = findRouter();
                const bool moved = here.has_value() != place.has_value() || (here && !(*here == *place));
                if (moved && !fresh) { // The old router is out of reach. Its entries end by themselves.
                    held.clear();
                    method.reset();
                    failures = 0;
                }
                place = here;
                bool lost = false;
                if (method && Clock::now() >= renew) {
                    for (auto &mapping : held)
                        lost = lost || (mapping.ours ? !again(mapping) : !method->holds(mapping));
                    renew = Clock::now() + pause();
                    if (!lost) {
                        auto now = status();
                        describe(now);
                        show(now);
                    }
                } else if (method && Clock::now() >= check) {
                    lost = !method->holds(held.front());
                    check = Clock::now() + 2min;
                    if (!lost) {
                        auto now = status();
                        describe(now); // The outside address can change.
                        show(now);
                    }
                }
                if (lost) { // The router restarted or dropped the entry.
                    held.clear();
                    method.reset();
                }
                if (!method && (fresh || moved || lost || Clock::now() >= retry)) {
                    if (moved || lost)
                        show({State::Searching});
                    const auto result = acquire(wanted);
                    show(result);
                    failures = method ? 0 : failures + 1;
                    retry = Clock::now() + (failures < 3 ? 2min : 15min);
                    renew = Clock::now() + pause();
                    check = Clock::now() + 2min;
                }
            } catch (const std::exception &error) {
                held.clear();
                method.reset();
                Status problem;
                problem.state = State::Unavailable;
                problem.detail = error.what();
                show(problem);
                retry = Clock::now() + 2min;
            }
            next = Clock::now() + 5s; // Also how soon a network change is noticed.
            if (method)
                next = std::min(next, renew);
        }
        release();
        std::lock_guard lock(mutex);
        finished = true;
        changed.notify_all();
    }

    Clock::time_point check{}, retry{};

    std::chrono::seconds pause() const
    {
        std::uint32_t shortest = lease;
        for (const auto &mapping : held)
            if (mapping.seconds)
                shortest = std::min(shortest, mapping.seconds);
        return std::chrono::seconds(std::max<std::uint32_t>(shortest / 2, 4));
    }

    bool again(Mapping &mapping)
    {
        const auto outside = mapping.outside;
        try {
            method->add(mapping);
        } catch (const std::exception &) {
            return false;
        }
        if (mapping.outside == outside)
            return true;
        method->remove(mapping); // The router chose another port. Start over, so that it is announced.
        return false;
    }

    Status status() const
    {
        std::lock_guard lock(mutex);
        return shown;
    }
};

PortMapper::PortMapper(std::string tag) : impl(std::make_shared<Impl>(std::move(tag)))
{
    if (impl->tag.size() != 24 || impl->tag.find_first_not_of("0123456789abcdef") != std::string::npos)
        throw std::invalid_argument("Invalid port mapping tag");
}

PortMapper::~PortMapper() { close(); }

bool PortMapper::close()
{
    if (!impl->worker.joinable())
        return true;
    std::unique_lock lock(impl->mutex);
    impl->closing = true;
    impl->changed.notify_all();
    // A router that does not answer must not keep the program from closing.
    const bool done = impl->changed.wait_for(lock, 4s, [this] { return impl->finished; });
    const bool clear = done && !impl->remaining;
    lock.unlock();
    if (done)
        impl->worker.join();
    else
        impl->worker.detach();
    return clear;
}

std::string PortMapper::newTag()
{
    std::random_device random;
    std::string tag;
    for (int i = 0; i < 24; ++i)
        tag += "0123456789abcdef"[random() % 16];
    return tag;
}

void PortMapper::want(std::uint16_t tcp, std::uint16_t udp)
{
    std::lock_guard lock(impl->mutex);
    if (impl->tcp == tcp && impl->udp == udp)
        return;
    impl->tcp = tcp;
    impl->udp = udp;
    impl->dirty = true;
    impl->shown = {tcp || udp ? State::Searching : State::Disabled};
    if (!impl->worker.joinable())
        impl->worker = std::thread([p = impl] { p->run(); });
    impl->changed.notify_all();
}

PortMapper::Status PortMapper::status() const { return impl->status(); }

PortMapper::Outside PortMapper::judge(const std::string &address)
{
    std::error_code error;
    const auto value = asio::ip::make_address_v4(address, error);
    if (error || value.is_unspecified())
        return Outside::Unknown;
    if ((value.to_uint() & 0xffc00000) == 0x64400000) // 100.64.0.0/10
        return Outside::SharedByProvider;
    return net::publicV4(address) ? Outside::Public : Outside::SecondRouter;
}

} // namespace ironmx
