#include "client.h"
#include "alpha_build.h"

#include "../community_list.h"
#include "ironmx/chat_colours.h"
#include "ironmx/test_network.h"
#include "ironmx/traffic.h"
#include "theme.h"

#include <algorithm>
#include <ctime>
#include <fstream>
#include <iomanip>
#include <random>
#include <cstdlib>
#include <sstream>
#ifdef __linux__
#include <unistd.h>
#endif

using namespace ironmx;
using namespace std::chrono_literals;
using Event = SecondaryEvent::Kind;
using State = SecondaryStats::State;
namespace fs = std::filesystem;

namespace {

std::string lower(std::string value)
{
    for (auto &c : value)
        if (c >= 'A' && c <= 'Z')
            c += 'a' - 'A';
    return value;
}

std::string upper(std::string value)
{
    for (auto &c : value)
        if (c >= 'a' && c <= 'z')
            c -= 'a' - 'A';
    return value;
}

bool active(ConnectionState state) { return state == ConnectionState::Connected || state == ConnectionState::Connecting; }

const char winmxScope[] = "wpn-user:";

// A name from another computer becomes a plain file name in our folder.
std::string safeLeaf(const std::string &path)
{
    auto leaf = utf8(display(leafName(path)));
    std::string result;
    for (const unsigned char c : leaf)
        result += c < 32 || c == 127 || c == '/' || c == '\\' ? '_' : static_cast<char>(c);
    while (!result.empty() && (result.front() == '.' || result.front() == ' '))
        result.erase(0, 1);
    if (result.size() > 200) {
        const auto dot = result.rfind('.');
        const auto extension = dot != result.npos && result.size() - dot <= 12 ? result.substr(dot) : std::string{};
        result.resize(200 - extension.size());
        while (!result.empty() && (static_cast<unsigned char>(result.back()) & 0xC0) == 0x80)
            result.pop_back(); // Do not cut a UTF-8 character in half.
        if (!result.empty() && static_cast<unsigned char>(result.back()) >= 0xC0)
            result.pop_back();
        result += extension;
    }
    return result.empty() ? "download" : result;
}

} // namespace

std::string Peer::key() const { return std::to_string(server) + "|" + lower(name) + (server ? "" : "|" + upper(id)); }

std::string leafName(const std::string &path)
{
    const auto slash = path.find_last_of("/\\");
    return slash == path.npos ? path : path.substr(slash + 1);
}

bool hasDigits(const std::string &name)
{
    return name.size() > 3 && name.find_first_not_of("0123456789", name.size() - 3) == name.npos;
}

std::string randomDigits()
{
    std::random_device random;
    return std::to_string(100 + random() % 900);
}

bool roomToken(const std::string &text)
{
    const auto split = text.rfind('_');
    return split != text.npos && split && text.size() <= 96 && text.size() - split == 13 &&
           text.find_first_not_of("0123456789ABCDEFabcdef", split + 1) == text.npos;
}

std::string roomStem(const std::string &token) { return roomToken(token) ? token.substr(0, token.rfind('_')) : token; }

TransferPhase phaseOf(TransferState state)
{
    switch (state) {
    case TransferState::Queued: return TransferPhase::LocallyQueued;
    case TransferState::Connecting: return TransferPhase::Connecting;
    case TransferState::Receiving: return TransferPhase::Receiving;
    case TransferState::Sending: return TransferPhase::Sending;
    case TransferState::Paused: return TransferPhase::Paused;
    case TransferState::Complete: return TransferPhase::Complete;
    case TransferState::Cancelled: return TransferPhase::Cancelled;
    case TransferState::Mismatch: return TransferPhase::Mismatch;
    case TransferState::Failed: return TransferPhase::Failed;
    }
    return TransferPhase::Idle;
}

Client::Client(fs::path path) : settings(path), directory(std::move(path)), hub(directory, session)
{
    if (const char *value = std::getenv("IRONMX_LOOPBACK_PRIMARY"); value && std::getenv("IRONMX_DEVELOPER"))
        loopbackPort = static_cast<std::uint16_t>(std::strtoul(value, nullptr, 10));
    hub.permitted = [this](const std::string &user, const std::string &id) { return !ignored({0, user, id}); };
    hub.completed = [this](std::int64_t, const std::string &file) { note("Download complete: " + fs::u8path(file).filename().u8string()); };
    offered = settings.desktopLayout("share-on-connect") == "1";
    try {
        library = std::make_shared<ShareIndex>(directory);
    } catch (const std::exception &error) {
        settings.writeDiagnostic("The index of shared files could not be opened: " + std::string(error.what()));
    }
    loadIgnored();
    loadContacts();
    reloadServers();
    reload();
    loadIncomplete();
    refreshShares();
}

Client::~Client()
{
    cancelLoading = true;
    reading.cancel = true;
    for (auto &[id, server] : naps)
        server.session.reset();
    session.disconnect();
    logPrimary("Ended: the program was closed.");
    primary.reset();
}

void Client::reload()
{
    preferences = settings.transferPreferences();
    if (const auto limits = announceLimits(settings); limits.winmx != announce.winmx || limits.opennap != announce.opennap) {
        announce = limits;
        republish = true;
    }
    hub.configure(preferences);
    setTrafficLimits(preferences.downKiB, preferences.upKiB);
    if (primary)
    {
        const auto choice = settings.primary();
        primary->setLimits(choice.limits);
        primary->setGuests(choice.guests);
    }
    forwardPorts();
    for (auto &[id, server] : naps)
        if (server.session)
            server.session->setTransferPreferences(preferences);
}

// ---- Incoming port

void Client::openPort()
{
    const auto wantedPort = settings.wpnProfile().dataPort;
    const auto before = port;
    if (port && (!wantedPort || port->port() != wantedPort))
        port.reset();
    portTrouble.clear();
    if (!port && wantedPort) {
        try {
            port = std::make_shared<DataPort>(wantedPort, loopbackPort != 0);
            port->setRules(rules);
        } catch (const std::exception &error) {
            portTrouble = error.what();
            note("Incoming port " + std::to_string(wantedPort) + " could not be opened: " + portTrouble);
        }
    }
    if (port != before) {
        primary.reset(); // It uses the old one.
        given = 0;
        hub.setPort(nullptr);
        for (auto &[id, server] : naps)
            if (server.session)
                server.session->setDataPort(nullptr);
    }
    forwardPorts();
    announcePort();
}

// Only a user who chose it gets here with "forward" set.
void Client::forwardPorts()
{
    incoming = settings.wpnProfile();
    if (releasing.valid()) // The old entries first. poll() comes back here.
        return;
    const bool use = port && incoming.forward && incoming.dataPort == port->port() && !loopbackPort;
    if (use && !mapper) {
        auto tag = settings.desktopLayout("port-mapping-tag");
        if (tag.size() != 24) // Marks our entries on the router, also after a crash.
            settings.setDesktopLayout("port-mapping-tag", tag = PortMapper::newTag());
        mapper = std::make_unique<PortMapper>(tag);
    }
    if (!mapper)
        return;
    const auto before = mapper->status().state;
    mapper->want(use ? port->port() : 0, use && incoming.forwardUdp ? incoming.udpPort : 0);
    if (mapper->status().state == PortMapper::State::Searching && before != PortMapper::State::Searching)
        settleUntil = Clock::now() + 12s;
}

bool Client::settling() const
{
    return mapper && mapper->status().state == PortMapper::State::Searching && Clock::now() < settleUntil;
}

// Tell the networks which port others can use. None, if the router keeps them out.
void Client::announcePort()
{
    if (!port)
        return;
    const auto status = forwarding();
    const auto now = std::to_string(static_cast<int>(status.state)) + status.router + ' ' + status.address + ' ' + std::to_string(status.tcp);
    if (std::exchange(forwardingSeen, now) != now)
        port->doubt(); // Older proof says nothing about the new way in.
    std::uint16_t number = port->port();
    if (status.state != PortMapper::State::Disabled && !status.direct && !port->reached()) {
        const bool searching = status.state == PortMapper::State::Searching;
        const bool blocked = status.state != PortMapper::State::Active ||
                             status.outside == PortMapper::Outside::SecondRouter || status.outside == PortMapper::Outside::SharedByProvider;
        number = searching ? given : blocked ? 0 : status.tcp; // While it searches, nothing new is known.
    } else if (status.state == PortMapper::State::Active) {
        number = status.tcp;
    }
    port->advertise(number, status.address);
    if (primary)
        primary->setOutside(status.address, status.udp);
    if (number == given)
        return;
    given = number;
    hub.setPort(number ? port : nullptr);
    for (auto &[id, server] : naps)
        if (server.session)
            server.session->setDataPort(number ? port : nullptr);
}

