#include "cachepilot/gateway/cachepilot_router.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <limits>
#include <map>
#include <random>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {
using namespace cachepilot;
using namespace std::chrono_literals;
using prefix::CacheTier;
using prefix::PrefixCacheIndex;
using registry::NodeStatus;
using Tokens = std::vector<std::int32_t>;

TEST(PrefixBoundary, MixedTiersCanResumeFasterStorageWithoutBridgingAGap) {
    PrefixCacheIndex index(2);
    const Tokens all{1, 2, 3, 4, 5, 6};
    const auto first = std::span(all).first(2);
    index.insert("m", "a", CacheTier::Device, all);
    index.insert("m", "a", CacheTier::CpuLocal, first);
    EXPECT_EQ(index.evict("m", "a", CacheTier::Device, first), 1U);
    auto hit = index.query("m", all);
    ASSERT_EQ(hit.size(), 1U);
    EXPECT_EQ(hit.front().hits, (prefix::TierHitCounts{0, 6, 6, 6, 6}));
    EXPECT_EQ(index.evict("m", "a", CacheTier::CpuLocal, first), 1U);
    EXPECT_TRUE(index.query("m", all).empty());
    EXPECT_EQ(index.indexed_block_count(), 2U);
    index.insert("m", "a", CacheTier::Disk, first);
    hit = index.query("m", all);
    ASSERT_EQ(hit.size(), 1U);
    EXPECT_EQ(hit.front().hits, (prefix::TierHitCounts{0, 0, 0, 6, 6}));
    index.clear_instance("a");
    EXPECT_EQ(index.indexed_block_count(), 0U);
}

TEST(PrefixBoundary, InvalidTierEmptyAndPartialBlocks) {
    PrefixCacheIndex index(2);
    const Tokens values{1, 2, 3};
    const auto invalid = static_cast<CacheTier>(255);
    EXPECT_THROW(index.insert("m", "a", invalid, values), std::invalid_argument);
    EXPECT_THROW(index.evict("m", "a", invalid, values), std::invalid_argument);
    EXPECT_EQ(index.insert("", "a", CacheTier::Device, values), 0U);
    EXPECT_EQ(index.insert("m", "", CacheTier::Device, values), 0U);
    EXPECT_EQ(index.insert("m", "a", CacheTier::Device, {}), 0U);
    EXPECT_TRUE(index.query("m", {}).empty());
    EXPECT_EQ(index.insert("m", "a", CacheTier::Device, values), 1U);
    EXPECT_EQ(index.insert("m", "a", CacheTier::Device, values), 1U);
    EXPECT_EQ(index.evict("m", "a", CacheTier::Device, values), 1U);
    EXPECT_EQ(index.evict("m", "a", CacheTier::Device, values), 0U);
    EXPECT_EQ(index.indexed_block_count(), 0U);
}

TEST(PrefixBoundary, CapacityFailureRollsBackMasksHoldersAndNewBranches) {
    prefix::PrefixIndexLimits limits;
    limits.max_holders_per_shard = 3;
    limits.max_blocks_per_shard = 4;
    PrefixCacheIndex index(1, limits);
    const Tokens path{1, 2, 3};
    const auto first = std::span(path).first(1);
    index.insert("m", "a", CacheTier::Disk, first);
    index.insert("m", "b", CacheTier::Disk, first);
    EXPECT_THROW(index.insert("m", "a", CacheTier::Device, path), std::length_error);
    EXPECT_EQ(index.indexed_block_count(), 1U);
    const auto saved = index.query("m", path);
    ASSERT_EQ(saved.size(), 2U);
    EXPECT_EQ(saved[0].hits, (prefix::TierHitCounts{0, 0, 0, 1, 1}));
    EXPECT_EQ(saved[1].hits, saved[0].hits);
    index.clear_instance("b");
    EXPECT_EQ(index.insert("m", "a", CacheTier::Device, path), 3U);
    EXPECT_EQ(index.indexed_block_count(), 3U);
    EXPECT_EQ(index.evict("m", "a", CacheTier::Device, path), 3U);
    EXPECT_EQ(index.indexed_block_count(), 1U);
}

