#include "cachepilot/conductor/conductor_cache_query.hpp"
#include "cachepilot/detail/identifier.hpp"
#include "cachepilot/gateway/cachepilot_router.hpp"

#include <httplib.h>
#include <nlohmann/json.hpp>
#include <pthread.h>
#include <signal.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <functional>
#include <iostream>
#include <limits>
#include <memory>
#include <semaphore>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {

using nlohmann::json;
using namespace cachepilot;
using namespace std::chrono_literals;

constexpr std::size_t kMaxBodyBytes = 128 * 1024;
constexpr int kWorkers = 4;
constexpr int kWaiting = 32;
constexpr char kBindAddress[] = "127.0.0.1";

// Older cpp-httplib releases use void enqueue, newer ones use bool.
// Acquire at the acceptor so that excess work stays in the kernel backlog.
class BoundedQueue final : public httplib::TaskQueue {
    using Job = std::function<void()>;
    using Return = decltype(std::declval<httplib::TaskQueue&>().enqueue(std::declval<Job>()));
    using Slots = std::counting_semaphore<kWorkers + kWaiting>;

    struct Permit {
        explicit Permit(Slots& slots) : slots_(slots) { slots_.acquire(); }
        ~Permit() { slots_.release(); }
        Slots& slots_;
    };

public:
    Return enqueue(Job job) override {
        auto permit = std::make_shared<Permit>(slots_);
        return pool_.enqueue([permit = std::move(permit), job = std::move(job)] { job(); });
    }

    void shutdown() override { pool_.shutdown(); }

private:
    Slots slots_{kWorkers + kWaiting};
    httplib::ThreadPool pool_{kWorkers};
};

void send_json(httplib::Response& response, int status, const json& body) {
    response.status = status;
    response.set_content(body.dump(), "application/json");
}

template <class T>
T setting(const char* key, T fallback, T minimum, T maximum) {
    const char* raw = std::getenv(key);
    if (!raw) return fallback;
    const std::string_view input(raw);
    T value{};
    const auto* end = input.data() + input.size();
    const auto parsed = std::from_chars(input.data(), end, value);
    if (parsed.ec != std::errc{} || parsed.ptr != end || value < minimum || value > maximum) {
        throw std::invalid_argument(std::string(key) + " is outside the supported range");
    }
    return value;
}

bool json_media_type(std::string_view value) {
    value = value.substr(0, value.find(';'));
    while (!value.empty() && (value.back() == ' ' || value.back() == '\t')) value.remove_suffix(1);
    constexpr std::string_view expected = "application/json";
    return value.size() == expected.size() &&
           std::equal(value.begin(), value.end(), expected.begin(), [](char a, char b) {
               return (a >= 'A' && a <= 'Z' ? a + ('a' - 'A') : a) == b;
           });
}

httplib::Server::HandlerResponse check_headers(const httplib::Request& request,
                                               httplib::Response& response) {
    using Result = httplib::Server::HandlerResponse;
    auto reject = [&](int code, const char* why) {
        send_json(response, code, {{"error", why}});
        return Result::Handled;
    };
    if (request.has_header("Transfer-Encoding") || request.has_header("Content-Encoding")) {
        return reject(415, "Only uncompressed fixed-length requests are supported");
    }
    const auto lengths = request.get_header_value_count("Content-Length");
    if (lengths > 1) return reject(400, "Repeated Content-Length");
    if (lengths) {
        const auto text = request.get_header_value("Content-Length");
        std::size_t length = 0;
        const auto* end = text.data() + text.size();
        const auto parsed = std::from_chars(text.data(), end, length);
        if (parsed.ec != std::errc{} || parsed.ptr != end) {
            return reject(400, "Invalid Content-Length");
        }
        if (length > kMaxBodyBytes) return reject(413, "Request body too large");
    }
    if (request.method == "POST" && request.path == "/v1/route") {
        if (!lengths) return reject(411, "Content-Length is required");
        if (request.get_header_value_count("Content-Type") != 1 ||
            !json_media_type(request.get_header_value("Content-Type"))) {
            return reject(415, "Expected application/json");
        }
    }
    return Result::Unhandled;
}

struct BadRequest {
    const char* message;
};

struct ParsedRequest {
    std::string id;
    std::string model;
    std::vector<std::int32_t> tokens;
    double slo = 500.0;
};