Client::Incoming Client::incomingTcp() const
{
    if (!incoming.dataPort)
        return Incoming::Firewalled;
    if (!port)
        return Incoming::Unverified;
    if (port->reached() || (primary && primary->status().tcpReached))
        return Incoming::Reachable;
    return given || forwarding().state == PortMapper::State::Searching ? Incoming::Unverified : Incoming::Firewalled;
}

// Only a primary connection listens for UDP. Without one it cannot be proven.
Client::Incoming Client::incomingUdp() const
{
    if (primary && primary->status().udpReached)
        return Incoming::Reachable;
    return incomingTcp() == Incoming::Firewalled ? Incoming::Firewalled : Incoming::Unverified;
}

// ---- WinMX connection

Client::Link Client::link() const
{
    if (session.stats().state == State::Online && sessionId && (!primary || !primary->status().links.empty()))
        return Link::Online;
    return wanted ? Link::Working : Link::Offline;
}

std::string Client::linkText() const
{
    if (primary && sessionId) {
        if (link() == Link::Online)
            return primaryCutOff() ? "Connected, but few results can arrive: nobody gets through to your UDP port." :
                                     "Ready - It is now OK to search and download. This is a primary connection.";
        const auto now = primary->status();
        const auto of = [](unsigned count, const char *what) { return std::to_string(count) + what; };
        if (!now.known)
            return now.listsFailed && !now.lists ? "Primary connection: no peer cache has answered yet (" + now.listProblem + "). Trying again..." :
                                                   "Primary connection: asking the peer caches who is there...";
        if (now.asked && !now.answered)
            return "Primary connection: " + of(now.asked, " primary users asked by UDP, no answer yet...");
        if (now.tried)
            return "Primary connection: " + of(now.tried, " links tried, the last one: ") + (now.linkProblem.empty() ? "connecting" : now.linkProblem) + "...";
        return "Primary connection: " + of(now.answered, " primary users answered, ") + of(now.full, " of them full...");
    }
    if (link() == Link::Online)
        return "Ready - It is now OK to search and download.";
    if (settling())
        return "Asking your router to open the port...";
    if (loading.valid())
        return "Getting the community block list...";
    if (!wanted)
        return !stopped.empty() ? stopped : trouble.empty() ? "Not connected." : trouble;
    const auto left = std::chrono::duration_cast<std::chrono::seconds>(retryAt - Clock::now()).count();
    if (left > 0)
        return trouble + " Trying again in " + std::to_string(left) + " seconds.";
    switch (session.stats().state) {
    case State::Handshake: return "Connected to a primary user, starting the session...";
    case State::LoggingIn: return "Logging in...";
    default: return "Looking for a primary user...";
    }
}

std::string Client::assignedName() const { return sessionId ? session.stats().assignedName : std::string{}; }

std::uint64_t Client::secondsOnline() const
{
    return sessionId ? static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::seconds>(Clock::now() - onlineSince).count()) : 0;
}

void Client::connectWinMx()
{
    if (wanted)
        return;
    agreed = false;
    if (WpnPrimary::publicLimits() && settings.primary().wanted && primaryProblem(settings.wpnProfile()).empty()) {
        if (!onPublicPrimary || !onPublicPrimary())
            return;
        agreed = true;
    }
    resume();
    wanted = true;
    failures = 0;
    trouble.clear();
    primaryRefused.clear();
    login();
}

void Client::login()
{
    retryAt = {};
    openPort();
    auto profile = settings.wpnProfile();
    if (!hasDigits(profile.nickname)) { // Rooms refuse a name without them. Older versions allowed it.
        profile.nickname += randomDigits();
        settings.setWpnProfile(profile);
    }
    if (loopbackPort) {
        rules = std::make_shared<WpnBlocklist>();
        SecondaryConfig config;
        config.endpoint = {"127.0.0.1", loopbackPort, EncryptionPolicy::AllowUnencrypted};
        config.endpoint.udpPort = loopbackPort;
        config.nickname = profile.nickname;
        config.lineType = profile.lineType;
        config.incomingPort = announced = given;
        if (!session.connect(config))
            fail("The local test network refused the settings.");
        return;
    }
    if (loading.valid())
        return;
    cancelLoading = false;
    // Nothing in a test network comes from the Internet, not even the block list.
    loading = std::async(std::launch::async, [this] { return TestNetwork::current() ? WpnBlocklist{} : communityRules(cancelLoading); });
    if (onNetworks)
        onNetworks();
}

void Client::enter(WpnBlocklist list)
{
    rules = std::make_shared<WpnBlocklist>(list);
    if (port)
        port->setRules(rules);
    for (auto &[id, server] : naps)
        if (server.session)
            server.session->setRules(rules);
    const auto profile = settings.wpnProfile();
    announced = given;
    if (startPrimary(profile, list))
        return;
    if (!session.connectCommunity(profile.nickname, profile.lineType, std::move(list), announced))
        fail("The login settings were not accepted.");
}

// ---- Primary connection

std::string Client::primaryProblem(const WpnProfilePreferences &profile)
{
    if (!WpnPrimary::publicAllowed() && !TestNetwork::current())
        return "This version makes primary connections in private test networks only. They have not been tried on the public network yet.";
    if (!profile.dataPort)
        return "Other users have to be able to connect to you. Open an incoming TCP port first.";
    return {};
}

std::optional<PrimaryStatus> Client::primaryStatus() const
{
    return primary ? std::optional(primary->status()) : std::nullopt;
}

bool Client::startPrimary(const WpnProfilePreferences &profile, const WpnBlocklist &list)
{
    const auto choice = settings.primary();
    if (!choice.wanted || !primaryRefused.empty() || (WpnPrimary::publicLimits() && !agreed))
        return false;
    primaryRefused = primaryProblem(profile);
    if (primaryRefused.empty() && !given)
        primaryRefused = portTrouble.empty() ? "Your router does not let other users connect to you." : "The incoming TCP port could not be opened.";
    if (!primaryRefused.empty())
        return false;
    try {
        const auto way = forwarding();
        PrimaryConfig config;
        config.udpPort = profile.udpPort;
        config.outsideUdp = way.udp;
        config.address = way.address;
        config.rules = rules;
        config.limits = choice.limits;
        config.guests = choice.guests;
        if (const auto *network = TestNetwork::current()) {
            config.caches = network->caches;
            config.nodes = network->nodes;
        } else {
            config.caches = {"caches.winmxworld.net", "caches.winmxconex.com"}; // The second name is for when the first one is gone.
        }
        primary.reset();
        primary = std::make_unique<WpnPrimary>(std::move(config), port);
        linkedAt = Clock::now();
        warned = false;
        oddNext = Clock::now() + 600s;
        noteTransfers(true);
        logPrimary("Started. IronMX " + std::string(build::release) + ", TCP port " + std::to_string(given) + ", UDP port " + std::to_string(way.udp ? way.udp : profile.udpPort) +
                   (profile.forward ? way.state == PortMapper::State::Active ? ", opened by the router" + std::string(way.udp ? "" : " for TCP only") : ", the router did not open them" : ", no automatic port forwarding") + ".");
        if (session.connectPrimary(primary->attach(), profile.nickname, profile.lineType, list, given))
            return true;
        primaryRefused = "The login settings were not accepted.";
    } catch (const std::exception &error) {
        primaryRefused = error.what();
    }
    primary.reset();
    return false;
}

// Goes back to a secondary connection when this one does not work out.
void Client::watchPrimary()
{
    tally();
    if (!primary)
        return;
    const auto now = primary->status();
    logPrimary();
    if (!now.links.empty()) {
        linkedAt = Clock::now();
        // The links do their work without it, so they stay.
        if (primaryCutOff() && !std::exchange(warned, true)) {
            const std::string text = "No other user gets through to your UDP port " + std::to_string(settings.wpnProfile().udpPort) +
                                     ". Most search results and channels come that way. Check the firewall of this computer, then the router.";
            logPrimary(text);
            note(text);
        }
    } else if (Clock::now() - linkedAt > 180s) {
        stopPrimary(!now.known && !now.lists ? "No peer cache answered: " + (now.listProblem.empty() ? "no reply" : now.listProblem) + "." :
                    !now.answered ? "None of " + std::to_string(now.asked) + " primary users answered by UDP. Check your router and firewall for the UDP port." :
                    !now.linkProblem.empty() ? "Primary users answered, but no link lasted. The last one: " + now.linkProblem + "." :
                    now.address.empty() ? "Primary users answered, but your address on the Internet did not become known." :
                    "Primary users answered, but none had a free place.");
    }
}

