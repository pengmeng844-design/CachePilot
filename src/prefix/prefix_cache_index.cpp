#include "cachepilot/prefix/prefix_cache_index.hpp"

#include <algorithm>
#include <stdexcept>
#include <utility>

namespace cachepilot::prefix {

namespace {

constexpr std::uint64_t kFnvOffsetBasis = 14695981039346656037ULL;
constexpr std::uint64_t kFnvPrime = 1099511628211ULL;

std::uint64_t mix64(std::uint64_t x) noexcept {
    x += 0x9e3779b97f4a7c15ULL;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}

std::uint8_t tier_bit(CacheTier tier) noexcept {
    return static_cast<std::uint8_t>(1U << static_cast<std::uint8_t>(tier));
}

struct ActiveInstanceState {
    TierHitCounts hits;
    bool still_device = true;
    bool still_cpu_local = true;
    bool still_cpu_share = true;
    bool still_disk = true;
};

}  // namespace

PrefixCacheIndex::PrefixCacheIndex(std::size_t block_size) : block_size_(block_size) {
    if (block_size_ == 0) {
        throw std::invalid_argument("PrefixCacheIndex block_size must be greater than 0");
    }
}

std::uint64_t PrefixCacheIndex::root_hash(std::string_view model_id) noexcept {
    std::uint64_t h = kFnvOffsetBasis;
    for (unsigned char c : model_id) {
        h ^= static_cast<std::uint64_t>(c);
        h *= kFnvPrime;
    }
    return mix64(h);
}

std::uint64_t PrefixCacheIndex::next_block_hash(
    std::uint64_t prev_hash,
    std::span<const std::int32_t> block) noexcept {
    std::uint64_t h = prev_hash ^ kFnvOffsetBasis;
    h *= kFnvPrime;
    for (std::int32_t token : block) {
        h ^= static_cast<std::uint64_t>(static_cast<std::uint32_t>(token));
        h *= kFnvPrime;
    }
    return mix64(h);
}

std::size_t PrefixCacheIndex::insert(std::string_view model_id,
                                     std::string_view instance_id,
                                     CacheTier tier,
                                     std::span<const std::int32_t> tokens) {
    if (instance_id.empty() || tokens.size() < block_size_) {
        return 0;
    }

    const std::size_t num_blocks = tokens.size() / block_size_;
    const std::uint8_t bit = tier_bit(tier);
    std::uint64_t h = root_hash(model_id);

    for (std::size_t b = 0; b < num_blocks; ++b) {
        const auto block = tokens.subspan(b * block_size_, block_size_);
        h = next_block_hash(h, block);
        blocks_[h].instance_tiers[std::string(instance_id)] |= bit;
    }
    return num_blocks;
}

std::size_t PrefixCacheIndex::evict(std::string_view model_id,
                                    std::string_view instance_id,
                                    CacheTier tier,
                                    std::span<const std::int32_t> tokens) {
    if (instance_id.empty() || tokens.size() < block_size_) {
        return 0;
    }

    const std::size_t num_blocks = tokens.size() / block_size_;
    const std::uint8_t bit = tier_bit(tier);
    std::uint64_t h = root_hash(model_id);
    std::size_t updated_blocks = 0;

    for (std::size_t b = 0; b < num_blocks; ++b) {
        const auto block = tokens.subspan(b * block_size_, block_size_);
        h = next_block_hash(h, block);

        auto block_it = blocks_.find(h);
        if (block_it == blocks_.end()) {
            continue;
        }
        auto inst_it = block_it->second.instance_tiers.find(std::string(instance_id));
        if (inst_it == block_it->second.instance_tiers.end()) {
            continue;
        }
        if ((inst_it->second & bit) != 0) {
            inst_it->second &= static_cast<std::uint8_t>(~bit);
            ++updated_blocks;
            if (inst_it->second == 0) {
                block_it->second.instance_tiers.erase(inst_it);
            }
            if (block_it->second.instance_tiers.empty()) {
                blocks_.erase(block_it);
            }
        }
    }
    return updated_blocks;
}

void PrefixCacheIndex::clear_instance(std::string_view instance_id) {
    if (instance_id.empty()) {
        return;
    }
    const std::string key(instance_id);
    for (auto it = blocks_.begin(); it != blocks_.end();) {
        it->second.instance_tiers.erase(key);
        if (it->second.instance_tiers.empty()) {
            it = blocks_.erase(it);
        } else {
            ++it;
        }
    }
}

std::vector<InstanceHit> PrefixCacheIndex::query(
    std::string_view model_id,
    std::span<const std::int32_t> tokens) const {
    const std::size_t num_blocks = tokens.size() / block_size_;
    if (num_blocks == 0) {
        return {};
    }

    std::unordered_map<std::string, ActiveInstanceState> states;
    std::uint64_t h = root_hash(model_id);

    for (std::size_t b = 0; b < num_blocks; ++b) {
        const auto block = tokens.subspan(b * block_size_, block_size_);
        h = next_block_hash(h, block);

        const auto block_it = blocks_.find(h);
        if (block_it == blocks_.end()) {
            break;
        }

        const auto& holders = block_it->second.instance_tiers;
        if (b == 0) {
            for (const auto& [inst, mask] : holders) {
                ActiveInstanceState st;
                const bool dev = (mask & tier_bit(CacheTier::Device)) != 0;
                const bool cpu_l = dev || ((mask & tier_bit(CacheTier::CpuLocal)) != 0);
                const bool cpu_s = cpu_l || ((mask & tier_bit(CacheTier::CpuShare)) != 0);
                const bool dsk = cpu_s || ((mask & tier_bit(CacheTier::Disk)) != 0);

                st.still_device = dev;
                st.still_cpu_local = cpu_l;
                st.still_cpu_share = cpu_s;
                st.still_disk = dsk;

                if (dev) st.hits.device_tokens += block_size_;
                if (cpu_l) st.hits.cpu_local_tokens += block_size_;
                if (cpu_s) st.hits.cpu_share_tokens += block_size_;
                if (dsk) {
                    st.hits.disk_tokens += block_size_;
                    st.hits.total_matched_tokens += block_size_;
                }
                states.emplace(inst, st);
            }
            continue;
        }

        for (auto& [inst, st] : states) {
            if (!st.still_disk) {
                continue;
            }
            const auto inst_it = holders.find(inst);
            if (inst_it == holders.end()) {
                st.still_device = false;
                st.still_cpu_local = false;
                st.still_cpu_share = false;
                st.still_disk = false;
                continue;
            }

            const std::uint8_t mask = inst_it->second;
            const bool dev = st.still_device && ((mask & tier_bit(CacheTier::Device)) != 0);
            const bool cpu_l = st.still_cpu_local &&
                               (dev || ((mask & tier_bit(CacheTier::CpuLocal)) != 0));
            const bool cpu_s = st.still_cpu_share &&
                               (cpu_l || ((mask & tier_bit(CacheTier::CpuShare)) != 0));
            const bool dsk = st.still_disk &&
                             (cpu_s || ((mask & tier_bit(CacheTier::Disk)) != 0));

            st.still_device = dev;
            st.still_cpu_local = cpu_l;
            st.still_cpu_share = cpu_s;
            st.still_disk = dsk;

            if (dev) st.hits.device_tokens += block_size_;
            if (cpu_l) st.hits.cpu_local_tokens += block_size_;
            if (cpu_s) st.hits.cpu_share_tokens += block_size_;
            if (dsk) {
                st.hits.disk_tokens += block_size_;
                st.hits.total_matched_tokens += block_size_;
            }
        }
    }

    std::vector<InstanceHit> results;
    results.reserve(states.size());
    for (auto& [inst, st] : states) {
        if (st.hits.total_matched_tokens > 0) {
            results.push_back(InstanceHit{inst, st.hits});
        }
    }

    std::sort(results.begin(), results.end(), [](const InstanceHit& a, const InstanceHit& b) {
        if (a.hits.total_matched_tokens != b.hits.total_matched_tokens) {
            return a.hits.total_matched_tokens > b.hits.total_matched_tokens;
        }
        return a.instance_id < b.instance_id;
    });

    return results;
}

}  // namespace cachepilot::prefix