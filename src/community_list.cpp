#include "community_list.h"

#include <curl/curl.h>
#include <memory>
#include <sstream>
#include <stdexcept>

namespace {
std::size_t collect(char *data, std::size_t size, std::size_t count, void *context) noexcept
{
    auto &text = *static_cast<std::string *>(context);
    if (!size || count > (512 * 1024 - text.size()) / size)
        return 0;
    try {
        text.append(data, size * count);
        return size * count;
    } catch (...) {
        return 0;
    }
}

int cancelled(void *context, curl_off_t, curl_off_t, curl_off_t, curl_off_t)
{
    return static_cast<const std::atomic_bool *>(context)->load() ? 1 : 0;
}
}

ironmx::WpnBlocklist communityRules(const std::atomic_bool &cancel)
{
    using ironmx::WpnBlocklist;
    std::string text;
    std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> request(curl_easy_init(), curl_easy_cleanup);
    if (!request)
        throw std::runtime_error("Cannot initialize HTTPS for community blocklist");
    auto *handle = request.get();
    curl_easy_setopt(handle, CURLOPT_URL, "https://www.winmxworld.com/files/block_list.txt");
    curl_easy_setopt(handle, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(handle, CURLOPT_CONNECTTIMEOUT, 5L);
    curl_easy_setopt(handle, CURLOPT_TIMEOUT, 10L);
    curl_easy_setopt(handle, CURLOPT_WRITEFUNCTION, collect);
    curl_easy_setopt(handle, CURLOPT_WRITEDATA, &text);
    curl_easy_setopt(handle, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(handle, CURLOPT_XFERINFOFUNCTION, cancelled);
    curl_easy_setopt(handle, CURLOPT_XFERINFODATA, &cancel);
    const auto error = curl_easy_perform(handle);
    if (error)
        throw std::runtime_error(curl_easy_strerror(error));
    long response = 0;
    curl_easy_getinfo(handle, CURLINFO_RESPONSE_CODE, &response);
    if (response != 200)
        throw std::runtime_error("Blocklist HTTP response " + std::to_string(response));
    std::istringstream input(text);
    const auto remote = WpnBlocklist::read(input);
    if (!remote.size())
        throw std::runtime_error("Community blocklist is empty");
    return remote;
}