// Search results and channels come from strangers over UDP. In a network of this size
// somebody would have tried within two minutes.
bool Client::primaryCutOff() const
{
    if (!primary)
        return false;
    const auto now = primary->status();
    return now.seconds > 120 && !now.udpReached && now.known >= 20;
}

// Everybody who once chose a public primary connection has the log, and secondary
// counts go there as well, to compare. Nobody else gets one.
bool Client::keepsLog() const
{
    std::error_code error;
    return WpnPrimary::publicLimits() && (primary || fs::exists(directory / "primary-log.txt", error));
}

void Client::tally()
{
    if (tallies.empty() && !listAsked)
        return;
    const auto mode = [](bool first) { return std::string(first ? "primary" : "secondary"); };
    std::vector<std::string> lines;
    for (auto it = tallies.begin(); it != tallies.end();) {
        if (Clock::now() - it->second.at < 30s) {
            ++it;
            continue;
        }
        const auto &found = it->second;
        lines.push_back("Own search as a " + mode(found.primary) + ": " + std::to_string(found.files) + " files of " + std::to_string(found.users.size()) +
                        " users at " + std::to_string(found.primaries.size()) + " primary users after 30 s.");
        it = tallies.erase(it);
    }
    if (listAsked && link() != Link::Online)
        listAsked = Clock::now(); // It goes out with the first link.
    if (listAsked && Clock::now() - *listAsked >= 30s) {
        listAsked.reset();
        lines.push_back("Channel list as a " + mode(primary != nullptr) + ": " + std::to_string(listed.size()) + " channels after 30 s.");
    }
    writePrimaryLog(lines);
}

namespace {

// What the whole program holds in memory and has used of the processor, where the system tells.
std::string programMemory()
{
#ifdef __linux__
    std::ifstream in("/proc/self/statm");
    std::uint64_t all = 0, held = 0;
    if (in >> all >> held)
        return ", program " + std::to_string(held * static_cast<std::uint64_t>(sysconf(_SC_PAGESIZE)) / 1048576) + " MB, processor " +
               std::to_string(std::clock() / CLOCKS_PER_SEC) + " s";
#endif
    return {};
}

} // namespace

// A log in the settings folder: events at once, figures once a minute.
// It holds no addresses, names or searches of other users.
void Client::logPrimary(const std::string &extra)
{
    if (!primary)
        return;
    auto lines = primary->news();
    if (!extra.empty())
        lines.push_back(extra);
    const bool ended = extra.rfind("Ended", 0) == 0;
    if (Clock::now() >= logNext || !extra.empty()) {
        logNext = Clock::now() + 60s;
        const auto now = primary->status();
        const auto text = [](auto value) { return std::to_string(value); };
        lines.push_back("After " + text(now.seconds) + " s: " + text(now.links.size()) + " links (" + text(now.tried) + " tried, " + text(now.made) + " made, " + text(now.lost) + " lost), " +
                        text(now.guests.size()) + " guests, " + text(now.known) + " known. Cache lists " + text(now.lists) + ", failed " + text(now.listsFailed) +
                        ". UDP asked " + text(now.asked) + ", answered " + text(now.answered) + ", full " + text(now.full) +
                        ". Reached from outside: TCP " + (now.tcpReached ? "yes" : "no") + ", UDP " + (now.udpReached ? "yes" : "no") +
                        ". Own address " + (now.address.empty() ? "unknown" : "known") +
                        ". Searches seen " + text(now.searchesSeen) + ", dropped " + text(now.searchesDropped) + ", results sent " + text(now.resultsSent) + ", received " + text(now.resultsReceived) +
                        ". Relayed " + text(now.framesRelayed) + ", repeated " + text(now.duplicates) + ", malformed " + text(now.malformed) + ", refused " + text(now.refused) + " (" + text(now.blocked) + " on the block list), over the limit " + text(now.overBudget) +
                        ". Bytes in " + text(now.bytesIn) + ", out " + text(now.bytesOut) + ", memory " + text(now.memory) + programMemory() + ", links wanted " + text(settings.primary().limits.checked().links) + ".");
        noteTransfers(false);
        if ((ended || Clock::now() >= oddNext) && !now.odd.empty()) {
            oddNext = Clock::now() + 600s;
            std::string kinds;
            for (const auto &[kind, item] : now.odd)
                kinds += (kinds.empty() ? "" : "; ") + kind + ": " + text(item.count) + " of " + text(item.least) + " to " + text(item.most) + " bytes";
            lines.push_back("Malformed so far: " + kinds + ".");
        }
    }
    writePrimaryLog(lines);
}

// Files that arrived or left completely during a primary connection. Sizes only.
void Client::noteTransfers(bool first)
{
    std::vector<std::string> lines;
    const auto look = [&](bool upload, std::int64_t id, TransferPhase phase, std::uint64_t size) {
        if (phase == TransferPhase::Complete && finished.emplace(upload, id).second && !first)
            lines.push_back(std::string(upload ? "Upload" : "Download") + " complete as a primary: " + std::to_string(size) + " bytes.");
    };
    if (first)
        finished.clear();
    for (const auto &item : hub.downloads())
        look(false, item.id, item.phase, item.size);
    for (const auto &item : hub.uploads())
        look(true, static_cast<std::int64_t>(item.id), item.phase, item.size);
    writePrimaryLog(lines);
}

void Client::writePrimaryLog(const std::vector<std::string> &lines) const { writeLog("primary-log.txt", lines, 4 * 1024 * 1024); }

void Client::writeLog(const char *name, const std::vector<std::string> &lines, std::uintmax_t most) const
{
    if (lines.empty())
        return;
    const auto file = directory / name;
    std::error_code error;
    if (fs::is_symlink(file, error))
        return;
    const auto size = fs::file_size(file, error);
    std::ofstream out(file, !error && size > most ? std::ios::trunc : std::ios::app);
    const auto stamp = std::time(nullptr);
    for (const auto &line : lines)
        out << std::put_time(std::localtime(&stamp), "%Y-%m-%d %H:%M:%S  ") << line << '\n';
}

void Client::stopPrimary(const std::string &reason)
{
    logPrimary("Ended: " + reason);
    tallies.clear();
    listAsked.reset();
    primaryRefused = reason;
    note("Primary connection ended: " + reason + " IronMX uses a secondary connection now.");
    settings.writeDiagnostic("Primary connection ended: " + reason);
    session.disconnect();
    offline();
    primary.reset();
    if (wanted)
        login();
}

void Client::fail(const std::string &text)
{
    trouble = text;
    if (!trouble.empty() && trouble.back() != '.')
        trouble += '.';
    session.disconnect();
    if (wanted) {
        // 15 s, 30 s, 1 min, 2 min, then every 5 minutes.
        const int wait = failures >= 4 ? 300 : 15 << failures;
        ++failures;
        retryAt = Clock::now() + std::chrono::seconds(wait);
    }
    if (onNetworks)
        onNetworks();
}

void Client::disconnectWinMx(const std::string &reason)
{
    wanted = false;
    cancelLoading = true;
    trouble.clear();
    primaryRefused.clear();
    agreed = false;
    session.disconnect();
    logPrimary("Ended: " + reason);
    tallies.clear(); // A search that was cut short says nothing.
    listAsked.reset();
    offline();
    primary.reset();
}