TEST(PrefixBoundary, DeterministicDifferentialAgainstExactPhysicalBlocks) {
    // The oracle stores entire token prefixes. Intentionally slow, independent
    // of sharding, parent links, holder sorting and the production tier masks.
    using Key = std::pair<std::string, Tokens>;
    using EachTier = std::array<bool, 4>;
    std::map<Key, std::map<std::string, EachTier>> truth;
    PrefixCacheIndex index(2, {}, [](std::string_view, std::span<const std::int32_t>) noexcept {
        return std::uint64_t{0};
    });
    std::mt19937 rng(20261219);
    const std::array<std::string, 3> ids{"a", "b", "c"};
    const std::array<std::string, 2> models{"m", "other"};
    for (int round = 0; round < 900; ++round) {
        SCOPED_TRACE(round);
        const auto& id = ids[rng() % ids.size()];
        const auto& model = models[rng() % models.size()];
        const auto tier = rng() % 4;
        const auto op = rng() % 10;
        Tokens path(1 + rng() % 17);
        for (auto& t : path) t = static_cast<std::int32_t>(rng() % 3) - 1;
        if (op == 0) {
            index.clear_instance(id);
            for (auto& [key, holders] : truth) holders.erase(id);
        } else if (op < 9) {
            std::size_t changed = 0;
            for (std::size_t n = 2; n <= path.size(); n += 2) {
                Key key{model, Tokens(path.begin(), path.begin() + static_cast<long>(n))};
                if (op <= 5) {
                    truth[key][id][tier] = true;
                } else if (auto it = truth.find(key); it != truth.end()) {
                    auto holder = it->second.find(id);
                    if (holder != it->second.end() && holder->second[tier]) {
                        holder->second[tier] = false;
                        ++changed;
                        if (std::none_of(holder->second.begin(), holder->second.end(),
                                         [](bool v) { return v; })) it->second.erase(holder);
                    }
                }
            }
            if (op <= 5) {
                EXPECT_EQ(index.insert(model, id, static_cast<CacheTier>(tier), path),
                          path.size() / 2);
            } else {
                EXPECT_EQ(index.evict(model, id, static_cast<CacheTier>(tier), path), changed);
            }
        }
        std::erase_if(truth, [](const auto& item) { return item.second.empty(); });
        ASSERT_EQ(index.indexed_block_count(), truth.size());
        std::vector<prefix::InstanceHit> expected;
        for (const auto& instance : ids) {
            std::array<std::size_t, 4> levels{};
            for (unsigned level = 0; level < 4; ++level) {
                for (std::size_t n = 2; n <= path.size(); n += 2) {
                    Key key{model, Tokens(path.begin(), path.begin() + static_cast<long>(n))};
                    auto block = truth.find(key);
                    if (block == truth.end()) break;
                    auto holder = block->second.find(instance);
                    if (holder == block->second.end()) break;
                    bool accessible = false;
                    for (unsigned j = 0; j <= level; ++j) accessible |= holder->second[j];
                    if (!accessible) break;
                    levels[level] += 2;
                }
            }
            if (levels[3]) {
                expected.push_back({instance, {levels[0], levels[1], levels[2], levels[3], levels[3]}});
            }
        }
        std::stable_sort(expected.begin(), expected.end(), [](const auto& a, const auto& b) {
            return a.hits.total_matched_tokens > b.hits.total_matched_tokens;
        });
        ASSERT_EQ(index.query(model, path), expected);
    }
}