ParsedRequest parse_request(const std::string& input) {
    if (input.empty() || input.size() > kMaxBodyBytes) throw BadRequest{"Invalid request size"};
    using Event = json::parse_event_t;
    constexpr std::array<std::string_view, 4> allowed{"request_id", "model_id", "tokens",
                                                      "slo_ttft_ms"};
    unsigned seen = 0;
    std::size_t elements = 0;
    auto check = [&](int depth, Event event, json& value) {
        if (depth > 2 || (event == Event::object_start && depth != 0) ||
            (event == Event::array_start && depth != 1)) {
            throw BadRequest{"Nested objects or arrays are not supported"};
        }
        if (event == Event::key) {
            const auto& name = value.get_ref<const std::string&>();
            const auto it = std::find(allowed.begin(), allowed.end(), name);
            if (it == allowed.end()) throw BadRequest{"Unknown request field"};
            const unsigned bit = 1U << static_cast<unsigned>(it - allowed.begin());
            if (seen & bit) throw BadRequest{"Duplicate request field"};
            seen |= bit;
        }
        if (event == Event::value && depth == 2 && ++elements > conductor::kMaxQueryTokens) {
            throw BadRequest{"Too many tokens"};
        }
        return true;
    };
    const auto body = json::parse(input, check, false);
    if (!body.is_object()) throw BadRequest{"Expected a JSON object"};
    auto identifier = [&](const char* key) -> const std::string& {
        const auto it = body.find(key);
        if (it == body.end() || !it->is_string()) throw BadRequest{"Missing string identifier"};
        const auto& id = it->get_ref<const std::string&>();
        if (!detail::valid_identifier(id, conductor::kMaxIdBytes)) {
            throw BadRequest{"Invalid identifier"};
        }
        return id;
    };
    ParsedRequest out;
    out.id = identifier("request_id");
    out.model = identifier("model_id");
    const auto values = body.find("tokens");
    if (values == body.end() || !values->is_array() || values->empty() ||
        values->size() > conductor::kMaxQueryTokens) {
        throw BadRequest{"Expected 1 to 8192 tokens"};
    }
    out.tokens.reserve(values->size());
    for (const auto& value : *values) {
        using Limits = std::numeric_limits<std::int32_t>;
        if (value.is_number_unsigned()) {
            const auto n = value.get<std::uint64_t>();
            if (n > static_cast<std::uint64_t>(Limits::max())) throw BadRequest{"Token too large"};
            out.tokens.push_back(static_cast<std::int32_t>(n));
        } else if (value.is_number_integer()) {
            const auto n = value.get<std::int64_t>();
            if (n < Limits::min() || n > Limits::max()) throw BadRequest{"Token outside int32"};
            out.tokens.push_back(static_cast<std::int32_t>(n));
        } else {
            throw BadRequest{"Every token must be an integer"};
        }
    }
    if (const auto it = body.find("slo_ttft_ms"); it != body.end()) {
        if (!it->is_number()) throw BadRequest{"Expected numeric SLO"};
        out.slo = it->get<double>();
        if (!std::isfinite(out.slo) || out.slo <= 0.0) throw BadRequest{"Invalid SLO"};
    }
    return out;
}

void route(gateway::CachePilotRouter& router, const httplib::Request& request,
           httplib::Response& response) {
    ParsedRequest parsed;
    try {
        parsed = parse_request(request.body);
    } catch (const BadRequest& e) {
        send_json(response, 400, {{"error", e.message}});
        return;
    } catch (const json::exception&) {
        send_json(response, 400, {{"error", "Invalid JSON"}});
        return;
    }

    const scheduler::SchedulingRequest input{std::move(parsed.id), std::move(parsed.model),
                                              parsed.tokens.size(), parsed.tokens, parsed.slo};
    const auto result = router.handle_request(input, [](const auto&, const auto&) {
        return gateway::DispatchResult{true, 0.0, {}};
    });
    if (!result.ok) {
        send_json(response, 503, {{"ok", false},
                                  {"error", "No request could be routed"},
                                  {"attempts", result.attempts},
                                  {"fallback_reason", result.fallback_reason}});
        return;
    }
    send_json(response, 200, {{"ok", true},
                              {"request_id", input.request_id},
                              {"selected_instance_id", result.final_instance_id},
                              {"selected_endpoint", result.final_endpoint},
                              {"attempts", result.attempts},
                              {"fallback_used", result.fallback_used},
                              {"fallback_reason", result.fallback_reason},
                              {"simulated_dispatch", true}});
}

