#include "cachepilot/prefix/prefix_cache_index.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <iterator>
#include <list>
#include <map>
#include <mutex>
#include <shared_mutex>
#include <stdexcept>
#include <utility>

namespace cachepilot::prefix {
namespace {

using Tokens = std::span<const std::int32_t>;
constexpr std::size_t kShards = 8;

std::uint64_t shard_hash(std::string_view model, Tokens first) noexcept {
    std::uint64_t hash = 14695981039346656037ULL;
    for (unsigned char c : model) {
        hash = (hash ^ c) * 1099511628211ULL;
    }
    for (auto token : first) {
        hash = (hash ^ static_cast<std::uint32_t>(token)) * 1099511628211ULL;
    }
    hash ^= hash >> 33;
    hash *= 0xff51afd7ed558ccdULL;
    return hash ^ (hash >> 33);
}

std::uint8_t tier_bit(CacheTier tier) {
    const auto value = static_cast<unsigned>(tier);
    if (value > static_cast<unsigned>(CacheTier::Disk)) {
        throw std::invalid_argument("invalid cache tier");
    }
    return static_cast<std::uint8_t>(1U << value);
}

struct Probe {
    Tokens values;
    PrefixQueryStats* stats;
};

struct BlockLess {
    using is_transparent = void;

    bool operator()(Tokens a, Tokens b) const noexcept {
        return std::lexicographical_compare(a.begin(), a.end(), b.begin(), b.end());
    }

    bool operator()(Tokens a, Probe b) const noexcept {
        if (b.stats) ++b.stats->block_key_comparisons;
        return (*this)(a, b.values);
    }

    bool operator()(Probe a, Tokens b) const noexcept {
        if (a.stats) ++a.stats->block_key_comparisons;
        return (*this)(a.values, b);
    }
};

struct Holder {
    std::shared_ptr<const std::string> id;
    std::uint8_t mask;
};

// Ownership is flat so destroying a million-token chain never recurses
// through child pointers. All links are local to one locked shard.
struct Block;
using Arena = std::list<Block>;
using Children = std::map<std::vector<std::int32_t>, Block*, BlockLess>;

struct Block {
    Children children;
    std::vector<Holder> holders;
    Block* parent = nullptr;
    Children::iterator incoming{};
    Arena::iterator location{};

    auto lower(std::string_view id) {
        return std::lower_bound(holders.begin(), holders.end(), id,
                                [](const Holder& h, std::string_view key) {
                                    return *h.id < key;
                                });
    }

    std::uint8_t mask(std::string_view id) const {
        const auto pos = std::lower_bound(
            holders.begin(), holders.end(), id,
            [](const Holder& h, std::string_view key) { return *h.id < key; });
        return pos == holders.end() || *pos->id != id ? 0 : pos->mask;
    }

    bool unused() const noexcept { return children.empty() && holders.empty(); }
};

struct Model {
    Block root;
    Arena arena;

    Block* append(Block& parent, Tokens values) {
        auto& node = arena.emplace_back();
        node.parent = &parent;
        node.location = std::prev(arena.end());
        try {
            node.incoming = parent.children.emplace(
                std::vector<std::int32_t>(values.begin(), values.end()), &node).first;
        } catch (...) {
            arena.pop_back();
            throw;
        }
        return &node;
    }

    void prune(Block& leaf) noexcept {
        leaf.parent->children.erase(leaf.incoming);
        arena.erase(leaf.location);
    }
};

struct alignas(64) Shard {
    mutable std::shared_mutex mutex;
    std::map<std::string, Model, std::less<>> models;
    std::size_t blocks = 0;
    std::size_t holders = 0;
};

struct Change {
    Block* node;
    std::uint8_t previous;
};

void extend(TierHitCounts& h, std::uint8_t mask, std::size_t before,
            std::size_t after) noexcept {
    if (h.device_tokens == before && (mask & 1U)) h.device_tokens = after;
    if (h.cpu_local_tokens == before && (mask & 3U)) h.cpu_local_tokens = after;
    if (h.cpu_share_tokens == before && (mask & 7U)) h.cpu_share_tokens = after;
    h.disk_tokens = after;
    h.total_matched_tokens = after;
}

}  // namespace

struct PrefixCacheIndex::Impl {
    const PrefixIndexLimits limits;
    const ShardHash hash;
    std::array<Shard, kShards> shards{};
    // Standalone telemetry. No map access relies on this counter for publication.
    alignas(64) std::atomic<std::size_t> occupied{0};

    Impl(PrefixIndexLimits bounds, ShardHash fn)
        : limits(bounds), hash(fn ? fn : shard_hash) {}

    Shard& locate(std::string_view model, Tokens first) noexcept {
        return shards[hash(model, first) % kShards];
    }