TEST(RegistryBoundary, ExactTtlOutOfOrderAndExtremeTimePoints) {
    using Time = registry::TimePoint;
    registry::NodeRegistry nodes(10ms);
    const Time zero{};
    ASSERT_TRUE(nodes.register_node({"n", "m", "old"}, zero));
    EXPECT_TRUE(nodes.heartbeat("n", zero + 1ms));
    EXPECT_FALSE(nodes.heartbeat("n", zero));
    EXPECT_EQ(nodes.get_healthy_candidates("m", zero + 11ms).size(), 1U);
    EXPECT_EQ(nodes.sweep_expired(zero + 11ms + 1ns), 1U);
    EXPECT_TRUE(nodes.heartbeat("n", zero + 1ms));
    EXPECT_TRUE(nodes.get_healthy_candidates("m", zero + 1ms).empty());
    EXPECT_TRUE(nodes.heartbeat("n", zero + 12ms));
    const auto prior = nodes.get_node("n");
    ASSERT_TRUE(prior);
    ASSERT_TRUE(nodes.register_node({"n", "m", "new"}, zero + 13ms));
    EXPECT_FALSE(nodes.unregister_if_current(*prior));
    EXPECT_FALSE(nodes.heartbeat_if_current(*prior, zero + 14ms));
    EXPECT_FALSE(nodes.mark_failed_if_current(*prior));
    EXPECT_FALSE(nodes.is_dispatchable(*prior, zero + 13ms));
    EXPECT_FALSE(nodes.set_status("n", static_cast<NodeStatus>(99)));
    ASSERT_TRUE(nodes.register_node({"far", "m", "nostamp"}, Time::min()));
    EXPECT_EQ(nodes.sweep_expired(Time::max()), 2U);
    registry::NodeRegistry indefinite(std::chrono::milliseconds::max());
    ASSERT_TRUE(indefinite.register_node({"far", "m", "end"}, Time::min()));
    EXPECT_EQ(indefinite.sweep_expired(Time::max()), 0U);
}

TEST(MetricsBoundary, LoadAgeIsIndependentAndEpochIsValid) {
    metrics::MetricsCollector collector(20);
    const metrics::TimePoint zero{};
    collector.update_node_load("n", 4, 0.5, zero);
    collector.record_ttft("n", 10.0, zero + 10s);
    EXPECT_FALSE(collector.is_stale("n", 1s, zero + 1s));
    EXPECT_TRUE(collector.is_stale("n", 1s, zero + 1s + 1ns));
    collector.update_node_load("n", 7, 0.2, zero - 1s);
    auto s = collector.get_metrics("n");
    ASSERT_TRUE(s);
    EXPECT_EQ(s->queue_depth, 4U);
    EXPECT_EQ(s->updated_at, zero + 10s);
    EXPECT_EQ(s->load_updated_at, zero);
    collector.record_ttft("only", 4.0, zero + 1s);
    EXPECT_TRUE(collector.is_stale("only", 1s, zero + 1s));
    collector.update_node_load("extreme", 0, 0, metrics::TimePoint::min());
    EXPECT_TRUE(collector.is_stale("extreme", 1s, metrics::TimePoint::max()));
}

TEST(MetricsBoundary, ExactNearestRankFiniteSamplesAndExtremeMeans) {
    metrics::MetricsCollector collector(20);
    const auto nan = std::numeric_limits<double>::quiet_NaN();
    const auto infinity = std::numeric_limits<double>::infinity();
    for (double invalid : {nan, infinity, -infinity}) {
        collector.record_ttft("ignored", invalid);
        collector.update_node_load("ignored", 0, invalid);
    }
    collector.record_ttft("ignored", -1);
    EXPECT_FALSE(collector.get_metrics("ignored"));
    for (int i = 0; i <= 20; ++i) collector.record_ttft("n", i);
    const auto snapshot = collector.get_metrics("n");
    ASSERT_TRUE(snapshot);
    EXPECT_EQ(snapshot->ttft_sample_count, 20U);
    EXPECT_DOUBLE_EQ(snapshot->recent_p95_ttft_ms, 19);
    EXPECT_DOUBLE_EQ(snapshot->recent_avg_ttft_ms, 10.5);
    collector.record_ttft("huge", std::numeric_limits<double>::max());
    collector.record_ttft("huge", std::numeric_limits<double>::max());
    const auto huge = collector.get_metrics("huge");
    ASSERT_TRUE(huge);
    EXPECT_TRUE(std::isfinite(huge->recent_avg_ttft_ms));
    EXPECT_THROW(metrics::MetricsCollector(65537), std::invalid_argument);
}

