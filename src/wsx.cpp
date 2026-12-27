#include "ironmx/server_profiles.h"

#include <charconv>
#include <istream>
#include <ostream>
#include <sstream>
#include <stdexcept>
#include <string_view>

namespace ironmx {
namespace {

std::string trim(std::string_view value)
{
    const auto first = value.find_first_not_of(" \t\r");
    return first == value.npos ? "" :
           std::string(value.substr(first, value.find_last_not_of(" \t\r") - first + 1));
}

bool portNumber(std::string_view text, std::uint16_t &port)
{
    unsigned number = 0;
    const auto result = std::from_chars(text.data(), text.data() + text.size(), number);
    if (result.ec != std::errc{} || result.ptr != text.data() + text.size() ||
        number == 0 || number > 65535)
        return false;
    port = static_cast<std::uint16_t>(number);
    return true;
}

bool endpoint(std::string address, const std::string &defaultPort, Endpoint &result)
{
    auto port = defaultPort;
    if (!address.empty() && address.front() == '[') {
        const auto end = address.find(']');
        if (end == address.npos || (end + 1 < address.size() && address[end + 1] != ':'))
            return false;
        if (end + 1 < address.size())
            port = address.substr(end + 2);
        address = address.substr(1, end - 1);
    } else if (const auto colon = address.find(':'); colon != address.npos &&
               colon == address.rfind(':')) {
        port = address.substr(colon + 1);
        address.resize(colon);
    }
    if (address.empty() || address.find_first_not_of(
            "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-:") != address.npos)
        return false;
    result.host = std::move(address);
    return portNumber(port, result.port);
}

std::string singleLine(std::string value)
{
    const auto end = value.find_first_of("\r\n");
    if (end != value.npos)
        value.resize(end);
    return value;
}

} // namespace

ServerDirectoryDetails directoryDetails(const ServerProfile &profile)
{
    ServerDirectoryDetails details;
    std::istringstream fields(profile.wsxExtra);
    for (std::string line; std::getline(fields, line);) {
        constexpr std::string_view prefix = "X-IronMX-";
        const auto colon = line.find(':');
        if (colon == line.npos || line.compare(0, prefix.size(), prefix) != 0 || colon <= prefix.size())
            continue;
        const auto tag = std::string_view(line).substr(prefix.size(), colon - prefix.size());
        auto value = trim(std::string_view(line).substr(colon + 1));
        if (tag == "Description") details.description = std::move(value);
        else if (tag == "Website") details.website = std::move(value);
        else if (tag == "Verified-Date") details.verifiedDate = std::move(value);
        else if (tag == "Status") details.status = std::move(value);
        else if (tag == "Requirements") details.requirements = std::move(value);
        else if (tag == "Aliases") details.aliases = std::move(value);
        else if (tag == "Source") details.source = std::move(value);
    }
    return details;
}

WsxImport readWsx(std::istream &input, bool directoryArchive)
{
    WsxImport result;
    std::string network, type, extras, port = "8888";
    std::vector<std::string> addresses;
    const auto flush = [&] {
        if (directoryArchive && !network.empty() && addresses.empty()) {
            ServerProfile archive;
            archive.network = network;
            archive.wsxExtra = extras;
            if (directoryDetails(archive).status == "Historical")
                result.profiles.push_back(std::move(archive));
        }
        for (const auto &address : addresses) {
            ServerProfile profile;
            if (network.empty() || !endpoint(address, port, profile.endpoint)) {
                ++result.skipped;
                continue;
            }
            profile.network = network;
            profile.wsxType = type;
            profile.wsxExtra = extras;
            result.profiles.push_back(std::move(profile));
        }
        addresses.clear();
        port = "8888";
        type.clear();
        extras.clear();
    };

    // Bound the entire input before splitting it into lines.
    std::string data;
    char byte;
    while (input.get(byte)) {
        if (data.size() == 1024 * 1024 || byte == '\0')
            throw std::runtime_error("WSX exceeds the supported text format or size");
        data += byte;
    }
    if (!input.eof() || input.bad())
        throw std::runtime_error("Could not read WSX");
    std::string_view remaining(data);
    if (remaining.substr(0, 3) == "\xef\xbb\xbf")
        remaining.remove_prefix(3);
    while (!remaining.empty()) {
        const auto end = remaining.find('\n');
        const auto line = trim(remaining.substr(0, end));
        remaining.remove_prefix(end == remaining.npos ? remaining.size() : end + 1);
        if (line.size() > 4096)
            throw std::runtime_error("WSX line exceeds 4096 bytes");
        if (line.empty() || line.front() == '#')
            continue;
        const auto value = line.size() > 2 ? trim(std::string_view(line).substr(2)) : "";
        if (line.compare(0, 2, "N:") == 0) {
            flush();
            network = value;
        } else if (line.compare(0, 2, "A:") == 0) {
            addresses.push_back(value);
        } else if (line.compare(0, 2, "P:") == 0) {
            port = value;
        } else if (line.compare(0, 2, "T:") == 0) {
            type = value;
        } else {
            extras += line + '\n';
        }
    }
    flush();
    return result;
}

void writeWsx(std::ostream &output, const std::vector<ServerProfile> &profiles)
{
    output << "# IronMX server list\r\n";
    for (const auto &profile : profiles) {
        const auto host = singleLine(profile.endpoint.host);
        output << "N: " << singleLine(profile.network) << "\r\n";
        if (!profile.wsxType.empty())
            output << "T: " << singleLine(profile.wsxType) << "\r\n";
        std::string_view extras(profile.wsxExtra);
        while (!extras.empty()) {
            const auto end = extras.find('\n');
            output << trim(extras.substr(0, end)) << "\r\n";
            extras.remove_prefix(end == extras.npos ? extras.size() : end + 1);
        }
        if (!host.empty() && profile.endpoint.port)
            output << "A: " << (host.find(':') == host.npos ? host : "[" + host + "]")
               << ':' << profile.endpoint.port << "\r\n";
    }
    output.flush();
    if (!output)
        throw std::runtime_error("Could not write WSX");
}

} // namespace ironmx