int serve() {
    sigset_t shutdown_signals;
    sigemptyset(&shutdown_signals);
    sigaddset(&shutdown_signals, SIGINT);
    sigaddset(&shutdown_signals, SIGTERM);
    if (pthread_sigmask(SIG_BLOCK, &shutdown_signals, nullptr) != 0 ||
        signal(SIGPIPE, SIG_IGN) == SIG_ERR) {
        throw std::runtime_error("failed to initialize process signals");
    }
    const int requested = setting("CACHEPILOT_HTTP_PORT", 8080, 0, 65535);
    gateway::RouterConfig routing;
    routing.collect_decision_trace = false;
    if (setting("CACHEPILOT_USE_CONDUCTOR", 0, 0, 1)) {
        conductor::ConductorConfig config;
        config.port = setting("CACHEPILOT_CONDUCTOR_PORT", 13333, 1, 65535);
        config.block_size = setting<std::size_t>(
            "CACHEPILOT_CONDUCTOR_BLOCK_SIZE", 16, 1,
            static_cast<std::size_t>(std::numeric_limits<std::int64_t>::max()));
        config.transfer_timeout = std::chrono::milliseconds(
            setting("CACHEPILOT_CONDUCTOR_TIMEOUT_MS", 300, 1, 30000));
        config.connect_timeout = std::min(100ms, config.transfer_timeout);
        routing.owned_cache_query = std::make_shared<conductor::ConductorCacheQuery>(config);
    }

    // These are static simulation fixtures. Dynamic deployments must use a
    // finite TTL and a real heartbeat source, not synthetic liveness reports.
    registry::NodeRegistry registry(std::chrono::milliseconds::max());
    for (int i = 0; i < 4; ++i) {
        registry.register_node({"node-" + std::to_string(i), "qwen-7b",
                                "127.0.0.1:" + std::to_string(8000 + i)});
    }
    prefix::PrefixCacheIndex index;
    metrics::MetricsCollector metrics;
    scheduler::SchedulingConfig config;
    config.collect_candidate_scores = false;
    scheduler::SchedulingEngine scheduler(config);
    gateway::CachePilotRouter router(registry, index, metrics, scheduler, std::move(routing));

    httplib::Server server;
    server.new_task_queue = [] { return new BoundedQueue; };
    server.set_read_timeout(2s);
    server.set_write_timeout(2s);
    server.set_keep_alive_max_count(1);
    server.set_payload_max_length(kMaxBodyBytes);
    server.set_pre_routing_handler(check_headers);
    server.set_exception_handler([](const httplib::Request&, httplib::Response& response,
                                    std::exception_ptr) {
        response.status = 500;
        response.set_content(R"({"error":"Internal routing error"})", "application/json");
    });
    server.set_error_handler([](const httplib::Request&, httplib::Response& response) {
        if (response.body.empty()) {
            send_json(response, response.status, {{"error", "HTTP request rejected"}});
        }
    });
    server.Get("/health", [](const httplib::Request&, httplib::Response& response) {
        send_json(response, 200, {{"status", "ok"}, {"mode", "simulated"}});
    });
    server.Post("/v1/route", [&router](const httplib::Request& request, httplib::Response& response) {
        route(router, request, response);
    });

    int port = requested;
    if (!requested) {
        port = server.bind_to_any_port(kBindAddress);
    } else if (!server.bind_to_port(kBindAddress, port)) {
        port = -1;
    }
    if (port < 1) throw std::runtime_error("failed to bind HTTP gateway");
    std::jthread signals([&](std::stop_token stop) {
        const timespec timeout{0, 100000000};
        while (!stop.stop_requested()) {
            if (sigtimedwait(&shutdown_signals, nullptr, &timeout) > 0) {
                while (!stop.stop_requested() && !server.is_running()) {
                    std::this_thread::sleep_for(1ms);
                }
                if (server.is_running()) server.stop();
                return;
            }
        }
    });
    std::cout << "CachePilot HTTP Gateway listening on " << kBindAddress << ':' << port
              << std::endl;
    return server.listen_after_bind() ? 0 : 1;
}

}  // namespace

int main() {
    try {
        return serve();
    } catch (const std::exception& error) {
        std::cerr << "CachePilot gateway error: " << error.what() << '\n';
        return 1;
    }
}
