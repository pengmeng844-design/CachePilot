#pragma once

#include "cachepilot/conductor/conductor_config.hpp"

#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

#include <httplib.h>

namespace cachepilot::conductor {

struct HttpQueryResult {
    bool success = false;
    int status = 0;
    std::string body;
    std::string error;
};

inline HttpQueryResult post_query(
    const ConductorConfig& config,
    const std::vector<std::uint8_t>& body) {
    httplib::Client client(config.host, config.port);
    client.set_connection_timeout(std::chrono::seconds(2));
    client.set_read_timeout(std::chrono::seconds(2));

    const std::string payload(body.begin(), body.end());
    const auto response =
        client.Post("/query", payload, "application/msgpack");

    if (!response) {
        return {false, 0, {}, "http_request_failed"};
    }

    if (response->status != 200) {
        return {false, response->status, response->body, "http_error"};
    }

    return {true, response->status, response->body, {}};
}

}  // namespace cachepilot::conductor