// Connections go first and at once. The router can take seconds, so it is asked in the background.
void Client::stopAll()
{
    disconnectWinMx("Stop Everything.");
    for (const auto &item : hub.downloads())
        if (transferRunning(item.phase) || item.phase == TransferPhase::LocallyQueued)
            hub.pause(item.id);
    for (const auto &item : hub.uploads())
        hub.cancelUpload(item.id);
    for (auto &[id, server] : naps) {
        if (!server.session)
            continue;
        server.session.reset(); // Ends its transfers as well. Partial files stay.
        server.state = ConnectionState::Offline;
        server.detail = "Stopped";
        server.rooms.clear();
    }
    for (auto &[group, item] : napDownloads) {
        item.wantedAgain = false;
        item.retryAt = {};
        if (item.row.phase != TransferPhase::Complete) {
            item.row.phase = TransferPhase::Paused;
            item.row.text = "Paused";
            item.row.bytesPerSecond = 0;
        }
    }
    for (auto &[key, item] : napUploads)
        if (transferRunning(item.row.phase) || item.row.phase == TransferPhase::LocallyQueued) {
            item.row.phase = TransferPhase::Cancelled;
            item.row.text = "Cancelled";
            item.row.bytesPerSecond = 0;
        }
    hub.setPort(nullptr);
    port.reset();
    given = 0;
    if (mapper && mapper->status().state != PortMapper::State::Disabled) {
        stopped = "All network activity is stopped. The router is being asked to remove the port forwarding.";
        releasing = std::async(std::launch::async, [old = std::shared_ptr<PortMapper>(std::move(mapper))] { return old->close(); });
    } else {
        mapper.reset();
        stopped = "All network activity is stopped.";
    }
    settings.writeDiagnostic("All network activity was stopped by the user.");
    if (onNetworks)
        onNetworks();
}

void Client::resume() { stopped.clear(); }

std::optional<RoomSelf> Client::roomSelf() const
{
    if (!primary || !sessionId || WpnPrimary::publicLimits())
        return {};
    const auto now = primary->status();
    if (now.address.empty())
        return {};
    std::uint32_t files = static_cast<std::uint32_t>(announcedOnWinMx());
    return RoomSelf{session.stats().assignedName, now.address, now.udp, settings.wpnProfile().lineType, files};
}

void Client::announceRoom(std::optional<PrimaryRoom> room, DataPort::Sessions calls)
{
    if (primary)
        primary->setRoom(std::move(room), std::move(calls));
}

void Client::online()
{
    const auto stats = session.stats();
    sessionId = stats.sessionId;
    onlineSince = Clock::now();
    failures = 0;
    trouble.clear();
    settings.writeDiagnostic("Connected to the WinMX Peer Network.");
    republish = offered;
    presenceNext = Clock::now() + 5s;
    if (onNetworks)
        onNetworks();
}

void Client::offline()
{
    if (!sessionId && listed.empty())
        return;
    sessionId = 0;
    listed.clear();
    for (const auto &peer : std::exchange(browses, {}))
        if (onBrowseEnd)
            onBrowseEnd(peer, "The network connection closed.");
    for (auto &contact : hotlist)
        if (contact.peer.winmx())
            contact.online = -1;
    if (onContacts) onContacts();
    if (onNetworks) onNetworks();
}

void Client::poll()
{
    const auto now = Clock::now();
    if (releasing.valid() && releasing.wait_for(0s) == std::future_status::ready) {
        const bool clear = releasing.get();
        if (!stopped.empty())
            stopped = clear ? "All network activity is stopped. The router has removed the port forwarding." :
                              "All network activity is stopped. The router did not confirm that the port forwarding is gone. Look in the router if it does not end within an hour.";
        forwardPorts();
    }
    announcePort();
    if (loading.valid() && loading.wait_for(0s) == std::future_status::ready && !settling()) {
        try {
            const auto remote = loading.get();
            if (wanted) {
                if (remote.size())
                    settings.saveCommunitySnapshot(remote);
                std::stringstream combined;
                remote.write(combined);
                settings.wpnBlocklist().write(combined);
                auto list = WpnBlocklist::read(combined);
                enter(std::move(list));
            }
        } catch (const std::exception &error) {
            if (wanted)
                fail("The community block list is not available: " + std::string(error.what()));
        }
    }
    watchPrimary();
    const auto stats = session.stats();
    if (stats.state == State::Online && stats.sessionId && (stats.sessionId != sessionId)) {
        offline();
        online();
    } else if (sessionId && stats.state != State::Online) {
        offline();
        if (wanted)
            trouble = "The primary user closed the connection.";
    }
    if (wanted && !loading.valid() && retryAt == Clock::time_point{} && stats.state == State::Offline &&
        !stats.retryScheduled && !stats.diagnostic.empty())
        fail(stats.diagnostic);
    if (wanted && retryAt != Clock::time_point{} && now >= retryAt)
        login();
    // The network learns the port at the login only, so a new one needs another login.
    // It waits for a quiet moment.
    if (!sessionId || announced == given || settling())
        differsSince = {};
    else if (differsSince == Clock::time_point{})
        differsSince = now;
    else if (now - differsSince > 20s && !transferring() && searches.empty() && browses.empty()) {
        note("Your incoming port changed. Connecting to WinMX again to announce it.");
        session.disconnect();
        offline();
        login();
    }

    for (const auto &event : session.drain())
        if (!hub.handle(event))
            handle(event);
    hub.tick();

    for (auto &[id, server] : naps) {
        if (!server.session)
            continue;
        for (const auto &event : server.session->drainEvents())
            handle(server, event);
        for (auto &[group, item] : napDownloads)
            if (item.server == id && item.retryAt != Clock::time_point{} && now >= item.retryAt &&
                server.state == ConnectionState::Connected) {
                item.retryAt = {};
                server.session->startDownload(group);
            }
    }

    if (indexer.valid() && indexer.wait_for(0s) == std::future_status::ready) {
        try {
            indexer.get();
        } catch (const std::exception &error) {
            note("Shared folders could not be read: " + std::string(error.what()));
        }
        if (std::exchange(indexAgain, false))
            refreshShares();
        if (onShares) onShares();
    }
    if (indexChanged.exchange(false)) {
        ++shareVersion;
        republish = true;
        if (onShares) onShares();
    } else if (indexer.valid() && now - shareShown > 500ms) {
        shareShown = now;
        if (onShares) onShares();
    }
    if (std::exchange(republish, false)) {
        publish();
        if (onShares) onShares();
    }

    if (!browses.empty() && now - browseSince > 90s) {
        const auto peer = browses.front();
        browses.pop_front();
        if (onBrowseEnd) onBrowseEnd(peer, "Timed out (waiting for the file list).");
        nextBrowse();
    }
    if (sessionId && now >= presenceNext && !hotlist.empty()) {
        // One quiet request at a time keeps the list current without load.
        presenceNext = now + 20s;
        for (std::size_t step = 0; step < hotlist.size(); ++step) {
            auto &contact = hotlist[presenceAt++ % hotlist.size()];
            if (contact.peer.winmx() && !contact.peer.id.empty()) {
                session.whois(contact.peer.id, contact.peer.name);
                if (contact.online < 0)
                    presenceNext = now + 2s;
                break;
            }
        }
    }
}

void Client::handle(const SecondaryEvent &event)
{
    const Peer peer{0, event.user, event.peerId};
    switch (event.kind) {
    case Event::SearchHit: {
        if (!searches.count(event.searchId) || ignored(peer))
            break;
        Hit hit{peer, event.path, event.legacyHash, event.size, event.lineType,
                {event.bitrate, event.frequency, event.seconds}, event.text};
        if (const auto found = tallies.find(event.searchId); found != tallies.end()) {
            ++found->second.files;
            found->second.users.insert(event.user);
            found->second.primaries.insert(event.peerId.substr(0, 8));
        }
        if (onHit) onHit(event.searchId, hit);
        break;
    }
    case Event::BrowseEntry: {
        Hit hit{peer, event.path, event.legacyHash, event.size, event.lineType,
                {event.bitrate, event.frequency, event.seconds}, event.text};
        browseSince = Clock::now();
        if (onBrowseHit) onBrowseHit(hit);
        break;
    }
    case Event::BrowseEnd: case Event::BrowseError:
        if (!browses.empty()) {
            const auto finished = browses.front();
            browses.pop_front();
            if (onBrowseEnd)
                onBrowseEnd(finished, event.kind == Event::BrowseEnd ? "" : "This user could not be browsed.");
            nextBrowse();
        }
        break;
    case Event::Room: {
        Listing item{0, event.path, event.users, event.capacity, event.text, event.localRoom};
        const auto found = std::find_if(listed.begin(), listed.end(), [&](const Listing &other) { return other.token == item.token; });
        if (found != listed.end())
            *found = item;
        else if (listed.size() < 8192)
            listed.push_back(item);
        if (onListing) onListing(item);
        break;
    }
    case Event::PrivateMessage:
        if (ignored(peer))
            break;
        addContact(peer, false);
        if (onPrivate) onPrivate(peer, event.text, false);
        break;
    case Event::PrivateReceipt:
        // Another client may answer with text of its own. "SENT" only means it arrived.
        if (event.text != "SENT" && onPrivateNote)
            onPrivateNote(peer, event.text);
        break;
    case Event::Whois: case Event::WhoisFailed: {
        const bool ok = event.kind == Event::Whois;
        for (auto &contact : hotlist)
            if (contact.peer == peer && contact.online != static_cast<int>(ok)) {
                contact.online = ok;
                if (onContacts) onContacts();
            }
        if (asked.erase(peer.key()) && onWhois) {
            auto text = !ok ? std::string("is offline or cannot be reached.") :
                utf8(lineName(event.lineType)) + ", online " + utf8(duration(event.seconds)) + ", sharing " +
                std::to_string(event.users) + " files" + (event.metadata.empty() ? "" : ", " + plainChat(event.metadata));
            onWhois(peer, text, ok);
        }
        break;
    }
    case Event::Notice:
        settings.writeDiagnostic(event.text);
        break;
    default:
        break;
    }
}

