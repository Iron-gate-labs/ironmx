#pragma once

#include <cstdint>
#include <memory>
#include <string>

namespace ironmx {

// Asks the local router to forward ports to this computer, with UPnP, PCP or
// NAT-PMP, whichever it answers. It only does so between want() and release, renews
// what it holds, starts again after a network change, and never touches an entry
// it did not make. A forwarded port is not proof that others can reach it.
class PortMapper {
public:
    enum class State { Disabled, Searching, Active, Unavailable };
    // Whether the router's own outside address is a public one.
    enum class Outside { Unknown, Public, SecondRouter, SharedByProvider };

    struct Status {
        State state = State::Disabled;
        std::string method;                // "UPnP", "NAT-PMP" or "PCP".
        std::uint16_t tcp = 0, udp = 0;    // Outside ports. They can differ from the wanted ones.
        std::string router, address;       // The address is the one the router reports.
        Outside outside = Outside::Unknown;
        bool direct = false;               // This computer has a public address itself. Nothing to forward.
        std::string detail;                // For people who want to know more.
    };

    // The tag marks our entries, also after a crash. 24 hexadecimal digits, one per profile.
    explicit PortMapper(std::string tag);
    ~PortMapper(); // Removes what it added. Waits a few seconds for the router at most.
    static std::string newTag();

    // Removes what it added and ends. False if the router did not confirm that, so that an
    // entry can remain until its time is up. Waits a few seconds at most.
    bool close();

    // Ports on this computer. 0 means none. Returns at once.
    void want(std::uint16_t tcp, std::uint16_t udp);
    Status status() const;

    static Outside judge(const std::string &address);

private:
    struct Impl;
    std::shared_ptr<Impl> impl;
};

} // namespace ironmx
