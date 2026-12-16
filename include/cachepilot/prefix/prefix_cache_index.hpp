#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace cachepilot::prefix {

enum class CacheTier : std::uint8_t {
    Device = 0,
    CpuLocal = 1,
    CpuShare = 2,
    Disk = 3
};

struct TierHitCounts {
    std::size_t device_tokens = 0;
    std::size_t cpu_local_tokens = 0;
    std::size_t cpu_share_tokens = 0;
    std::size_t disk_tokens = 0;
    std::size_t total_matched_tokens = 0;
};

struct InstanceHit {
    std::string instance_id;
    TierHitCounts hits;
};

class PrefixCacheIndex {
public:
    explicit PrefixCacheIndex(std::size_t block_size = 16);

    std::size_t block_size() const noexcept { return block_size_; }
    std::size_t indexed_block_count() const noexcept { return blocks_.size(); }

    std::size_t insert(std::string_view model_id,
                       std::string_view instance_id,
                       CacheTier tier,
                       std::span<const std::int32_t> tokens);

    std::size_t evict(std::string_view model_id,
                      std::string_view instance_id,
                      CacheTier tier,
                      std::span<const std::int32_t> tokens);

    void clear_instance(std::string_view instance_id);

    std::vector<InstanceHit> query(std::string_view model_id,
                                   std::span<const std::int32_t> tokens) const;

private:
    struct BlockEntry {
        std::unordered_map<std::string, std::uint8_t> instance_tiers;
    };

    static std::uint64_t root_hash(std::string_view model_id) noexcept;
    static std::uint64_t next_block_hash(std::uint64_t prev_hash,
                                         std::span<const std::int32_t> block) noexcept;

    std::size_t block_size_;
    std::unordered_map<std::uint64_t, BlockEntry> blocks_;
};

}  // namespace cachepilot::prefix