    void check(std::string_view model, std::string_view instance, Tokens tokens) const {
        if (model.size() > limits.max_id_bytes || instance.size() > limits.max_id_bytes ||
            tokens.size() > limits.max_request_tokens) {
            throw std::length_error("prefix request limit exceeded");
        }
    }
};

PrefixCacheIndex::PrefixCacheIndex(std::size_t block_size)
    : PrefixCacheIndex(block_size, {}) {}

PrefixCacheIndex::PrefixCacheIndex(std::size_t block_size, PrefixIndexLimits limits,
                                   ShardHash hash)
    : block_size_(block_size), impl_(std::make_unique<Impl>(limits, hash)) {
    if (!block_size || !limits.max_request_tokens || !limits.max_blocks_per_shard ||
        !limits.max_holders_per_shard || !limits.max_tokens_per_shard ||
        !limits.max_id_bytes) {
        throw std::invalid_argument("prefix block size and limits must be positive");
    }
}

PrefixCacheIndex::~PrefixCacheIndex() = default;

std::size_t PrefixCacheIndex::indexed_block_count() const noexcept {
    return impl_->occupied.load(std::memory_order_relaxed);
}

std::size_t PrefixCacheIndex::insert(std::string_view model_id,
                                     std::string_view instance_id, CacheTier tier,
                                     Tokens tokens) {
    const auto bit = tier_bit(tier);
    if (model_id.empty() || instance_id.empty() || tokens.size() < block_size_) return 0;
    impl_->check(model_id, instance_id, tokens);
    const auto count = tokens.size() / block_size_;
    const auto& limits = impl_->limits;
    const auto capacity = std::min(limits.max_blocks_per_shard,
                                   limits.max_tokens_per_shard / block_size_);
    if (count > capacity || count > limits.max_holders_per_shard) {
        throw std::length_error("prefix chain exceeds shard capacity");
    }

    std::vector<Change> undo;
    undo.reserve(count);
    std::shared_ptr<const std::string> id;
    auto& shard = impl_->locate(model_id, tokens.first(block_size_));
    std::unique_lock lock(shard.mutex);
    auto model_it = shard.models.find(model_id);
    if (model_it == shard.models.end()) {
        model_it = shard.models.try_emplace(std::string(model_id)).first;
    }
    auto& model = model_it->second;
    Block* node = &model.root;
    std::size_t added = 0;
    try {
        for (std::size_t b = 0; b < count; ++b) {
            const auto block = tokens.subspan(b * block_size_, block_size_);
            const auto found = node->children.find(block);
            if (found == node->children.end()) {
                if (shard.blocks >= capacity) {
                    throw std::length_error("prefix shard full");
                }
                node = model.append(*node, block);
                ++shard.blocks;
            } else {
                node = found->second;
            }
            auto pos = node->lower(instance_id);
            if (pos != node->holders.end() && *pos->id == instance_id) {
                if (!(pos->mask & bit)) {
                    undo.push_back({node, pos->mask});
                    pos->mask |= bit;
                }
                if (!id) id = pos->id;
                continue;
            }
            // Reserve the rollback slot before any operation that can throw.
            undo.push_back({node, 0});
            if (shard.holders >= limits.max_holders_per_shard) {
                throw std::length_error("prefix holder limit reached");
            }
            if (!id) id = std::make_shared<const std::string>(instance_id);
            if (node->holders.empty()) ++added;
            node->holders.insert(pos, Holder{id, bit});
            ++shard.holders;
        }
    } catch (...) {
        for (auto it = undo.rbegin(); it != undo.rend(); ++it) {
            auto& block = *it->node;
            auto pos = block.lower(instance_id);
            if (pos != block.holders.end() && *pos->id == instance_id) {
                if (it->previous) {
                    pos->mask = it->previous;
                } else {
                    block.holders.erase(pos);
                    --shard.holders;
                }
            }
            if (block.unused()) {
                model.prune(block);
                --shard.blocks;
            }
        }
        if (model.arena.empty()) shard.models.erase(model_it);
        throw;
    }
    if (added) impl_->occupied.fetch_add(added, std::memory_order_relaxed);
    return count;
}

std::size_t PrefixCacheIndex::evict(std::string_view model_id,
                                    std::string_view instance_id, CacheTier tier,
                                    Tokens tokens) {
    const auto bit = tier_bit(tier);
    if (model_id.empty() || instance_id.empty() || tokens.size() < block_size_) return 0;
    impl_->check(model_id, instance_id, tokens);
    auto& shard = impl_->locate(model_id, tokens.first(block_size_));
    std::unique_lock lock(shard.mutex);
    auto model_it = shard.models.find(model_id);
    if (model_it == shard.models.end()) return 0;
    auto& model = model_it->second;
    Block* node = &model.root;
    std::size_t removed = 0;
    std::size_t emptied = 0;
    while (tokens.size() >= block_size_) {
        const auto found = node->children.find(tokens.first(block_size_));
        if (found == node->children.end()) break;
        node = found->second;
        tokens = tokens.subspan(block_size_);
        auto pos = node->lower(instance_id);
        if (pos == node->holders.end() || *pos->id != instance_id || !(pos->mask & bit)) {
            continue;
        }
        ++removed;
        pos->mask &= static_cast<std::uint8_t>(~bit);
        if (pos->mask == 0) {
            node->holders.erase(pos);
            --shard.holders;
            if (node->holders.empty()) ++emptied;
        }
    }
    while (node->parent && node->unused()) {
        auto* parent = node->parent;
        model.prune(*node);
        --shard.blocks;
        node = parent;
    }
    if (model.arena.empty()) shard.models.erase(model_it);
    if (emptied) impl_->occupied.fetch_sub(emptied, std::memory_order_relaxed);
    return removed;
}

void PrefixCacheIndex::clear_instance(std::string_view instance_id) {
    if (instance_id.empty()) return;
    // All multi-shard writers acquire locks in ascending order.
    std::array<std::unique_lock<std::shared_mutex>, kShards> locks;
    for (std::size_t i = 0; i < kShards; ++i) {
        locks[i] = std::unique_lock(impl_->shards[i].mutex);
    }
    std::size_t emptied = 0;
    for (auto& shard : impl_->shards) {
        for (auto it = shard.models.begin(); it != shard.models.end();) {
            auto& model = it->second;
            // Insertion order is topological. Visit children before parents.
            auto cursor = model.arena.end();
            while (cursor != model.arena.begin()) {
                auto node = std::prev(cursor);
                const auto pos = node->lower(instance_id);
                if (pos != node->holders.end() && *pos->id == instance_id) {
                    node->holders.erase(pos);
                    --shard.holders;
                    if (node->holders.empty()) ++emptied;
                }
                if (node->unused()) {
                    model.prune(*node);
                    --shard.blocks;
                } else {
                    cursor = node;
                }
            }
            if (model.arena.empty()) {
                it = shard.models.erase(it);
            } else {
                ++it;
            }
        }
    }
    if (emptied) impl_->occupied.fetch_sub(emptied, std::memory_order_relaxed);
}

std::vector<InstanceHit> PrefixCacheIndex::query(std::string_view model_id,
                                                 Tokens tokens) const {
    return query_impl(model_id, tokens, nullptr);
}

std::vector<InstanceHit> PrefixCacheIndex::query_with_stats(std::string_view model_id,
                                                            Tokens tokens,
                                                            PrefixQueryStats& stats) const {
    stats = {};
    return query_impl(model_id, tokens, &stats);
}

std::vector<InstanceHit> PrefixCacheIndex::query_impl(std::string_view model_id,
                                                      Tokens tokens,
                                                      PrefixQueryStats* stats) const {
    if (model_id.empty() || tokens.size() < block_size_) return {};
    impl_->check(model_id, {}, tokens);
    const auto& shard = impl_->locate(model_id, tokens.first(block_size_));
    std::vector<InstanceHit> results;
    {
        std::shared_lock lock(shard.mutex);
        const auto model = shard.models.find(model_id);
        if (model == shard.models.end()) return {};
        const Block* node = &model->second.root;
        std::size_t before = 0;
        std::size_t active = 0;
        while (tokens.size() >= block_size_) {
            if (stats) ++stats->blocks_examined;
            const auto next = node->children.find(Probe{tokens.first(block_size_), stats});
            if (next == node->children.end()) break;
            node = next->second;
            if (node->holders.empty()) break;
            if (before == 0) {
                if (stats) stats->holder_probes += node->holders.size();
                results.reserve(node->holders.size());
                for (const auto& holder : node->holders) {
                    auto& hit = results.emplace_back(InstanceHit{*holder.id, {}});
                    extend(hit.hits, holder.mask, 0, block_size_);
                }
                active = results.size();
            } else {
                if (stats) stats->holder_probes += active;
                for (std::size_t i = 0; i < active;) {
                    const auto mask = node->mask(results[i].instance_id);
                    if (!mask) {
                        --active;
                        if (i != active) std::swap(results[i], results[active]);
                    } else {
                        extend(results[i].hits, mask, before, before + block_size_);
                        ++i;
                    }
                }
                if (active == 0) break;
            }
            before += block_size_;
            tokens = tokens.subspan(block_size_);
        }
    }
    std::sort(results.begin(), results.end(), [](const auto& a, const auto& b) {
        if (a.hits.total_matched_tokens != b.hits.total_matched_tokens) {
            return a.hits.total_matched_tokens > b.hits.total_matched_tokens;
        }
        return a.instance_id < b.instance_id;
    });
    return results;
}

}  // namespace cachepilot::prefix