// ---- OpenNap

void Client::reloadServers()
{
    std::set<std::int64_t> present;
    for (auto &profile : settings.servers()) {
        present.insert(profile.id);
        naps[profile.id].profile = profile;
    }
    for (auto it = naps.begin(); it != naps.end();)
        it = present.count(it->first) ? std::next(it) : naps.erase(it);
}

std::string Client::networkName(std::int64_t server) const
{
    if (!server)
        return "WinMX";
    const auto found = naps.find(server);
    if (found == naps.end())
        return "OpenNap";
    const auto &profile = found->second.profile;
    return profile.network.empty() ? profile.endpoint.host : profile.network;
}

bool Client::serverOnline(std::int64_t id) const
{
    const auto found = naps.find(id);
    return found != naps.end() && found->second.state == ConnectionState::Connected;
}

bool Client::anyOnline() const
{
    return sessionId || std::any_of(naps.begin(), naps.end(), [](const auto &item) { return item.second.state == ConnectionState::Connected; });
}

bool Client::connectServer(std::int64_t id, const std::string &password)
{
    auto &server = naps.at(id);
    if (active(server.state))
        return false;
    resume();
    openPort();
    const auto &entry = server.profile;
    NapConnectOptions options;
    options.username = entry.username;
    options.password = password;
    options.reconnectAttempts = entry.reconnectAttempts;
    options.loopbackOnly = entry.endpoint.host == "127.0.0.1" || entry.endpoint.host == "localhost" || entry.endpoint.host == "::1";
    options.lineType = settings.wpnProfile().lineType;
    options.watches = settings.watches(id);
    server.session = std::make_unique<OpenNapSession>(id, directory);
    server.session->setTransferPreferences(preferences);
    server.session->setDataPort(given ? port : nullptr);
    if (rules)
        server.session->setRules(rules);
    loadIgnored();
    server.log.clear();
    server.rooms.clear();
    server.state = ConnectionState::Connecting;
    server.detail = "Connecting";
    if (server.session->connectTo(entry.endpoint, std::move(options)))
        return true;
    for (const auto &event : server.session->drainEvents())
        handle(server, event);
    server.state = ConnectionState::Failed;
    if (onNetworks) onNetworks();
    return false;
}

void Client::disconnectServer(std::int64_t id)
{
    if (const auto found = naps.find(id); found != naps.end() && found->second.session)
        found->second.session->disconnect();
}

void Client::handle(Server &server, const NapEvent &event)
{
    using Kind = NapEvent::Kind;
    const auto id = server.profile.id;
    const auto log = [&](const std::string &line) {
        if (server.log.size() >= 500)
            server.log.pop_front();
        server.log.push_back(line);
        if (onNetworks) onNetworks();
    };
    const Peer peer{id, event.peer, {}};
    switch (event.kind) {
    case Kind::State: {
        const auto before = server.state;
        server.state = event.status.state;
        server.detail = event.status.detail;
        log(event.status.detail);
        if (server.state == ConnectionState::Connected && before != ConnectionState::Connected) {
            settings.recordNapLogin(id);
            if (offered && library)
                server.session->publishLibrary(library, announce.opennap, largeFiles(settings, id) ? UINT64_MAX : openNapSizeLimit);
            for (auto &[group, item] : napDownloads)
                if (item.server == id && item.wantedAgain)
                    server.session->startDownload(group);
        }
        if (server.state != ConnectionState::Connected) {
            server.statistics.clear();
            server.rooms.clear();
            for (auto &contact : hotlist)
                if (contact.peer.server == id)
                    contact.online = -1;
            if (onContacts) onContacts();
            if (onRoomEvent) onRoomEvent(id, event);
        }
        if (onNetworks) onNetworks();
        break;
    }
    case Kind::Notice: case Kind::Motd:
        log(event.message);
        break;
    case Kind::Version:
        server.version = event.message;
        log("Server software: " + event.message);
        break;
    case Kind::Statistics:
        server.statistics = utf8(grouped(event.count)) + " users, " + utf8(grouped(event.files)) + " files, " +
                            utf8(grouped(event.gigabytes)) + " GB";
        if (onNetworks) onNetworks();
        break;
    case Kind::SearchHit: case Kind::BrowseHit: {
        if (!event.hit)
            break;
        const auto &raw = *event.hit;
        Hit hit{{id, raw.identity.peer, {}}, raw.identity.remotePath, raw.identity.legacyHash, raw.size, raw.lineType, raw.media, {}};
        if (!raw.remoteQueue.empty())
            hit.status = raw.remoteQueue + " in queue";
        if (event.kind == Kind::BrowseHit) {
            if (onBrowseHit) onBrowseHit(hit);
        } else if (const auto search = static_cast<std::uint32_t>(std::strtoul(raw.requestId.c_str(), nullptr, 10));
                   searches.count(search) && !ignored(hit.peer) && onHit) {
            onHit(search, hit);
        }
        break;
    }
    case Kind::BrowseDone:
        if (onBrowseEnd) onBrowseEnd({id, event.target, {}}, event.message);
        break;
    case Kind::Channel:
        if (onListing) onListing({id, event.target, static_cast<unsigned>(event.count), 0, event.message, {}});
        break;
    case Kind::Joined:
        server.rooms.insert(lower(event.target));
        if (onRoomEvent) onRoomEvent(id, event);
        break;
    case Kind::Parted:
        server.rooms.erase(lower(event.target));
        [[fallthrough]];
    case Kind::Topic: case Kind::UserJoined: case Kind::UserLeft: case Kind::UsersDone:
        if (onRoomEvent) onRoomEvent(id, event);
        break;
    case Kind::PublicMessage: case Kind::Action:
        if (!ignored(peer) && onRoomEvent) onRoomEvent(id, event);
        break;
    case Kind::PrivateMessage: {
        const Peer other{id, event.target, {}};
        if (event.flag || ignored(other)) // Our own copy is shown when it is sent.
            break;
        addContact(other, false);
        if (onPrivate) onPrivate(other, event.message, false);
        break;
    }
    case Kind::Presence:
        for (auto &contact : hotlist)
            if (contact.peer == Peer{id, event.target, {}} && contact.online != static_cast<int>(event.flag)) {
                contact.online = event.flag;
                if (onContacts) onContacts();
            }
        break;
    case Kind::Whois: {
        const Peer target{id, event.target, {}};
        if (asked.erase(target.key()) && onWhois)
            onWhois(target, !event.flag ? std::string("is offline.") :
                utf8(lineName(event.lineType)) + ", online " + utf8(duration(event.count)) + ", sharing " +
                std::to_string(event.files) + " files, " + event.message, event.flag);
        break;
    }
    case Kind::Transfer: {
        const auto found = napDownloads.find(event.groupId);
        if (found == napDownloads.end())
            break;
        auto &item = found->second;
        item.row.phase = phaseOf(event.transferState);
        if (event.transferState == TransferState::Connecting && event.message.rfind("Waiting", 0) == 0)
            item.row.phase = event.message.find("incoming") == event.message.npos ? TransferPhase::WaitingReply : TransferPhase::WaitingIncoming;
        if (event.message.rfind("Busy", 0) == 0)
            item.row.phase = TransferPhase::Busy;
        item.row.text = event.message;
        item.row.completed = event.count;
        item.row.bytesPerSecond = event.transferState == TransferState::Receiving ? event.bytesPerSecond : 0;
        if (!item.row.sources.empty()) {
            item.row.sources[0].phase = item.row.phase;
            item.row.sources[0].text = event.message;
            item.row.sources[0].bytesPerSecond = item.row.bytesPerSecond;
        }
        if (item.row.phase == TransferPhase::Busy && item.row.enterQueue && item.wantedAgain)
            item.retryAt = Clock::now() + 60s;
        if (event.transferState == TransferState::Complete) {
            item.wantedAgain = false;
            note("Download complete: " + fs::u8path(item.row.destination).filename().u8string());
        } else if (event.transferState == TransferState::Mismatch) {
            item.wantedAgain = false;
        }
        break;
    }
    case Kind::Upload: {
        auto &row = napUploads[{id, event.transferId}].row;
        row.id = event.transferId;
        row.user = event.peer;
        row.path = event.target;
        if (event.totalBytes)
            row.size = event.totalBytes;
        row.position = event.count;
        row.bytesPerSecond = event.bytesPerSecond;
        row.phase = phaseOf(event.transferState);
        row.text = event.transferState == TransferState::Queued ? "Locally queued" :
                   event.transferState == TransferState::Connecting ? "Waiting for incoming connection" :
                   event.transferState == TransferState::Sending ? "Uploading" :
                   event.transferState == TransferState::Complete ? "Completed" :
                   event.transferState == TransferState::Cancelled ? "Cancelled" : "Disconnected";
        break;
    }
    default:
        break;
    }
}

