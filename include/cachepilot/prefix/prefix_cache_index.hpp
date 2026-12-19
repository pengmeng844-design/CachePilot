#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace cachepilot::prefix {

enum class CacheTier : std::uint8_t {
    Device = 0,
    CpuLocal = 1,
    CpuShare = 2,
    Disk = 3
};

// Each field describes the longest contiguous prefix accessible at that
// tier or any faster tier. These lengths must never be summed.
struct TierHitCounts {
    std::size_t device_tokens = 0;
    std::size_t cpu_local_tokens = 0;
    std::size_t cpu_share_tokens = 0;
    std::size_t disk_tokens = 0;
    std::size_t total_matched_tokens = 0;

    bool operator==(const TierHitCounts&) const = default;
};

struct InstanceHit {
    std::string instance_id;
    TierHitCounts hits;

    bool operator==(const InstanceHit&) const = default;
};

// Optional per-query work counters. No shared telemetry on the hot path.
struct PrefixQueryStats {
    std::size_t blocks_examined = 0;
    std::size_t block_key_comparisons = 0;
    std::size_t holder_probes = 0;
};

struct PrefixIndexLimits {
    std::size_t max_request_tokens = 1U << 20;
    std::size_t max_blocks_per_shard = 1U << 17;
    std::size_t max_tokens_per_shard = 1U << 22;
    std::size_t max_holders_per_shard = 1U << 18;
    std::size_t max_id_bytes = 256;
};

class PrefixCacheIndex {
public:
    // The hash selects a lock shard only. It must be deterministic and
    // thread-safe. Null selects the built-in hash.
    using ShardHash = std::uint64_t (*)(std::string_view,
                                        std::span<const std::int32_t>) noexcept;

    explicit PrefixCacheIndex(std::size_t block_size = 16);
    PrefixCacheIndex(std::size_t block_size, PrefixIndexLimits limits,
                     ShardHash hash = nullptr);
    ~PrefixCacheIndex();
    PrefixCacheIndex(const PrefixCacheIndex&) = delete;
    PrefixCacheIndex& operator=(const PrefixCacheIndex&) = delete;

    std::size_t block_size() const noexcept { return block_size_; }
    std::size_t indexed_block_count() const noexcept;

    // Inserts complete physical blocks. Repeating a report is idempotent.
    // A limit violation throws length_error without committing a partial path.
    std::size_t insert(std::string_view model_id, std::string_view instance_id,
                       CacheTier tier, std::span<const std::int32_t> tokens);

    // Removes the specified tier from each physical block of this path,
    // including blocks shared with other prompts. Descendants remain stored
    // but cannot be matched through a gap.
    std::size_t evict(std::string_view model_id, std::string_view instance_id,
                      CacheTier tier, std::span<const std::int32_t> tokens);

    void clear_instance(std::string_view instance_id);

    std::vector<InstanceHit> query(std::string_view model_id,
                                   std::span<const std::int32_t> tokens) const;

    std::vector<InstanceHit> query_with_stats(std::string_view model_id,
                                              std::span<const std::int32_t> tokens,
                                              PrefixQueryStats& stats) const;

private:
    std::vector<InstanceHit> query_impl(std::string_view model_id,
                                        std::span<const std::int32_t> tokens,
                                        PrefixQueryStats* stats) const;
    struct Impl;
    const std::size_t block_size_;
    std::unique_ptr<Impl> impl_;
};

}  // namespace cachepilot::prefix
