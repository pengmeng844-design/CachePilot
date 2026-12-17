#include "cachepilot/conductor/conductor_cache_query.hpp"
#include "cachepilot/gateway/cachepilot_router.hpp"

#include <httplib.h>
#include <nlohmann/json.hpp>

#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <vector>

using nlohmann::json;

namespace {

void send_json(httplib::Response& response, int status, const json& body) {
    response.status = status;
    response.set_content(body.dump(), "application/json");
}

bool parse_request(
    const json& body,
    std::string& request_id,
    std::string& model_id,
    std::vector<std::int32_t>& tokens,
    double& slo_ttft_ms,
    std::string& error) {
    if (!body.is_object()) {
        error = "Request body must be a JSON object";
        return false;
    }

    if (!body.contains("request_id") ||
        !body["request_id"].is_string() ||
        body["request_id"].get<std::string>().empty()) {
        error = "request_id must be a non-empty string";
        return false;
    }

    if (!body.contains("model_id") ||
        !body["model_id"].is_string() ||
        body["model_id"].get<std::string>().empty()) {
        error = "model_id must be a non-empty string";
        return false;
    }

    if (!body.contains("tokens") ||
        !body["tokens"].is_array() ||
        body["tokens"].empty() ||
        body["tokens"].size() > 8192) {
        error = "tokens must be an array of 1 to 8192 integers";
        return false;
    }

    request_id = body["request_id"].get<std::string>();
    model_id = body["model_id"].get<std::string>();

    tokens.reserve(body["tokens"].size());
    for (const auto& value : body["tokens"]) {
        if (!value.is_number_integer()) {
            error = "Every token must be an integer";
            return false;
        }

        try {
            const auto token = value.get<std::int64_t>();
            if (token < std::numeric_limits<std::int32_t>::min() ||
                token > std::numeric_limits<std::int32_t>::max()) {
                error = "Token is outside the int32 range";
                return false;
            }
            tokens.push_back(static_cast<std::int32_t>(token));
        } catch (const json::exception&) {
            error = "Token is outside the supported integer range";
            return false;
        }
    }

    slo_ttft_ms = 500.0;
    if (body.contains("slo_ttft_ms")) {
        if (!body["slo_ttft_ms"].is_number()) {
            error = "slo_ttft_ms must be a positive number";
            return false;
        }

        slo_ttft_ms = body["slo_ttft_ms"].get<double>();
        if (!std::isfinite(slo_ttft_ms) || slo_ttft_ms <= 0.0) {
            error = "slo_ttft_ms must be a positive finite number";
            return false;
        }
    }

    return true;
}

}  // namespace

int main() {
    using namespace cachepilot;

    const auto start = metrics::Clock::now();
    registry::NodeRegistry registry(std::chrono::hours(24));

    for (int i = 0; i < 4; ++i) {
        registry.register_node(
            {"node-" + std::to_string(i),
             "qwen-7b",
             "127.0.0.1:" + std::to_string(8000 + i)},
            start);
    }

    prefix::PrefixCacheIndex index(16);
    metrics::MetricsCollector metrics(64);

    scheduler::SchedulingConfig config;
    config.strategy = scheduler::SchedulingStrategy::CacheSloAdaptive;
    scheduler::SchedulingEngine scheduler(config);

    cachepilot::conductor::ConductorConfig conductor_config{
        "127.0.0.1", 13333, 16};
    const char* use_conductor = std::getenv("CACHEPILOT_USE_CONDUCTOR");
    const bool conductor_enabled =
        use_conductor && std::string_view(use_conductor) == "1";

    if (conductor_enabled) {
        if (const char* setting = std::getenv("CACHEPILOT_CONDUCTOR_BLOCK_SIZE")) {
            const std::string_view value(setting);
            std::int64_t size = 0;
            const auto end = value.data() + value.size();
            const auto parsed = std::from_chars(value.data(), end, size);
            if (parsed.ec != std::errc{} || parsed.ptr != end || size <= 0) {
                std::cerr << "CACHEPILOT_CONDUCTOR_BLOCK_SIZE must be a positive integer\n";
                return 1;
            }
            conductor_config.block_size = static_cast<std::size_t>(size);
        }
    }

    const cachepilot::conductor::ConductorCacheQuery conductor_query(
        conductor_config);
    gateway::RouterConfig router_config;
    if (conductor_enabled) {
        router_config.cache_query = &conductor_query;
    }

    gateway::CachePilotRouter router(
        registry, index, metrics, scheduler, router_config);

    // 保护当前路由器实例，避免多个 HTTP 请求同时修改其状态。
    std::mutex router_mutex;
    httplib::Server server;

    server.Get("/health", [](const httplib::Request&,
                             httplib::Response& response) {
        send_json(response, 200, {
            {"status", "ok"},
            {"mode", "simulated"}
        });
    });

    server.Post("/v1/route",
        [&](const httplib::Request& request,
            httplib::Response& response) {
            const json body =
                json::parse(request.body, nullptr, false);

            if (body.is_discarded()) {
                send_json(response, 400, {
                    {"error", "Invalid JSON"}
                });
                return;
            }

            std::string request_id;
            std::string model_id;
            std::vector<std::int32_t> tokens;
            double slo_ttft_ms = 500.0;
            std::string error;

            if (!parse_request(
                    body, request_id, model_id,
                    tokens, slo_ttft_ms, error)) {
                send_json(response, 400, {
                    {"error", error}
                });
                return;
            }

            const scheduler::SchedulingRequest routed{
                request_id,
                model_id,
                tokens.size(),
                std::span<const std::int32_t>(
                    tokens.data(), tokens.size()),
                slo_ttft_ms
            };

            std::lock_guard<std::mutex> lock(router_mutex);

            const auto result = router.handle_request(
                routed,
                [](const registry::NodeInfo&,
                   const scheduler::SchedulingRequest&) {
                    return gateway::DispatchResult{
                        true, 0.0, ""
                    };
                });

            if (!result.ok) {
                send_json(response, 503, {
                    {"ok", false},
                    {"error", "No request could be routed"},
                    {"attempts", result.attempts},
                    {"fallback_reason", result.fallback_reason}
                });
                return;
            }

            send_json(response, 200, {
                {"ok", true},
                {"request_id", request_id},
                {"selected_instance_id",
                 result.final_instance_id},
                {"selected_endpoint",
                 result.final_endpoint},
                {"attempts", result.attempts},
                {"fallback_used", result.fallback_used},
                {"simulated_dispatch", true}
            });
        });

    std::cout
        << "CachePilot HTTP Gateway listening on "
           "127.0.0.1:8080\n";

    if (!server.listen("127.0.0.1", 8080)) {
        std::cerr << "Failed to listen on 127.0.0.1:8080\n";
        return 1;
    }

    return 0;
}