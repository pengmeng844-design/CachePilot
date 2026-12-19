#include "cachepilot/conductor/http_transport.hpp"

#include <arpa/inet.h>
#include <curl/curl.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <limits>
#include <memory>
#include <string_view>
#include <utility>

namespace cachepilot::conductor {
namespace {

struct CurlRuntime {
    const CURLcode status = curl_global_init(CURL_GLOBAL_DEFAULT);

    ~CurlRuntime() {
        if (status == CURLE_OK) curl_global_cleanup();
    }
};

struct ResponseBuffer {
    std::size_t limit;
    std::string data;
    bool too_large = false;
};

std::size_t collect(char* ptr, std::size_t size, std::size_t count, void* context) noexcept {
    auto& buffer = *static_cast<ResponseBuffer*>(context);
    if (!size || !count) return 0;
    if (count > (buffer.limit - buffer.data.size()) / size) {
        buffer.too_large = true;
        return 0;
    }
    try {
        buffer.data.append(ptr, size * count);
        return size * count;
    } catch (...) {
        // C++ exceptions may not cross the C callback boundary.
        return 0;
    }
}

bool numeric_host(const std::string& host) noexcept {
    std::array<unsigned char, 16> address{};
    return inet_pton(AF_INET, host.c_str(), address.data()) == 1 ||
           inet_pton(AF_INET6, host.c_str(), address.data()) == 1;
}

bool valid_host(const std::string& host) noexcept {
    if (host.empty() || host.size() > 253 || host.find('\0') != std::string::npos) {
        return false;
    }
    if (numeric_host(host)) return true;
    if (host.front() == '.' || host.front() == '-' || host.find("..") != std::string::npos) {
        return false;
    }
    return std::all_of(host.begin(), host.end(), [](unsigned char c) {
        return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
               (c >= '0' && c <= '9') || c == '-' || c == '.';
    });
}

bool is_msgpack(const char* value) {
    if (!value) return false;
    std::string_view type(value);
    type = type.substr(0, type.find(';'));
    while (!type.empty() && (type.back() == ' ' || type.back() == '\t')) type.remove_suffix(1);
    constexpr std::string_view expected = "application/msgpack";
    return type.size() == expected.size() &&
           std::equal(type.begin(), type.end(), expected.begin(),
                      [](unsigned char a, char b) { return std::tolower(a) == b; });
}

struct Reset {
    CURL* client;
    ~Reset() { curl_easy_reset(client); }
};

}  // namespace

bool valid_config(const ConductorConfig& config) noexcept {
    return valid_host(config.host) && config.port >= 1 && config.port <= 65535 &&
           config.block_size > 0 &&
           config.block_size <= static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()) &&
           config.connect_timeout.count() > 0 && config.transfer_timeout.count() > 0 &&
           config.connect_timeout <= config.transfer_timeout &&
           config.transfer_timeout <= std::chrono::seconds(30) &&
           config.max_response_bytes > 0 && config.max_response_bytes <= kMaxResponseBytes;
}

HttpQueryResult post_query(const ConductorConfig& config, const std::vector<std::uint8_t>& body) {
    if (!valid_config(config) || body.empty() || body.size() > kMaxQueryBytes) {
        return {false, 0, {}, "invalid_query"};
    }
    static CurlRuntime runtime;
    if (runtime.status != CURLE_OK) return {false, 0, {}, "curl_init_failed"};
    const auto* info = curl_version_info(CURLVERSION_NOW);
    if (!numeric_host(config.host) && (!info || !(info->features & CURL_VERSION_ASYNCHDNS))) {
        return {false, 0, {}, "async_dns_required"};
    }

    // One handle per worker. Reset all borrowed options before leaving the
    // function, retaining only libcurl's per-thread connection pool.
    using Handle = std::unique_ptr<CURL, decltype(&curl_easy_cleanup)>;
    thread_local Handle client{nullptr, curl_easy_cleanup};
    if (!client) client.reset(curl_easy_init());
    if (!client) return {false, 0, {}, "curl_init_failed"};
    const auto host = config.host.find(':') == std::string::npos
                          ? config.host
                          : "[" + config.host + "]";
    const auto url = "http://" + host + ":" + std::to_string(config.port) + "/query";
    using Headers = std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)>;
    Headers headers{curl_slist_append(nullptr, "Content-Type: application/msgpack"),
                    curl_slist_free_all};
    if (!headers) return {false, 0, {}, "header_allocation_failed"};

    ResponseBuffer response{config.max_response_bytes, {}, false};
    CURL* const handle = client.get();
    Reset reset{handle};
    auto option = [handle](CURLoption name, auto value) {
        return curl_easy_setopt(handle, name, value) == CURLE_OK;
    };
    if (!option(CURLOPT_URL, url.c_str()) || !option(CURLOPT_HTTPHEADER, headers.get()) ||
        !option(CURLOPT_POST, 1L) ||
        !option(CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(body.size())) ||
        !option(CURLOPT_POSTFIELDS, reinterpret_cast<const char*>(body.data())) ||
        !option(CURLOPT_NOSIGNAL, 1L) || !option(CURLOPT_FOLLOWLOCATION, 0L) ||
        !option(CURLOPT_NOPROXY, "*") ||
        !option(CURLOPT_CONNECTTIMEOUT_MS, static_cast<long>(config.connect_timeout.count())) ||
        !option(CURLOPT_TIMEOUT_MS, static_cast<long>(config.transfer_timeout.count())) ||
        !option(CURLOPT_MAXFILESIZE_LARGE, static_cast<curl_off_t>(config.max_response_bytes)) ||
        !option(CURLOPT_WRITEFUNCTION, &collect) || !option(CURLOPT_WRITEDATA, &response)) {
        return {false, 0, {}, "curl_option_failed"};
    }
    const auto rc = curl_easy_perform(handle);
    long code = 0;
    curl_easy_getinfo(handle, CURLINFO_RESPONSE_CODE, &code);
    const auto status = static_cast<int>(code);
    if (response.too_large || rc == CURLE_FILESIZE_EXCEEDED) {
        return {false, status, {}, "response_too_large"};
    }
    if (rc == CURLE_OPERATION_TIMEDOUT) return {false, status, {}, "http_timeout"};
    if (rc != CURLE_OK) return {false, status, {}, "http_request_failed"};
    if (status != 200) return {false, status, {}, "http_error"};
    char* content_type = nullptr;
    if (curl_easy_getinfo(handle, CURLINFO_CONTENT_TYPE, &content_type) != CURLE_OK ||
        !is_msgpack(content_type)) {
        return {false, status, {}, "invalid_content_type"};
    }
    if (response.data.empty()) return {false, status, {}, "empty_response"};
    return {true, status, std::move(response.data), {}};
}

}  // namespace cachepilot::conductor