// ---- Rooms

bool Client::canListRooms() const { return anyOnline(); }

void Client::listRooms()
{
    if (sessionId)
        session.listRooms(), listAsked = keepsLog() ? std::optional(Clock::now()) : std::nullopt;
    for (auto &[id, server] : naps)
        if (server.state == ConnectionState::Connected)
            server.session->listChannels();
}

ResolvedRoom Client::resolveRoom(const std::string &typed) const
{
    ResolvedRoom result;
    if (!sessionId) {
        result.status = RoomResolve::Offline;
        return result;
    }
    const auto stats = session.stats();
    const auto accept = [&](std::optional<WinMxRoomEndpoint> room) {
        if (!room) {
            result.status = RoomResolve::Blocked;
            return result;
        }
        room->primary = stats.primary;
        if (const auto own = primaryStatus()) // Others reach us through ourselves.
            room->primary = {own->address, own->tcp, EncryptionPolicy::AllowUnencrypted, own->udp};
        room->lineType = stats.lineType;
        room->sharedFiles = static_cast<std::uint32_t>(announcedOnWinMx());
        room->generation = WinMxChatGeneration::V353;
        result.status = RoomResolve::Found;
        result.room = std::move(room);
        return result;
    };
    std::vector<const Listing *> matches;
    const auto needle = display(typed).Lower();
    for (const auto &item : listed)
        if (item.token == typed || display(item.token).Lower() == needle || display(roomStem(item.token)).Lower() == needle)
            matches.push_back(&item);
    if (matches.size() == 1 && matches.front()->local) {
        auto room = matches.front()->local;
        room->assignedName = stats.assignedName;
        return accept(room);
    }
    if (roomToken(typed))
        return accept(communityRoom(typed, rules, stats.assignedName));
    if (matches.size() == 1)
        return accept(communityRoom(matches.front()->token, rules, stats.assignedName));
    result.status = matches.empty() ? RoomResolve::Missing : RoomResolve::Ambiguous;
    return result;
}

// ---- Search and browse

std::uint32_t Client::search(const std::string &keywords, unsigned mode, std::int64_t network)
{
    if (++nextSearch >= 0x40000000u)
        nextSearch = 1;
    const auto id = nextSearch;
    const auto wire = legacyWire(keywords);
    bool sent = false;
    std::string digits = keywords;
    digits.erase(std::remove(digits.begin(), digits.end(), ' '), digits.end());
    const bool hash = digits.rfind("hash:", 0) == 0;
    searches.insert(id);
    if (sessionId && network <= 0)
        sent = hash ? session.searchHash(id, digits.substr(5)) : session.search(id, wire, static_cast<std::uint16_t>(mode));
    if (!hash)
        for (auto &[server, item] : naps)
            if (item.state == ConnectionState::Connected && (network < 0 || network == server))
                sent = item.session->search({std::to_string(id), wire, mode == 0 && item.session->support(NapFeature::SlavaSearchMetadata) == FeatureSupport::Supported,
                                             100, true}) || sent;
    if (!sent) {
        searches.erase(id);
        return 0;
    }
    if (keepsLog() && sessionId && tallies.size() < 16)
        tallies[id] = {Clock::now(), primary != nullptr, 0, {}, {}};
    return id;
}

void Client::stopSearch(std::uint32_t id)
{
    if (!searches.erase(id))
        return;
    if (sessionId)
        session.stopSearch(id);
}

bool Client::browse(const Peer &peer)
{
    if (peer.server) {
        const auto found = naps.find(peer.server);
        return found != naps.end() && found->second.state == ConnectionState::Connected && found->second.session->browse(peer.name);
    }
    if (!sessionId || peer.id.empty())
        return false;
    if (std::find(browses.begin(), browses.end(), peer) != browses.end())
        return true;
    browses.push_back(peer);
    if (browses.size() == 1)
        nextBrowse();
    return true;
}

void Client::nextBrowse()
{
    browseSince = Clock::now();
    while (!browses.empty() && !session.browse(browses.front().id, browses.front().name)) {
        if (onBrowseEnd) onBrowseEnd(browses.front(), "This user could not be browsed.");
        browses.pop_front();
    }
}

void Client::stopBrowse(const Peer &peer)
{
    const auto found = std::find(browses.begin(), browses.end(), peer);
    if (found == browses.end())
        return;
    const bool running = found == browses.begin();
    browses.erase(found);
    if (running) {
        session.stopBrowse(peer.id, peer.name);
        nextBrowse();
    }
}

// ---- Transfers

fs::path Client::incomingFolder() const
{
    const auto saved = settings.desktopLayout("download-directory");
    return saved.empty() ? fs::path{} : fs::u8path(saved);
}

Client::Known Client::known(const Hit &hit) const
{
    // The same bytes for WinMX, or the same file from the same OpenNap user.
    for (const auto &item : downloads()) {
        if (item.server != hit.peer.server || item.row.size != hit.size || hit.hash.empty() || item.row.legacyHash != hit.hash)
            continue;
        if (item.server && (item.row.sources.empty() || lower(item.row.sources[0].user) != lower(hit.peer.name) ||
                            item.row.sources[0].path != hit.path))
            continue;
        if (item.row.phase == TransferPhase::Complete)
            return Known::Complete;
        if (item.row.phase == TransferPhase::Receiving) {
            const bool mine = std::any_of(item.row.sources.begin(), item.row.sources.end(), [&](const auto &source) {
                return source.user == hit.peer.name && upper(source.peerId) == upper(hit.peer.id) && source.path == hit.path;
            });
            return mine || item.server ? Known::Running : Known::Addable;
        }
        return Known::Incomplete;
    }
    return Known::No;
}

bool Client::addSource(std::int64_t group, const Hit &hit)
{
    return hit.peer.winmx() && hub.addSource(group, {hit.peer.name, hit.peer.id, hit.path, hit.hash, hit.size, hit.line});
}