class SyntheticQuery final : public prefix::CacheQuery {
public:
    mutable unsigned calls = 0;
    prefix::CacheQueryResult result;
    bool raise = false;
    prefix::CacheQueryResult query(std::string_view, std::span<const std::int32_t>) const override {
        ++calls;
        if (raise) throw 7;
        return result;
    }
};

TEST(SchedulerBoundary, RejectsMalformedHitsAndFallsBackOnProviderExceptions) {
    scheduler::SchedulingEngine engine;
    metrics::MetricsCollector metrics;
    const std::vector<registry::NodeInfo> nodes{{"a", "m", "first"}, {"b", "m", "second"}};
    const Tokens tokens(16, 0);
    const scheduler::SchedulingRequest req{"r", "m", 16, tokens, 180};
    SyntheticQuery query;
    for (auto h : {prefix::TierHitCounts{16, 8, 8, 8, 8},
                   prefix::TierHitCounts{16, 16, 16, 16, 15},
                   prefix::TierHitCounts{17, 17, 17, 17, 17}}) {
        query.result = {true, {{"b", h}}, {}};
        const auto d = engine.select(req, nodes, query, metrics);
        EXPECT_TRUE(d.success);
        EXPECT_EQ(d.fallback_reason, "cache_query_failed");
        EXPECT_EQ(d.selected_instance_id, "a");
    }
    query.result = {true, {{"b", {}}, {"b", {}}}, {}};
    EXPECT_TRUE(engine.select(req, nodes, query, metrics).fallback_used);
    query.raise = true;
    EXPECT_TRUE(engine.select(req, nodes, query, metrics).fallback_used);
    scheduler::SchedulingRequest length_only{"meta", "m", 16, {}, 180};
    EXPECT_FALSE(engine.select(length_only, nodes, query, metrics).fallback_used);
    EXPECT_EQ(query.calls, 5U);
    length_only.prompt_tokens = 0;
    EXPECT_EQ(engine.select(length_only, nodes, query, metrics).fallback_reason, "invalid_request");
}

TEST(SchedulerBoundary, PendingAdditionSaturatesAndIneligibleNodesAreIgnored) {
    scheduler::SchedulingEngine engine;
    metrics::MetricsCollector metrics;
    PrefixCacheIndex index;
    const auto now = metrics::Clock::now();
    const std::vector<registry::NodeInfo> nodes{
        {"wrong", "x", "x"}, {"drain", "m", "y", NodeStatus::Draining},
        {"a", "m", "hot"}, {"b", "m", "idle"}};
    metrics.update_node_load("a", std::numeric_limits<std::size_t>::max(), 0.0, now);
    metrics.on_request_dispatched("a");
    metrics.update_node_load("b", 1, 0.1, now);
    const Tokens tokens(16, 1);
    scheduler::SchedulingRequest request{"r", "m", 16, tokens, 180};
    for (auto strategy : {scheduler::SchedulingStrategy::LeastLoaded,
                          scheduler::SchedulingStrategy::CacheSloAdaptive}) {
        engine.set_strategy(strategy);
        const auto d = engine.select(request, nodes, index, metrics, now);
        ASSERT_TRUE(d.success);
        ASSERT_EQ(d.candidate_scores.size(), 2U);
        EXPECT_EQ(d.selected_instance_id, "b");
        EXPECT_TRUE(std::isfinite(d.candidate_scores[0].total_score));
        EXPECT_GT(d.candidate_scores[0].queue_penalty_ms, 1000.0);
    }
    request.slo_ttft_ms = std::numeric_limits<double>::quiet_NaN();
    EXPECT_FALSE(engine.select(request, nodes, index, metrics).success);
    scheduler::SchedulingConfig bad;
    bad.alpha_cache = std::numeric_limits<double>::infinity();
    EXPECT_THROW((scheduler::SchedulingEngine{bad}), std::invalid_argument);
    EXPECT_THROW(engine.set_strategy(static_cast<scheduler::SchedulingStrategy>(99)),
                 std::invalid_argument);
}