bool Client::download(const Hit &hit, std::string &problem)
{
    const auto folder = incomingFolder();
    std::error_code error;
    if (folder.empty() || !fs::is_directory(folder, error)) {
        problem = "Choose a folder for incoming files first.";
        return false;
    }
    if (!hit.size || hit.size > (hit.peer.winmx() ? wpnSizeLimit : static_cast<std::uint64_t>(INT64_MAX))) {
        problem = hit.size ? "WinMX cannot transfer files of 4 GB or more." : "This file is empty.";
        return false;
    }
    const auto leaf = fs::u8path(safeLeaf(hit.path));
    const auto rows = downloads();
    const auto taken = [&](const fs::path &path) {
        return fs::exists(fs::symlink_status(path, error)) ||
               std::any_of(rows.begin(), rows.end(), [&](const auto &item) { return item.row.destination == path.u8string(); });
    };
    auto destination = folder / leaf;
    for (int number = 2; taken(destination) && number < 1000; ++number)
        destination = folder / fs::u8path(leaf.stem().u8string() + " (" + std::to_string(number) + ")" + leaf.extension().u8string());
    try {
        if (hit.peer.winmx()) {
            const WpnOffer offer{hit.peer.name, hit.peer.id, hit.path, hit.hash, hit.size, hit.line};
            if (const auto group = hub.matching(offer)) { // Already downloading: one more source for it.
                hub.addSource(group, offer);
                hub.start(group);
                return true;
            }
            const auto group = hub.add(offer, destination);
            if (!group) {
                problem = "This file is already in the transfer list.";
                return false;
            }
            hub.setAutomatic(group, preferences.findMinutes, preferences.enterQueue);
            hub.start(group);
            return true;
        }
        const auto server = naps.find(hit.peer.server);
        if (server == naps.end())
            return false;
        for (auto &[group, item] : napDownloads)
            if (item.server == hit.peer.server && item.row.legacyHash == hit.hash && !item.row.sources.empty() &&
                item.row.sources[0].path == hit.path && lower(item.row.sources[0].user) == lower(hit.peer.name) &&
                item.row.phase != TransferPhase::Complete) {
                retry(group);
                return true;
            }
        TransferGroup group;
        group.size = hit.size;
        group.destination = destination.u8string();
        const FileIdentity identity{"opennap", hit.peer.server, hit.peer.name, hit.path, hit.hash};
        const auto id = settings.queueTransfer(group, identity);
        auto &item = napDownloads[id];
        item.server = hit.peer.server;
        item.row.id = id;
        item.row.destination = group.destination;
        item.row.legacyHash = hit.hash;
        item.row.size = hit.size;
        item.row.phase = TransferPhase::LocallyQueued;
        item.row.text = "Waiting for the server";
        item.row.enterQueue = preferences.enterQueue;
        WpnSourceRow source;
        source.id = id;
        source.user = hit.peer.name;
        source.path = hit.path;
        source.lineType = hit.line;
        item.row.sources.push_back(source);
        retry(id);
        return true;
    } catch (const std::exception &failure) {
        problem = failure.what();
        return false;
    }
}

void Client::loadIncomplete()
{
    hub.loadIncomplete();
    for (const auto &entry : settings.transferQueue()) {
        if (entry.sources.size() != 1 || entry.sources[0].identity.protocol != "opennap" || napDownloads.count(entry.group.id) ||
            entry.sources[0].state == TransferState::Complete)
            continue;
        const auto &source = entry.sources[0];
        auto &item = napDownloads[entry.group.id];
        item.server = source.identity.serverId;
        item.row.id = entry.group.id;
        item.row.destination = entry.group.destination;
        item.row.legacyHash = source.identity.legacyHash;
        item.row.size = entry.group.size;
        item.row.completed = source.offset;
        item.row.phase = source.state == TransferState::Mismatch ? TransferPhase::Mismatch :
                         source.state == TransferState::Cancelled ? TransferPhase::Cancelled : TransferPhase::Paused;
        item.row.text = item.row.phase == TransferPhase::Mismatch ? "File mismatch" : "Incomplete";
        item.row.enterQueue = preferences.enterQueue;
        WpnSourceRow row;
        row.id = source.id;
        row.user = source.identity.peer;
        row.path = source.identity.remotePath;
        row.phase = item.row.phase;
        row.text = item.row.text;
        item.row.sources.push_back(row);
    }
}

std::vector<DownloadItem> Client::downloads() const
{
    std::vector<DownloadItem> result;
    for (auto &row : hub.downloads())
        result.push_back({0, std::move(row)});
    for (const auto &[id, item] : napDownloads)
        result.push_back({item.server, item.row});
    std::sort(result.begin(), result.end(), [](const auto &a, const auto &b) { return a.row.id < b.row.id; });
    return result;
}

std::vector<UploadItem> Client::uploads() const
{
    std::vector<UploadItem> result;
    for (auto &row : hub.uploads())
        result.push_back({0, std::move(row)});
    for (const auto &[key, item] : napUploads)
        result.push_back({key.first, item.row});
    return result;
}

void Client::retry(std::int64_t group)
{
    const auto found = napDownloads.find(group);
    if (found == napDownloads.end()) {
        hub.start(group);
        return;
    }
    auto &item = found->second;
    item.wantedAgain = true;
    item.retryAt = {};
    if (serverOnline(item.server))
        naps.at(item.server).session->startDownload(group);
    else {
        item.row.phase = TransferPhase::LocallyQueued;
        item.row.text = "Waiting for " + networkName(item.server);
    }
}

void Client::retrySource(std::int64_t group, std::int64_t source, bool enterQueue)
{
    if (napDownloads.count(group))
        retry(group);
    else
        hub.retrySource(group, source, enterQueue);
}

void Client::cancel(std::int64_t group)
{
    const auto found = napDownloads.find(group);
    if (found == napDownloads.end()) {
        hub.cancel(group);
        return;
    }
    auto &item = found->second;
    item.wantedAgain = false;
    item.retryAt = {};
    const auto server = naps.find(item.server);
    if (server != naps.end() && server->second.session)
        server->second.session->cancelDownload(group);
    if (!transferRunning(item.row.phase)) {
        item.row.phase = TransferPhase::Cancelled;
        item.row.text = "Cancelled";
    }
}

bool Client::clearDownload(std::int64_t group)
{
    const auto found = napDownloads.find(group);
    if (found == napDownloads.end())
        return hub.clear(group);
    if (transferRunning(found->second.row.phase))
        return false;
    if (found->second.row.phase == TransferPhase::Complete)
        settings.removeTransfer(group);
    napDownloads.erase(found);
    return true;
}

bool Client::deleteDownload(std::int64_t group)
{
    const auto found = napDownloads.find(group);
    if (found == napDownloads.end())
        return hub.discard(group);
    if (transferRunning(found->second.row.phase) || found->second.row.phase == TransferPhase::Complete)
        return false;
    std::error_code error;
    // Only the two names IronMX makes itself. Anything else keeps the folder.
    const auto work = fs::u8path(found->second.row.destination + ".ironmx-" + std::to_string(group));
    if (fs::is_directory(fs::symlink_status(work, error))) {
        fs::remove(work / "payload.partial", error);
        fs::remove(work, error);
    }
    settings.removeTransfer(group);
    napDownloads.erase(found);
    return true;
}

void Client::clearCompleted()
{
    hub.clearFinished();
    std::vector<std::int64_t> done;
    for (const auto &[id, item] : napDownloads)
        if (item.row.phase == TransferPhase::Complete)
            done.push_back(id);
    for (const auto id : done)
        clearDownload(id);
}

void Client::findSources(std::int64_t group)
{
    if (!napDownloads.count(group))
        hub.findSources(group);
}

void Client::setAutomatic(std::int64_t group, unsigned minutes, unsigned queue)
{
    if (const auto found = napDownloads.find(group); found != napDownloads.end())
        found->second.row.enterQueue = queue;
    else
        hub.setAutomatic(group, minutes, queue);
}

void Client::startUpload(const UploadItem &item)
{
    if (!item.server)
        hub.startUpload(item.row.id);
    else if (serverOnline(item.server))
        naps.at(item.server).session->startUpload(item.row.id);
}

void Client::cancelUpload(const UploadItem &item)
{
    if (!item.server)
        hub.cancelUpload(item.row.id);
    else if (const auto found = naps.find(item.server); found != naps.end() && found->second.session)
        found->second.session->cancelUpload(item.row.id);
}

void Client::clearUpload(const UploadItem &item)
{
    if (!item.server)
        hub.clearUpload(item.row.id);
    else if (!transferRunning(item.row.phase) && item.row.phase != TransferPhase::LocallyQueued)
        napUploads.erase({item.server, item.row.id});
}

void Client::clearUploads(bool completeOnly)
{
    hub.clearUploads(completeOnly);
    for (const auto &item : uploads())
        if (item.server && (item.row.phase == TransferPhase::Complete) == completeOnly)
            clearUpload(item);
}

bool Client::transferring() const
{
    const auto down = downloads();
    const auto up = uploads();
    return std::any_of(down.begin(), down.end(), [](const auto &item) { return item.row.phase == TransferPhase::Receiving; }) ||
           std::any_of(up.begin(), up.end(), [](const auto &item) { return item.row.phase == TransferPhase::Sending; });
}

// ---- Sharing

void Client::setSharing(bool enabled)
{
    settings.setDesktopLayout("share-on-connect", enabled ? "1" : "0");
    offered = enabled;
    publish();
    if (onShares) onShares();
}

void Client::refreshShares()
{
    if (!library)
        return;
    if (indexer.valid()) { // The rules may be different now. What was read already is kept.
        indexAgain = true;
        reading.cancel = true;
        return;
    }
    reading.cancel = reading.listed = false;
    reading.found = reading.read = reading.toRead = 0;
    indexer = std::async(std::launch::async, [this, index = library, folders = settings.sharedFolderRules()] {
        return index->scan(folders, reading, [this] { indexChanged = true; });
    });
    if (onShares) onShares();
}

Client::Announce Client::announceLimits(const Settings &settings)
{
    Announce limits;
    const auto read = [&](const char *key, std::size_t &value) {
        if (const auto text = settings.desktopLayout(key); !text.empty())
            value = std::min<std::size_t>(std::strtoul(text.c_str(), nullptr, 10), maxAnnounced);
    };
    read("announce-winmx", limits.winmx);
    read("announce-opennap", limits.opennap);
    return limits;
}

bool Client::largeFiles(const Settings &settings, std::int64_t server)
{
    return settings.desktopLayout("nap-large-" + std::to_string(server)) == "1";
}

std::size_t Client::announcedOnWinMx() const
{
    if (!offered || !library || !sessionId)
        return 0;
    const auto all = library->totals().winmx;
    return primary ? all : std::min(all, announce.winmx);
}

void Client::publish()
{
    const auto files = offered ? library : nullptr;
    hub.share(files);
    if (primary) // It answers for us, so nothing is announced.
        primary->setLibrary(files);
    if (sessionId)
        session.publish(files, primary ? 0 : announce.winmx, sessionId);
    for (auto &[id, server] : naps)
        if (server.state == ConnectionState::Connected) {
            if (files)
                server.session->publishLibrary(files, announce.opennap, largeFiles(settings, id) ? UINT64_MAX : openNapSizeLimit);
            else
                server.session->unpublishLibrary();
        }
}

std::string Client::sharingText() const
{
    if (!library)
        return "The index of shared files could not be opened.";
    if (settings.sharedFolders().empty())
        return "No folders are shared.";
    const auto now = library->totals();
    if (indexer.valid() && !reading.listed)
        return "Comparing the shared folders with the index: " + utf8(grouped(reading.found)) + " files...";
    auto text = utf8(grouped(now.files)) + " files, " + utf8(grouped(now.bytes)) + " bytes";
    if (indexer.valid() && reading.toRead)
        text += ". Reading new files: " + utf8(grouped(reading.read)) + " of " + utf8(grouped(reading.toRead));
    else if (now.skipped)
        text += ". " + utf8(grouped(now.skipped)) + " entries were left out";
    return text + ".";
}

std::string Client::announcedText() const
{
    if (!library || settings.sharedFolders().empty())
        return {};
    if (!offered)
        return "Sharing is off, so nobody can see these files.";
    const auto now = library->totals();
    std::string text;
    if (sessionId) {
        const auto count = announcedOnWinMx();
        text = "WinMX: " + utf8(grouped(count)) + (primary ? " answered for others" : " announced");
        if (count < now.winmx)
            text += ", the most for this connection";
    }
    for (const auto &[id, server] : naps)
        if (server.state == ConnectionState::Connected)
            text += (text.empty() ? "" : "; ") + server.profile.network + ": " + utf8(grouped(server.session->announcedFiles())) + " announced";
    if (text.empty())
        text = "Shared when you connect";
    if (now.tooLarge)
        text += ". " + utf8(grouped(now.tooLarge)) + (now.tooLarge == 1 ? " file is" : " files are") + " too large for WinMX (4 GB or more)";
    return text + ".";
}

// ---- People

void Client::loadContacts()
{
    hotlist.clear();
    std::istringstream saved(settings.desktopLayout("hotlist-winmx"));
    for (std::string line; std::getline(saved, line);)
        if (const auto tab = line.find('\t'); tab != line.npos)
            hotlist.push_back({{0, line.substr(0, tab), line.substr(tab + 1)}, true, -1});
    for (const auto &server : settings.servers())
        for (const auto &name : settings.watches(server.id))
            hotlist.push_back({{server.id, name, {}}, true, -1});
}

void Client::saveContacts()
{
    std::string text;
    for (const auto &contact : hotlist)
        if (contact.permanent && contact.peer.winmx())
            text += contact.peer.name + '\t' + contact.peer.id + '\n';
    settings.setDesktopLayout("hotlist-winmx", text);
}

void Client::addContact(const Peer &peer, bool permanent)
{
    auto found = std::find_if(hotlist.begin(), hotlist.end(), [&](const Contact &item) { return item.peer == peer; });
    if (found == hotlist.end()) {
        if (hotlist.size() >= 500)
            return;
        hotlist.push_back({peer, permanent, permanent ? -1 : 1});
    } else if (permanent && !found->permanent) {
        found->permanent = true;
    } else {
        return;
    }
    if (permanent) {
        if (peer.winmx()) {
            saveContacts();
            presenceNext = Clock::now() + 1s;
        } else {
            settings.saveWatch(peer.server, peer.name, true);
            if (serverOnline(peer.server))
                naps.at(peer.server).session->watch(peer.name, true);
        }
    }
    if (onContacts) onContacts();
}

void Client::removeContact(const Peer &peer)
{
    hotlist.erase(std::remove_if(hotlist.begin(), hotlist.end(), [&](const Contact &item) { return item.peer == peer; }), hotlist.end());
    if (peer.winmx()) {
        saveContacts();
    } else {
        settings.saveWatch(peer.server, peer.name, false);
        if (serverOnline(peer.server))
            naps.at(peer.server).session->watch(peer.name, false);
    }
    if (onContacts) onContacts();
}

void Client::whois(const Peer &peer)
{
    bool sent = false;
    if (peer.winmx())
        sent = sessionId && session.whois(peer.id, peer.name);
    else if (serverOnline(peer.server))
        sent = naps.at(peer.server).session->whois(peer.name);
    if (sent)
        asked.insert(peer.key());
    else if (onWhois)
        onWhois(peer, "cannot be looked up while this network is offline.", false);
}

bool Client::sendPrivate(const Peer &peer, const std::string &text)
{
    const auto wire = legacyWire(text);
    if (peer.winmx() ? !(sessionId && session.sendPrivateMessage(peer.id, peer.name, wire))
                     : !(serverOnline(peer.server) && naps.at(peer.server).session->sendPrivate(peer.name, wire)))
        return false;
    if (onPrivate)
        onPrivate(peer, wire, true);
    return true;
}

void Client::loadIgnored()
{
    refusedNames.clear();
    for (const auto &item : ignoredUsers())
        refusedNames.insert(lower(item.name));
    for (auto &[id, server] : naps)
        if (server.session) {
            std::vector<std::string> names;
            for (const auto &item : ignoredUsers())
                if (item.peer.server == id)
                    names.push_back(item.name);
            server.session->setRefused(names);
        }
}

std::vector<Client::Ignored> Client::ignoredUsers() const
{
    std::vector<Ignored> result;
    for (const auto &[scope, name] : settings.ignoredChatUsers()) {
        Ignored item{scope, name, {0, name, {}}};
        if (scope.rfind("opennap:", 0) == 0)
            item.peer.server = std::strtoll(scope.c_str() + 8, nullptr, 10);
        else if (scope.rfind(winmxScope, 0) == 0)
            item.peer.id = scope.substr(sizeof winmxScope - 1);
        result.push_back(std::move(item));
    }
    return result;
}

bool Client::ignored(const Peer &peer) const
{
    if (!refusedNames.count(lower(peer.name)))
        return false;
    // A WinMX name carries the number the network gave it, so it identifies
    // one session even after the primary, and with it the address, changes.
    const auto users = ignoredUsers();
    return std::any_of(users.begin(), users.end(), [&](const Ignored &item) {
        return item.peer.server == peer.server && lower(item.name) == lower(peer.name);
    });
}

void Client::setIgnored(const Peer &peer, bool value)
{
    if (value) {
        settings.setChatIgnored(peer.server ? "opennap:" + std::to_string(peer.server) : winmxScope + upper(peer.id), peer.name, true);
    } else {
        for (const auto &item : ignoredUsers())
            if (item.peer.server == peer.server && lower(item.name) == lower(peer.name))
                settings.setChatIgnored(item.scope, item.name, false);
    }
    loadIgnored();
    if (onIgnored) onIgnored();
}