TEST(SchedulerBoundary, FreshLoadPreferredToMissingOrStalePeer) {
    const auto now = metrics::Clock::now();
    metrics::MetricsCollector metrics;
    metrics.update_node_load("stale", 0, 0, now - 6s);
    metrics.record_ttft("stale", 0, now);
    metrics.update_node_load("fresh", 0, 0.01, now);
    const std::vector<registry::NodeInfo> nodes{
        {"none", "m", "a"}, {"stale", "m", "b"}, {"fresh", "m", "c"}};
    scheduler::SchedulingEngine engine;
    PrefixCacheIndex index;
    const scheduler::SchedulingRequest request{"r", "m", 16, {}, 500};
    for (auto strategy : {scheduler::SchedulingStrategy::LeastLoaded,
                          scheduler::SchedulingStrategy::CacheSloAdaptive}) {
        engine.set_strategy(strategy);
        EXPECT_EQ(engine.select(request, nodes, index, metrics, now).selected_instance_id, "fresh");
    }
}

TEST(RouterBoundary, MaxRetriesNeverWrapsAndQueryRunsOnceAcrossDispatchFailures) {
    registry::NodeRegistry registry;
    PrefixCacheIndex index;
    metrics::MetricsCollector metrics;
    scheduler::SchedulingEngine scheduler;
    ASSERT_TRUE(registry.register_node({"a", "m", "first"}));
    ASSERT_TRUE(registry.register_node({"b", "m", "second"}));
    SyntheticQuery query;
    query.raise = true;
    gateway::RouterConfig config;
    config.cache_query = &query;
    config.max_retries = std::numeric_limits<std::size_t>::max();
    gateway::CachePilotRouter router(registry, index, metrics, scheduler, config);
    const Tokens tokens(16, 3);
    const scheduler::SchedulingRequest req{"r", "m", 16, tokens, 180};
    const auto d = router.handle_request(req, [](const auto& node, const auto&) {
        return gateway::DispatchResult{node.instance_id == "b", 5, {}};
    });
    ASSERT_TRUE(d.ok);
    EXPECT_EQ(d.attempts, 2U);
    EXPECT_EQ(query.calls, 1U);
    EXPECT_EQ(d.final_instance_id, "b");
    ASSERT_EQ(d.decision_trace.size(), 2U);
    EXPECT_EQ(d.decision_trace[0].fallback_reason, "cache_query_failed");
}

TEST(RouterBoundary, NonretryableFailureAndInvalidMeasurementDoNotDuplicateDispatch) {
    registry::NodeRegistry registry;
    PrefixCacheIndex index;
    metrics::MetricsCollector metrics;
    scheduler::SchedulingEngine scheduler;
    ASSERT_TRUE(registry.register_node({"a", "m", "first"}));
    ASSERT_TRUE(registry.register_node({"b", "m", "second"}));
    gateway::CachePilotRouter router(registry, index, metrics, scheduler);
    const Tokens tokens(16, 0);
    const scheduler::SchedulingRequest req{"r", "m", 16, tokens, 180};
    auto failed = router.handle_request(req, [](const auto&, const auto&) {
        return gateway::DispatchResult{false, 0, "unknown outcome", false, false};
    });
    EXPECT_FALSE(failed.ok);
    EXPECT_EQ(failed.attempts, 1U);
    EXPECT_EQ(failed.fallback_reason, "dispatch_not_retryable");
    EXPECT_EQ(registry.get_healthy_candidates("m").size(), 2U);
    auto sent = router.handle_request(req, [](const auto&, const auto&) {
        return gateway::DispatchResult{true, std::numeric_limits<double>::quiet_NaN(), {}};
    });
    ASSERT_TRUE(sent.ok);
    EXPECT_FALSE(sent.ttft_valid);
    EXPECT_EQ(sent.attempts, 1U);
    const auto s = metrics.get_metrics(sent.final_instance_id);
    ASSERT_TRUE(s);
    EXPECT_EQ(s->ttft_sample_count, 0U);
    EXPECT_EQ(s->inflight_requests, 0U);
}

}  // namespace
